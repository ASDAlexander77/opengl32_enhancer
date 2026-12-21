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
const unsigned int GL_RGBA16F                   = 0x881A;
const unsigned int GL_RGBA32F                   = 0x8814;
const unsigned int GL_R32F                      = 0x822E;
const unsigned int GL_RG32F                     = 0x8230;
const unsigned int GL_RGBA                      = 0x1908;
const unsigned int GL_UNSIGNED_BYTE             = 0x1401;
const unsigned int GL_FLOAT                     = 0x1406;
const unsigned int GL_WRITE_ONLY                = 0x88B9;
const unsigned int GL_COMPUTE_SHADER            = 0x91B9;
const unsigned int GL_COMPILE_STATUS            = 0x8B81;
const unsigned int GL_LINK_STATUS               = 0x8B82;
const unsigned int GL_TEXTURE_FETCH_BARRIER_BIT = 0x00000008;
const unsigned int GL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x00000020;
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
// GL_EXT_memory_object(_win32) / GL_EXT_semaphore(_win32)
const unsigned int GL_DEDICATED_MEMORY_OBJECT_EXT   = 0x9581;
const unsigned int GL_HANDLE_TYPE_OPAQUE_WIN32_EXT  = 0x9587;
const unsigned int GL_LAYOUT_GENERAL_EXT            = 0x958D;
const unsigned int GL_LAYOUT_SHADER_READ_ONLY_EXT   = 0x9591;
const unsigned int GL_DEVICE_UUID_EXT               = 0x9597;

// ViewPosFor/UvForViewPos/LinearEyeDistance are taa.cpp's (which lifted them from motion_blur.cpp
// and so on back to ssao.cpp), so this stage agrees with every other one about where a pixel is.
// The motion vector is exactly taa's history-fetch offset, in pixels: where this pixel's scene
// point was last frame, minus where it is now, with the current jitter taken back off so a still
// camera measures zero (see the long comment above histUv in taa.cpp).
//
// Built twice: as is for the CPU path (GL row order, color + an RGBA32F guide to read back), and
// with ZERO_COPY defined for the shared images (top-down rows and y-down motion, as the network
// takes them - the host does that flip itself on the CPU path).
const char* kDlss5PackShaderBody =
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D colorTex;\n"
    "layout(binding = 1) uniform sampler2D depthTex;\n"
    "layout(rgba8, binding = 0) uniform writeonly image2D packedColor;\n"
    "#ifdef ZERO_COPY\n"
    "layout(r32f, binding = 1) uniform writeonly image2D depthOut;\n"
    "layout(rg32f, binding = 2) uniform writeonly image2D motionOut;\n"
    "#else\n"
    "layout(rgba32f, binding = 1) uniform writeonly image2D guide;\n"
    "#endif\n"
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
    "    ivec2 size = imageSize(packedColor);\n"
    "    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (coord.x >= size.x || coord.y >= size.y) { return; }\n"
    "    vec4 color = clamp(texelFetch(colorTex, coord, 0), 0.0, 1.0);\n"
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
    "#ifdef ZERO_COPY\n"
    "    ivec2 dst = ivec2(coord.x, size.y - 1 - coord.y);\n"
    "    imageStore(packedColor, dst, color);\n"
    "    imageStore(depthOut, dst, vec4(raw, 0.0, 0.0, 0.0));\n"
    "    imageStore(motionOut, dst, vec4(motion.x, -motion.y, 0.0, 0.0));\n"
    "#else\n"
    "    imageStore(packedColor, coord, color);\n"
    "    imageStore(guide, coord, vec4(motion, raw, 0.0));\n"
    "#endif\n"
    "}\n";

// Zero-copy only: the network's top-down output back into the chain, with the frame's own alpha
// (the network's alpha means nothing here - the CPU path keeps the game's alpha the same way).
const char* kDlss5UnpackShaderBody =
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(binding = 0) uniform sampler2D networkOut;\n"
    "layout(binding = 1) uniform sampler2D srcTex;\n"
    "layout(rgba16f, binding = 0) uniform writeonly image2D dstImage;\n"
    "void main() {\n"
    "    ivec2 size = imageSize(dstImage);\n"
    "    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (coord.x >= size.x || coord.y >= size.y) { return; }\n"
    "    vec3 rgb = texelFetch(networkOut, ivec2(coord.x, size.y - 1 - coord.y), 0).rgb;\n"
    "    imageStore(dstImage, coord, vec4(rgb, texelFetch(srcTex, coord, 0).a));\n"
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

