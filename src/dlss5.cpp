// See dlss5.h.
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "dlss5.h"
#include "dlss5_ipc.h"
#include "gl_loader.h"

namespace {

const unsigned int GL_TEXTURE_2D                = 0x0DE1;
const unsigned int GL_TEXTURE0                  = 0x84C0;
const unsigned int GL_TEXTURE1                  = 0x84C1;
const unsigned int GL_RGBA8                     = 0x8058;
const unsigned int GL_RGBA32F                   = 0x8814;
const unsigned int GL_RGBA                      = 0x1908;
const unsigned int GL_UNSIGNED_BYTE             = 0x1401;
const unsigned int GL_FLOAT                     = 0x1406;
const unsigned int GL_WRITE_ONLY                = 0x88B9;
const unsigned int GL_COMPUTE_SHADER            = 0x91B9;
const unsigned int GL_COMPILE_STATUS            = 0x8B81;
const unsigned int GL_LINK_STATUS               = 0x8B82;
const unsigned int GL_FRAMEBUFFER_BARRIER_BIT   = 0x00000400;
const unsigned int GL_TEXTURE_UPDATE_BARRIER_BIT = 0x00000100;
const unsigned int GL_UNIFORM_BUFFER            = 0x8A11;
const unsigned int GL_DYNAMIC_DRAW              = 0x88E8;
const unsigned int GL_READ_FRAMEBUFFER          = 0x8CA8;
const unsigned int GL_READ_FRAMEBUFFER_BINDING  = 0x8CAA;
const unsigned int GL_COLOR_ATTACHMENT0         = 0x8CE0;
const unsigned int GL_FRAMEBUFFER_COMPLETE      = 0x8CD5;
const unsigned int GL_PACK_ALIGNMENT            = 0x0D05;
const unsigned int GL_UNPACK_ALIGNMENT          = 0x0CF5;
const unsigned int GL_TEXTURE_MIN_FILTER        = 0x2801;
const unsigned int GL_TEXTURE_MAG_FILTER        = 0x2800;
const unsigned int GL_NEAREST                   = 0x2600;
const unsigned int GL_NO_ERROR                  = 0;

// ViewPosFor/UvForViewPos/LinearEyeDistance are taa.cpp's (which lifted them from motion_blur.cpp
// and so on back to ssao.cpp), so this stage agrees with every other one about where a pixel is.
// The motion vector is exactly taa's history-fetch offset, in pixels: where this pixel's scene
// point was last frame, minus where it is now, with the current jitter taken back off so a still
// camera measures zero (see the long comment above histUv in taa.cpp).
const char* kDlss5PackShaderSource =
    "#version 430\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D colorTex;\n"
    "layout(binding = 1) uniform sampler2D depthTex;\n"
    "layout(rgba8, binding = 0) uniform writeonly image2D packedColor;\n"
    "layout(rgba32f, binding = 1) uniform writeonly image2D guide;\n"
    "layout(std140, binding = 0) uniform Dlss5PackBlock {\n"
    "    vec4 curFrustum;\n"     // left, right, bottom, top - as the depth was rendered
    "    vec4 prevFrustum;\n"    // left, right, bottom, top - previous frame, unjittered
    "    vec4 planes;\n"         // curNear, curFar, prevNear, unused
    "    vec2 curJitterUv;\n"
    "    mat4 reprojection;\n"   // previous * inverse(current)
    "};\n"
    "float LinearEyeDistance(float rawDepth, float zNear, float zFar) {\n"
    "    float ndc = rawDepth * 2.0 - 1.0;\n"
    "    return (2.0 * zNear * zFar) / (zFar + zNear - ndc * (zFar - zNear));\n"
    "}\n"
    "vec3 ViewPosFor(vec4 f, vec2 uv, float eyeDist, float zNear) {\n"
    "    float x = (f.x + (f.y - f.x) * uv.x) * (eyeDist / zNear);\n"
    "    float y = (f.z + (f.w - f.z) * uv.y) * (eyeDist / zNear);\n"
    "    return vec3(x, y, -eyeDist);\n"
    "}\n"
    "vec2 UvForViewPos(vec4 f, vec3 p, float zNear) {\n"
    "    float dist = -p.z;\n"
    "    float xn = p.x * zNear / dist;\n"
    "    float yn = p.y * zNear / dist;\n"
    "    return vec2((xn - f.x) / (f.y - f.x), (yn - f.z) / (f.w - f.z));\n"
    "}\n"
    "void main() {\n"
    "    ivec2 size = imageSize(guide);\n"
    "    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (coord.x >= size.x || coord.y >= size.y) { return; }\n"
    "    imageStore(packedColor, coord, clamp(texelFetch(colorTex, coord, 0), 0.0, 1.0));\n"
    "    float raw = texelFetch(depthTex, coord, 0).r;\n"
    "    vec2 uv = (vec2(coord) + vec2(0.5)) / vec2(size);\n"
    "    vec3 here = ViewPosFor(curFrustum, uv, LinearEyeDistance(raw, planes.x, planes.y), planes.x);\n"
    "    vec3 before = (reprojection * vec4(here, 1.0)).xyz;\n"
    "    vec2 motion = vec2(0.0);\n"
    // Behind the previous near plane there is no previous screen position; zero motion there is
    // the honest answer, the same call taa makes for that pixel.
    "    if (!(before.z > -planes.z || any(isnan(before)) || any(isinf(before)))) {\n"
    "        vec2 prevUv = UvForViewPos(prevFrustum, before, planes.z) - curJitterUv;\n"
    "        motion = (prevUv - uv) * vec2(size);\n"
    "        if (any(isnan(motion)) || any(isinf(motion))) { motion = vec2(0.0); }\n"
    "    }\n"
    "    imageStore(guide, coord, vec4(motion, raw, 0.0));\n"
    "}\n";

// std140: three vec4s at 0..47, the vec2 at 48, the mat4 16-aligned at 64.
struct Dlss5PackData {
    float curFrustum[4];
    float prevFrustum[4];
    float planes[4];
    float curJitterUv[2];
    float pad[2];
    float reprojection[16];
};

struct GlState {
    unsigned int generation = 0;
    bool initTried = false;
    bool initOk = false;
    unsigned int program = 0;
    unsigned int ubo = 0;
    unsigned int packedTex = 0;
    unsigned int guideTex = 0;
    unsigned int fbo = 0;
    int width = 0;
    int height = 0;
};

GlState g_gl;
Dlss5Client g_client;
bool g_launchTried = false;
bool g_loggedReady = false;
bool g_loggedFailed = false;
bool g_resetPending = true;
float* g_guide = nullptr;   // RGBA32F readback scratch, width * height * 4
size_t g_guideFloats = 0;

bool CompileAndLink(const GlComputeApi& gl, unsigned int& outProgram) {
    unsigned int shader = gl.glCreateShader(GL_COMPUTE_SHADER);
    gl.glShaderSource(shader, 1, &kDlss5PackShaderSource, nullptr);
    gl.glCompileShader(shader);
    int ok = 0;
    gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        int len = 0;
        gl.glGetShaderInfoLog(shader, sizeof(log), &len, log);
        printf("[opengl32_enh_cpp] dlss5: FAILED to compile pack shader: %s\n", log);
        gl.glDeleteShader(shader);
        return false;
    }
    unsigned int program = gl.glCreateProgram();
    gl.glAttachShader(program, shader);
    gl.glLinkProgram(program);
    gl.glDeleteShader(shader);
    gl.glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        int len = 0;
        gl.glGetProgramInfoLog(program, sizeof(log), &len, log);
        printf("[opengl32_enh_cpp] dlss5: FAILED to link pack program: %s\n", log);
        gl.glDeleteProgram(program);
        return false;
    }
    outProgram = program;
    return true;
}