// GL_EXT_memory_object(_win32) + GL_EXT_semaphore(_win32), resolved on first use.
struct InteropApi {
    typedef void (__stdcall *CreateMemoryObjects)(int, unsigned int*);
    typedef void (__stdcall *DeleteMemoryObjects)(int, const unsigned int*);
    typedef void (__stdcall *MemoryObjectParameteriv)(unsigned int, unsigned int, const int*);
    typedef void (__stdcall *ImportMemoryWin32Handle)(unsigned int, unsigned long long, unsigned int, void*);
    typedef void (__stdcall *TexStorageMem2D)(unsigned int, int, unsigned int, int, int, unsigned int,
                                              unsigned long long);
    typedef void (__stdcall *GenSemaphores)(int, unsigned int*);
    typedef void (__stdcall *DeleteSemaphores)(int, const unsigned int*);
    typedef void (__stdcall *ImportSemaphoreWin32Handle)(unsigned int, unsigned int, void*);
    typedef void (__stdcall *SemaphoreOp)(unsigned int, unsigned int, const unsigned int*,
                                          unsigned int, const unsigned int*, const unsigned int*);
    typedef void (__stdcall *GetUnsignedBytei)(unsigned int, unsigned int, unsigned char*);
    typedef void (__stdcall *Flush)(void);

    bool tried = false;
    bool loaded = false;
    CreateMemoryObjects glCreateMemoryObjectsEXT = nullptr;
    DeleteMemoryObjects glDeleteMemoryObjectsEXT = nullptr;
    MemoryObjectParameteriv glMemoryObjectParameterivEXT = nullptr;
    ImportMemoryWin32Handle glImportMemoryWin32HandleEXT = nullptr;
    TexStorageMem2D glTexStorageMem2DEXT = nullptr;
    GenSemaphores glGenSemaphoresEXT = nullptr;
    DeleteSemaphores glDeleteSemaphoresEXT = nullptr;
    ImportSemaphoreWin32Handle glImportSemaphoreWin32HandleEXT = nullptr;
    SemaphoreOp glSignalSemaphoreEXT = nullptr;
    SemaphoreOp glWaitSemaphoreEXT = nullptr;
    GetUnsignedBytei glGetUnsignedBytei_vEXT = nullptr;
    Flush glFlush = nullptr;
};

InteropApi g_interop;

template <typename T>
void LoadProc(const char* name, T& fn, bool& ok) {
    fn = reinterpret_cast<T>(GetGlProcAddressOptional(name));
    ok &= fn != nullptr;
}

const InteropApi& GetInterop() {
    if (!g_interop.tried) {
        g_interop.tried = true;
        bool ok = true;
        LoadProc("glCreateMemoryObjectsEXT", g_interop.glCreateMemoryObjectsEXT, ok);
        LoadProc("glDeleteMemoryObjectsEXT", g_interop.glDeleteMemoryObjectsEXT, ok);
        LoadProc("glMemoryObjectParameterivEXT", g_interop.glMemoryObjectParameterivEXT, ok);
        LoadProc("glImportMemoryWin32HandleEXT", g_interop.glImportMemoryWin32HandleEXT, ok);
        LoadProc("glTexStorageMem2DEXT", g_interop.glTexStorageMem2DEXT, ok);
        LoadProc("glGenSemaphoresEXT", g_interop.glGenSemaphoresEXT, ok);
        LoadProc("glDeleteSemaphoresEXT", g_interop.glDeleteSemaphoresEXT, ok);
        LoadProc("glImportSemaphoreWin32HandleEXT", g_interop.glImportSemaphoreWin32HandleEXT, ok);
        LoadProc("glSignalSemaphoreEXT", g_interop.glSignalSemaphoreEXT, ok);
        LoadProc("glWaitSemaphoreEXT", g_interop.glWaitSemaphoreEXT, ok);
        LoadProc("glGetUnsignedBytei_vEXT", g_interop.glGetUnsignedBytei_vEXT, ok);
        LoadProc("glFlush", g_interop.glFlush, ok);
        g_interop.loaded = ok;
        if (!ok) {
            printf("[opengl32_enh_cpp] dlss5: this driver has no GL_EXT_memory_object_win32 / "
                   "GL_EXT_semaphore_win32 - frames go through the CPU\n");
        }
    }
    return g_interop;
}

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
    // Zero-copy programs, built on first use of that path.
    bool zcProgramsTried = false;
    bool zcProgramsOk = false;
    unsigned int zcPackProgram = 0;
    unsigned int zcUnpackProgram = 0;
};

// The imported shared set (see dlss5_ipc.h), and the `done` wait still owed for a GpuFrame this
// side gave up waiting for. Belongs to one GL context, like GlState.
struct ZeroCopyState {
    bool active = false;
    uint32_t width = 0;
    uint32_t height = 0;
    unsigned int memory[kDlss5SharedImageCount] = {};
    unsigned int tex[kDlss5SharedImageCount] = {};
    unsigned int readySemaphore = 0;
    unsigned int doneSemaphore = 0;
    bool setupRequested = false;
    uint32_t requestedWidth = 0;
    uint32_t requestedHeight = 0;
    bool waitOwed = false;
};

GlState g_gl;
ZeroCopyState g_zc;
bool g_zcBroken = false;   // zero-copy failed once: CPU path for the rest of the run
Dlss5Client g_client;
bool g_launchTried = false;
bool g_loggedReady = false;
bool g_loggedFailed = false;
bool g_loggedPath = false;
bool g_resetPending = true;
Dlss5Path g_lastPath = Dlss5Path::None;
float* g_guide = nullptr;   // RGBA32F readback scratch, width * height * 4
size_t g_guideFloats = 0;

bool CompileAndLink(const GlComputeApi& gl, const char* body, bool zeroCopy,
                    unsigned int& outProgram) {
    const char* sources[3] = {"#version 430\n", zeroCopy ? "#define ZERO_COPY\n" : "", body};
    unsigned int shader = gl.glCreateShader(GL_COMPUTE_SHADER);
    gl.glShaderSource(shader, 3, sources, nullptr);
    gl.glCompileShader(shader);
    int ok = 0;
    gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        int len = 0;
        gl.glGetShaderInfoLog(shader, sizeof(log), &len, log);
        printf("[opengl32_enh_cpp] dlss5: FAILED to compile a shader: %s\n", log);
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
        printf("[opengl32_enh_cpp] dlss5: FAILED to link a program: %s\n", log);
        gl.glDeleteProgram(program);
        return false;
    }
    outProgram = program;
    return true;
}