unsigned int MakeTexture(const GlComputeApi& gl, unsigned int format, int w, int h) {
    unsigned int tex = 0;
    gl.glGenTextures(1, &tex);
    gl.glBindTexture(GL_TEXTURE_2D, tex);
    gl.glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    return tex;
}

bool EnsureSized(const GlComputeApi& gl, int w, int h) {
    if (g_gl.packedTex && g_gl.width == w && g_gl.height == h) {
        return true;
    }
    if (g_gl.packedTex) gl.glDeleteTextures(1, &g_gl.packedTex);
    if (g_gl.guideTex) gl.glDeleteTextures(1, &g_gl.guideTex);
    g_gl.packedTex = MakeTexture(gl, GL_RGBA8, w, h);
    g_gl.guideTex = MakeTexture(gl, GL_RGBA32F, w, h);
    g_gl.width = w;
    g_gl.height = h;
    size_t floats = (size_t)w * h * 4;
    if (floats > g_guideFloats) {
        delete[] g_guide;
        g_guide = new float[floats];
        g_guideFloats = floats;
    }
    return g_gl.packedTex != 0 && g_gl.guideTex != 0;
}

// Reads one attachment of the stage's own FBO into `out`. The game's read framebuffer is put
// back afterwards: the pipeline owns the state around the chain, but a stray binding left here
// would be read by the next stage's blit.
bool ReadTexture(const GlComputeApi& gl, unsigned int tex, int w, int h, unsigned int format,
                 unsigned int type, void* out) {
    int previousRead = 0;
    gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousRead);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_gl.fbo);
    gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    bool ok = gl.glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        // The game's own pack alignment is its business; ours is 4 only for these reads.
        int previousAlignment = 4;
        gl.glGetIntegerv(GL_PACK_ALIGNMENT, &previousAlignment);
        gl.glReadBuffer(GL_COLOR_ATTACHMENT0);
        gl.glPixelStorei(GL_PACK_ALIGNMENT, 4);
        gl.glReadPixels(0, 0, w, h, format, type, out);
        gl.glPixelStorei(GL_PACK_ALIGNMENT, previousAlignment);
    }
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned int)previousRead);
    return ok;
}

// hostPath as given if absolute, otherwise next to this DLL.
void ResolveHostPath(const char* hostPath, char* out, size_t outSize) {
    bool absolute = hostPath[0] == '\\' || hostPath[0] == '/' ||
                    (hostPath[0] && hostPath[1] == ':');
    if (absolute) {
        snprintf(out, outSize, "%s", hostPath);
        return;
    }
    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&ResolveHostPath, &self);
    char dir[MAX_PATH] = "";
    DWORD n = GetModuleFileNameA(self, dir, MAX_PATH);
    while (n > 0 && dir[n - 1] != '\\' && dir[n - 1] != '/') {
        --n;
    }
    dir[n] = '\0';
    snprintf(out, outSize, "%s%s", dir, hostPath);
}

// Launches on first use; reports Ready/Failed transitions once each. True when frames can go.
bool HostReady(const Dlss5Params& params) {
    if (!g_launchTried) {
        g_launchTried = true;
        char path[MAX_PATH + 32];
        ResolveHostPath(params.hostPath, path, sizeof(path));
        if (g_client.Launch(path)) {
            printf("[opengl32_enh_cpp] dlss5: started '%s'; frames pass through until it is "
                   "ready\n", path);
        }
    }
    switch (g_client.State()) {
        case kDlss5HostReady:
            if (!g_loggedReady) {
                printf("[opengl32_enh_cpp] dlss5: host ready, DLSS-NR running\n");
                g_loggedReady = true;
            }
            return true;
        case kDlss5HostFailed:
            if (!g_loggedFailed) {
                printf("[opengl32_enh_cpp] dlss5: host unavailable (%s) - the stage passes "
                       "frames through for the rest of this run\n", g_client.HostMessage());
                g_loggedFailed = true;
            }
            return false;
        default:
            return false;  // still starting

    }
}

}  // namespace

void ResetDlss5History() {
    g_resetPending = true;
}