void SetNearest(const GlComputeApi& gl) {
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

unsigned int MakeTexture(const GlComputeApi& gl, unsigned int format, int w, int h) {
    unsigned int tex = 0;
    gl.glGenTextures(1, &tex);
    gl.glBindTexture(GL_TEXTURE_2D, tex);
    gl.glTexStorage2D(GL_TEXTURE_2D, 1, format, w, h);
    SetNearest(gl);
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
        // The GL device's UUID lets the host open the same GPU and offer zero-copy.
        unsigned char uuid[16] = {};
        bool haveUuid = false;
        if (params.allowZeroCopy) {
            const InteropApi& interop = GetInterop();
            if (interop.loaded) {
                interop.glGetUnsignedBytei_vEXT(GL_DEVICE_UUID_EXT, 0, uuid);
                haveUuid = GetGlComputeApi().glGetError() == GL_NO_ERROR;
            }
        }
        if (g_client.Launch(path, haveUuid ? uuid : nullptr, params.hostArgs)) {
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

void UploadPackData(const GlComputeApi& gl, const ProjectionParams& currentProjection,
                    const ProjectionParams& previousProjection, const float reprojection[16],
                    float jitterUvX, float jitterUvY) {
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
}

Dlss5Control RequestFor(float jitterPixelsX, float jitterPixelsY, const Dlss5Params& params) {
    Dlss5Control request = {};
    request.jitterX = jitterPixelsX;
    request.jitterY = jitterPixelsY;
    request.reset = g_resetPending ? 1 : 0;
    request.intensity = params.intensity;
    request.toneStrength = params.toneStrength;
    request.structureStrength = params.structureStrength;
    request.model = params.model;
    request.feature = params.feature;
    request.useAutoMask = params.autoMask ? 1 : 0;
    request.skinStructureStrength = params.skinStrength;
    return request;
}

// ---- Zero-copy ------------------------------------------------------------------------------

void CloseSharedHandles(const Dlss5Control& info) {
    for (int i = 0; i < kDlss5SharedImageCount; ++i) {
        if (info.memoryHandle[i]) CloseHandle((HANDLE)(uintptr_t)info.memoryHandle[i]);
    }
    if (info.readySemaphore) CloseHandle((HANDLE)(uintptr_t)info.readySemaphore);
    if (info.doneSemaphore) CloseHandle((HANDLE)(uintptr_t)info.doneSemaphore);
}

void DropShared(const GlComputeApi& gl, const InteropApi& interop) {
    if (g_zc.tex[0]) gl.glDeleteTextures(kDlss5SharedImageCount, g_zc.tex);
    for (int i = 0; i < kDlss5SharedImageCount; ++i) {
        if (g_zc.memory[i]) interop.glDeleteMemoryObjectsEXT(1, &g_zc.memory[i]);
        g_zc.memory[i] = 0;
        g_zc.tex[i] = 0;
    }
    if (g_zc.readySemaphore) interop.glDeleteSemaphoresEXT(1, &g_zc.readySemaphore);
    if (g_zc.doneSemaphore) interop.glDeleteSemaphoresEXT(1, &g_zc.doneSemaphore);
    g_zc.readySemaphore = g_zc.doneSemaphore = 0;
    g_zc.active = false;
    g_zc.width = g_zc.height = 0;
}

// GL takes no ownership of Win32 handles it imports, so all six are closed here either way.
bool ImportShared(const GlComputeApi& gl, const InteropApi& interop, const Dlss5Control& info) {
    DropShared(gl, interop);
    static const unsigned int kFormats[kDlss5SharedImageCount] = {GL_RGBA8, GL_R32F, GL_RG32F,
                                                                   GL_RGBA8};
    const int one = 1;
    for (int i = 0; i < kDlss5SharedImageCount; ++i) {
        interop.glCreateMemoryObjectsEXT(1, &g_zc.memory[i]);
        // The host allocates each image dedicated; GL must be told the same.
        interop.glMemoryObjectParameterivEXT(g_zc.memory[i], GL_DEDICATED_MEMORY_OBJECT_EXT, &one);
        interop.glImportMemoryWin32HandleEXT(g_zc.memory[i], info.memorySize[i],
                                             GL_HANDLE_TYPE_OPAQUE_WIN32_EXT,
                                             (void*)(uintptr_t)info.memoryHandle[i]);
        gl.glGenTextures(1, &g_zc.tex[i]);
        gl.glBindTexture(GL_TEXTURE_2D, g_zc.tex[i]);
        interop.glTexStorageMem2DEXT(GL_TEXTURE_2D, 1, kFormats[i], (int)info.sharedWidth,
                                     (int)info.sharedHeight, g_zc.memory[i], 0);
        SetNearest(gl);
    }
    interop.glGenSemaphoresEXT(1, &g_zc.readySemaphore);
    interop.glGenSemaphoresEXT(1, &g_zc.doneSemaphore);
    interop.glImportSemaphoreWin32HandleEXT(g_zc.readySemaphore, GL_HANDLE_TYPE_OPAQUE_WIN32_EXT,
                                            (void*)(uintptr_t)info.readySemaphore);
    interop.glImportSemaphoreWin32HandleEXT(g_zc.doneSemaphore, GL_HANDLE_TYPE_OPAQUE_WIN32_EXT,
                                            (void*)(uintptr_t)info.doneSemaphore);
    CloseSharedHandles(info);
    unsigned int err = gl.glGetError();
    if (err != GL_NO_ERROR) {
        printf("[opengl32_enh_cpp] dlss5: importing the host's images failed (GL error 0x%04X) - "
               "frames go through the CPU from now on\n", err);
        DropShared(gl, interop);
        return false;
    }
    g_zc.active = true;
    g_zc.width = info.sharedWidth;
    g_zc.height = info.sharedHeight;
    printf("[opengl32_enh_cpp] dlss5: zero-copy images imported (%ux%u)\n", g_zc.width,
           g_zc.height);
    return true;
}

// Waits `done` with the layouts the host leaves everything in.
void WaitDone(const InteropApi& interop) {
    static const unsigned int kReadOnly[kDlss5SharedImageCount] = {
        GL_LAYOUT_SHADER_READ_ONLY_EXT, GL_LAYOUT_SHADER_READ_ONLY_EXT,
        GL_LAYOUT_SHADER_READ_ONLY_EXT, GL_LAYOUT_SHADER_READ_ONLY_EXT};
    interop.glWaitSemaphoreEXT(g_zc.doneSemaphore, 0, nullptr, kDlss5SharedImageCount, g_zc.tex,
                               kReadOnly);
}

// What a GpuFrame answer `result` (dlss5_ipc.h) obliges this side to do. True when the output
// is usable (2).
bool SettleAnswer(const GlComputeApi& gl, const InteropApi& interop, int result) {
    if (result >= 1) {
        WaitDone(interop);
        return result == 2;
    }
    // Nothing signalled: `ready` is left signalled and must not be signalled again. Start over
    // with a fresh set (fresh semaphores) - never wait here, it would block the GPU for good.
    DropShared(gl, interop);
    return false;
}

// The zero-copy path's own failures disable it (g_zcBroken) and the frame passes through; the
// next frame goes the CPU way. Frames it simply cannot do yet (setup pending, host busy) return
// false and leave zero-copy armed.
bool ApplyZeroCopy(const GlComputeApi& gl, unsigned int srcTexture, unsigned int dstTexture,
                   unsigned int depthTexture, int width, int height,
                   const ProjectionParams& currentProjection,
                   const ProjectionParams& previousProjection, const float reprojection[16],
                   float jitterUvX, float jitterUvY, float jitterPixelsX, float jitterPixelsY,
                   const Dlss5Params& params) {
    const InteropApi& interop = GetInterop();

    // A GpuFrame this side stopped waiting for: settle it once the host has answered.
    if (g_zc.waitOwed) {
        if (!g_client.Idle()) {
            return false;
        }
        SettleAnswer(gl, interop, g_client.LastResult());
        g_zc.waitOwed = false;
    }
    if (!g_client.Idle()) {
        return false;
    }

    Dlss5Control info;
    if (g_client.TakeSharedInfo(info)) {
        g_zc.setupRequested = false;
        if (info.sharedWidth == (uint32_t)width && info.sharedHeight == (uint32_t)height) {
            if (!ImportShared(gl, interop, info)) {
                g_zcBroken = true;
                return false;
            }
        } else {
            CloseSharedHandles(info);  // made for a size this frame no longer has
        }
    }
    if (!g_zc.active || g_zc.width != (uint32_t)width || g_zc.height != (uint32_t)height) {
        if (g_zc.setupRequested && g_zc.requestedWidth == (uint32_t)width &&
            g_zc.requestedHeight == (uint32_t)height) {
            // Answered (Idle) with nothing published: the host could not make the set.
            printf("[opengl32_enh_cpp] dlss5: the host could not share its images (see "
                   "dlss5_host.log) - frames go through the CPU from now on\n");
            g_zc.setupRequested = false;
            g_zcBroken = true;
            return false;
        }
        if (g_client.RequestGpuSetup((uint32_t)width, (uint32_t)height)) {
            g_zc.setupRequested = true;
            g_zc.requestedWidth = (uint32_t)width;
            g_zc.requestedHeight = (uint32_t)height;
        }
        return false;  // frames pass through while the host makes the set
    }

    if (!g_gl.zcProgramsTried) {
        g_gl.zcProgramsTried = true;
        g_gl.zcProgramsOk = CompileAndLink(gl, kDlss5PackShaderBody, true, g_gl.zcPackProgram) &&
                            CompileAndLink(gl, kDlss5UnpackShaderBody, false,
                                           g_gl.zcUnpackProgram);
    }
    if (!g_gl.zcProgramsOk) {
        g_zcBroken = true;
        return false;
    }

    UploadPackData(gl, currentProjection, previousProjection, reprojection, jitterUvX,
                   jitterUvY);
    gl.glUseProgram(g_gl.zcPackProgram);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindTexture(GL_TEXTURE_2D, srcTexture);
    gl.glActiveTexture(GL_TEXTURE1);
    gl.glBindTexture(GL_TEXTURE_2D, depthTexture);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindImageTexture(0, g_zc.tex[kDlss5Color], 0, 0, 0, GL_WRITE_ONLY, GL_RGBA8);
    gl.glBindImageTexture(1, g_zc.tex[kDlss5Depth], 0, 0, 0, GL_WRITE_ONLY, GL_R32F);
    gl.glBindImageTexture(2, g_zc.tex[kDlss5Motion], 0, 0, 0, GL_WRITE_ONLY, GL_RG32F);
    gl.glDispatchCompute((unsigned int)(width + 7) / 8, (unsigned int)(height + 7) / 8, 1);
    gl.glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

    // Hand the images to Vulkan: inputs read-only, output general (dlss5_ipc.h), then flush so
    // the signal is really submitted before the host's submit waits on it.
    static const unsigned int kHandOver[kDlss5SharedImageCount] = {
        GL_LAYOUT_SHADER_READ_ONLY_EXT, GL_LAYOUT_SHADER_READ_ONLY_EXT,
        GL_LAYOUT_SHADER_READ_ONLY_EXT, GL_LAYOUT_GENERAL_EXT};
    interop.glSignalSemaphoreEXT(g_zc.readySemaphore, 0, nullptr, kDlss5SharedImageCount,
                                 g_zc.tex, kHandOver);
    interop.glFlush();

    int result = g_client.SubmitGpu(RequestFor(jitterPixelsX, jitterPixelsY, params),
                                    (unsigned)params.timeoutMs);
    if (result < 0) {
        g_zc.waitOwed = true;  // settled once the host answers - see the top
        return false;
    }
    if (!SettleAnswer(gl, interop, result)) {
        return false;
    }
    g_resetPending = false;

    gl.glUseProgram(g_gl.zcUnpackProgram);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindTexture(GL_TEXTURE_2D, g_zc.tex[kDlss5Output]);
    gl.glActiveTexture(GL_TEXTURE1);
    gl.glBindTexture(GL_TEXTURE_2D, srcTexture);
    gl.glActiveTexture(GL_TEXTURE0);
    gl.glBindImageTexture(0, dstTexture, 0, 0, 0, GL_WRITE_ONLY, GL_RGBA16F);
    gl.glDispatchCompute((unsigned int)(width + 7) / 8, (unsigned int)(height + 7) / 8, 1);
    gl.glMemoryBarrier(GL_FRAMEBUFFER_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT |
                       GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    return gl.glGetError() == GL_NO_ERROR;
}

// ---- CPU fallback ---------------------------------------------------------------------------

bool ApplyCpu(const GlComputeApi& gl, unsigned int srcTexture, unsigned int dstTexture,
              unsigned int depthTexture, int width, int height,
              const ProjectionParams& currentProjection,
              const ProjectionParams& previousProjection, const float reprojection[16],
              float jitterUvX, float jitterUvY, float jitterPixelsX, float jitterPixelsY,
              const Dlss5Params& params) {
    unsigned char* color;
    float* depth;
    float* motion;
    if (!g_client.Prepare((uint32_t)width, (uint32_t)height, &color, &depth, &motion)) {
        return false;  // the host is still on an earlier, abandoned frame
    }
    if (!EnsureSized(gl, width, height)) {
        return false;
    }

    UploadPackData(gl, currentProjection, previousProjection, reprojection, jitterUvX,
                   jitterUvY);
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

    if (!g_client.Submit(RequestFor(jitterPixelsX, jitterPixelsY, params),
                         (unsigned)params.timeoutMs)) {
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

}  // namespace

void ResetDlss5History() {
    g_resetPending = true;
}

Dlss5Path LastDlss5Path() {
    return g_lastPath;
}

void Dlss5HostProbe(float out[4]) {
    g_client.Probe(out);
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

    if (g_gl.generation != GetGlContextGeneration()) {
        // Everything GL-side belonged to the old context, imported images included; a new
        // shared set (with fresh semaphores) is asked for on the next zero-copy frame.
        g_gl = GlState{};
        g_gl.generation = GetGlContextGeneration();
        g_zc = ZeroCopyState{};
    }
    if (!g_gl.initTried) {
        g_gl.initTried = true;
        g_gl.initOk = CompileAndLink(gl, kDlss5PackShaderBody, false, g_gl.program);
        if (g_gl.initOk) {
            gl.glGenBuffers(1, &g_gl.ubo);
            gl.glGenFramebuffers(1, &g_gl.fbo);
        }
    }
    if (!g_gl.initOk) {
        return false;
    }

    bool zeroCopy = params.allowZeroCopy && !g_zcBroken && g_client.GpuCapable() &&
                    GetInterop().loaded;
    if (!g_loggedPath) {
        g_loggedPath = true;
        printf("[opengl32_enh_cpp] dlss5: frames go %s\n",
               zeroCopy ? "zero-copy (GL <-> Vulkan shared images)" : "through the CPU");
    }
    bool wrote = zeroCopy
        ? ApplyZeroCopy(gl, srcTexture, dstTexture, depthTexture, width, height,
                        currentProjection, previousProjection, reprojection, jitterUvX,
                        jitterUvY, jitterPixelsX, jitterPixelsY, params)
        : ApplyCpu(gl, srcTexture, dstTexture, depthTexture, width, height, currentProjection,
                   previousProjection, reprojection, jitterUvX, jitterUvY, jitterPixelsX,
                   jitterPixelsY, params);
    if (wrote) {
        g_lastPath = zeroCopy ? Dlss5Path::ZeroCopy : Dlss5Path::Cpu;
    }
    return wrote;
}