bool ApplyDlss5(unsigned int srcTexture, unsigned int dstTexture, unsigned int depthTexture,
                int width, int height, const ProjectionParams& currentProjection,
                const ProjectionParams& previousProjection, const float reprojection[16],
                float jitterUvX, float jitterUvY, float jitterPixelsX, float jitterPixelsY,
                const Dlss5Params& params) {
    const GlComputeApi& gl = GetGlComputeApi();
    if (!gl.loaded || depthTexture == 0 || width <= 0 || height <= 0) {
        return false;
    }
    if (currentProjection.zNear <= 0.0f || currentProjection.zFar <= currentProjection.zNear ||
        previousProjection.zNear <= 0.0f) {
        return false;
    }
    if (!HostReady(params)) {
        return false;
    }

    unsigned char* color;
    float* depth;
    float* motion;
    if (!g_client.Prepare((uint32_t)width, (uint32_t)height, &color, &depth, &motion)) {
        return false;  // the host is still on an earlier, abandoned frame
    }

    if (g_gl.generation != GetGlContextGeneration()) {
        g_gl = GlState{};
        g_gl.generation = GetGlContextGeneration();
    }
    if (!g_gl.initTried) {
        g_gl.initTried = true;
        g_gl.initOk = CompileAndLink(gl, g_gl.program);
        if (g_gl.initOk) {
            gl.glGenBuffers(1, &g_gl.ubo);
            gl.glGenFramebuffers(1, &g_gl.fbo);
        }
    }
    if (!g_gl.initOk || !EnsureSized(gl, width, height)) {
        return false;
    }

    Dlss5PackData data{};
    data.curFrustum[0] = currentProjection.left;
    data.curFrustum[1] = currentProjection.right;
    data.curFrustum[2] = currentProjection.bottom;
    data.curFrustum[3] = currentProjection.top;
    data.prevFrustum[0] = previousProjection.left;
    data.prevFrustum[1] = previousProjection.right;
    data.prevFrustum[2] = previousProjection.bottom;
    data.prevFrustum[3] = previousProjection.top;
    data.planes[0] = currentProjection.zNear;
    data.planes[1] = currentProjection.zFar;
    data.planes[2] = previousProjection.zNear;
    data.curJitterUv[0] = jitterUvX;
    data.curJitterUv[1] = jitterUvY;
    for (int i = 0; i < 16; ++i) {
        data.reprojection[i] = reprojection[i];
    }
    gl.glBindBuffer(GL_UNIFORM_BUFFER, g_gl.ubo);
    gl.glBufferData(GL_UNIFORM_BUFFER, sizeof(data), &data, GL_DYNAMIC_DRAW);
    gl.glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_gl.ubo);

    gl.glUseProgram(g_gl.program);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindTexture(GL_TEXTURE_2D, srcTexture);
    gl.glActiveTexture(GL_TEXTURE1);
    gl.glBindTexture(GL_TEXTURE_2D, depthTexture);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindImageTexture(0, g_gl.packedTex, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
    gl.glBindImageTexture(1, g_gl.guideTex, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA32F);
    gl.glDispatchCompute((unsigned int)(width + 7) / 8, (unsigned int)(height + 7) / 8, 1);
    gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_UPDATE_BARRIER_BIT);

    // Color straight into the shared plane; the guide into scratch, then split into the depth
    // and motion planes (the host wants them apart, as NGX does).
    if (!ReadTexture(gl, g_gl.packedTex, width, height, GL_RGBA, GL_UNSIGNED_BYTE, color) ||
        !ReadTexture(gl, g_gl.guideTex, width, height, GL_RGBA, GL_FLOAT, g_guide)) {
        return false;
    }
    if (gl.glGetError() != GL_NO_ERROR) {
        return false;
    }
    size_t n = (size_t)width * height;
    for (size_t i = 0; i < n; ++i) {
        motion[2 * i] = g_guide[4 * i];
        motion[2 * i + 1] = g_guide[4 * i + 1];
        depth[i] = g_guide[4 * i + 2];
    }

    Dlss5Control request = {};
    request.jitterX = jitterPixelsX;
    request.jitterY = jitterPixelsY;
    request.reset = g_resetPending ? 1 : 0;
    request.intensity = params.intensity;
    request.toneStrength = params.toneStrength;
    request.structureStrength = params.structureStrength;
    request.model = params.model;
    request.useAutoMask = params.autoMask ? 1 : 0;
    request.skinStructureStrength = params.skinStrength;
    if (!g_client.Submit(request, (unsigned)params.timeoutMs)) {
        return false;
    }
    g_resetPending = false;

    gl.glBindTexture(GL_TEXTURE_2D, dstTexture);
    int previousAlignment = 4;
    gl.glGetIntegerv(GL_UNPACK_ALIGNMENT, &previousAlignment);
    gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, color);
    gl.glPixelStorei(GL_UNPACK_ALIGNMENT, previousAlignment);
    return gl.glGetError() == GL_NO_ERROR;
}
