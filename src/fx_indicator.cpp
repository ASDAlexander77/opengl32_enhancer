// See fx_indicator.h. One compute dispatch, sized to just the badge's own small footprint (not
// the whole frame) and positioned via an origin uniform - the shader draws a flat semi-
// transparent plate with a 1px border, then a hardcoded 5x7 bitmap "F" and "X" glyph scaled up,
// blended on top. A second "DLSS5" plate goes to its left on frames the dlss5 stage ran. Unlike every other stage in this pipeline, this READS AND WRITES THE SAME
// texture (image2D, not a separate writeonly output) - safe here because every invocation only
// ever touches its own texel and the plate/glyph math needs no neighbor samples, so there's no
// intra-dispatch race to worry about.
#include <cstdio>

#include "fx_indicator.h"
#include "gl_loader.h"

namespace {

const unsigned int GL_TEXTURE_2D                    = 0x0DE1;
const unsigned int GL_RGBA16F                       = 0x881A;
const unsigned int GL_READ_WRITE                    = 0x88BA;
const unsigned int GL_COMPUTE_SHADER                = 0x91B9;
const unsigned int GL_COMPILE_STATUS                = 0x8B81;
const unsigned int GL_LINK_STATUS                   = 0x8B82;
const unsigned int GL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x00000020;
const unsigned int GL_FRAMEBUFFER_BARRIER_BIT       = 0x00000400;
const unsigned int GL_UNIFORM_BUFFER                = 0x8A11;
const unsigned int GL_DYNAMIC_DRAW                  = 0x88E8;
const unsigned int GL_NO_ERROR                      = 0;

// Badge geometry - kept in sync with the identical constants baked into kShaderSource below
// (GLSL has no way to share a #define with the C++ side here, so these two copies must agree).
// PLATE_W/H is the whole badge footprint the shader dispatches over; kMargin is its distance
// from the texture's top-right corner.
const int kPlateWidth = 45;
const int kPlateHeight = 33;
const int kMargin = 8;

// Glyph codes understood by the shader's GlyphRows() below.
const int kGlyphF = 0;
const int kGlyphX = 1;
const int kGlyphD = 2;
const int kGlyphL = 3;
const int kGlyphS = 4;
const int kGlyph5 = 5;
const int kGlyphA = 6;

// Second plate, "DLSS5", drawn to the left of "FX" with kPlateGap between them on frames the
// dlss5 stage actually processed. Same glyph size and padding as FX, so its width follows the
// shader's own formula: 12 + n*15 + (n-1)*3 for n glyphs.
const int kDlssPlateWidth = 99;
const int kDlaaPlateWidth = 81;  // 12 + 4 * 15 + 3 * 3
const int kPlateGap = 4;

const char* kShaderSource =
    "#version 430\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(rgba16f, binding = 0) uniform image2D targetImage;\n"
    "layout(std140, binding = 0) uniform FxIndicatorConfigBlock {\n"
    "    vec4 params;\n"   // .x = originX, .y = originY, .z = glyph count, .w unused
    "    ivec4 glyphs[2];\n"  // up to 8 glyph codes, in reading order
    "};\n"
    "const int PLATE_H = 33;\n"
    "const int SCALE = 3;\n"
    "const int GLYPH_W = 5;\n"
    "const int GLYPH_H = 7;\n"
    "const int PAD_X = 6;\n"
    // 5x7 bitmap font, one row per entry, 5 bits used (MSB = leftmost column), row 0 = top.
    "int GlyphRow(int glyph, int row) {\n"
    "    const int F[7] = int[](31, 16, 16, 30, 16, 16, 16);\n"
    "    const int X[7] = int[](17, 10, 4, 4, 4, 10, 17);\n"
    "    const int D[7] = int[](30, 17, 17, 17, 17, 17, 30);\n"
    "    const int L[7] = int[](16, 16, 16, 16, 16, 16, 31);\n"
    "    const int S[7] = int[](15, 16, 16, 14, 1, 1, 30);\n"
    "    const int N5[7] = int[](31, 16, 30, 1, 1, 17, 14);\n"
    "    const int A[7] = int[](14, 17, 17, 31, 17, 17, 17);\n"
    "    if (glyph == 0) return F[row];\n"
    "    if (glyph == 1) return X[row];\n"
    "    if (glyph == 2) return D[row];\n"
    "    if (glyph == 3) return L[row];\n"
    "    if (glyph == 4) return S[row];\n"
    "    if (glyph == 5) return N5[row];\n"
    "    return A[row];\n"
    "}\n"
    "void main() {\n"
    "    int count = int(params.z);\n"
    "    int plateW = 2 * PAD_X + count * GLYPH_W * SCALE + (count - 1) * SCALE;\n"
    "    ivec2 local = ivec2(gl_GlobalInvocationID.xy);\n"
    "    if (local.x >= plateW || local.y >= PLATE_H) { return; }\n"
    "    ivec2 origin = ivec2(int(params.x), int(params.y));\n"
    "    ivec2 coord = origin + local;\n"
    "    ivec2 imgSize = imageSize(targetImage);\n"
    "    if (coord.x < 0 || coord.y < 0 || coord.x >= imgSize.x || coord.y >= imgSize.y) { return; }\n"
    "    bool isBorder = local.x == 0 || local.y == 0 || local.x == plateW - 1 || local.y == PLATE_H - 1;\n"
    "    int textOriginY = (PLATE_H - GLYPH_H * SCALE) / 2;\n"
    "    bool isGlyph = false;\n"
    "    if (!isBorder) {\n"
    "        int ly = local.y - textOriginY;\n"
    "        int lx = local.x - PAD_X;\n"
    "        int cell = (GLYPH_W + 1) * SCALE;\n"
    "        if (ly >= 0 && ly < GLYPH_H * SCALE && lx >= 0) {\n"
    "            int index = lx / cell;\n"
    "            int inCell = lx - index * cell;\n"
    "            if (index < count && inCell < GLYPH_W * SCALE) {\n"
    // GL image y increases UPWARD on screen (texel (0,0) is the bottom-left), but the rows
    // above are written top row first - flip, or every glyph is drawn upside down.
    "                int row = GLYPH_H - 1 - (ly / SCALE);\n"
    "                int col = inCell / SCALE;\n"
    "                int glyph = glyphs[index / 4][index % 4];\n"
    "                isGlyph = ((GlyphRow(glyph, row) >> (GLYPH_W - 1 - col)) & 1) != 0;\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    vec4 bg = imageLoad(targetImage, coord);\n"
    "    vec3 overlayColor;\n"
    "    float overlayAlpha;\n"
    "    if (isGlyph) {\n"
    "        overlayColor = vec3(1.0);\n"
    "        overlayAlpha = 1.0;\n"
    "    } else if (isBorder) {\n"
    "        overlayColor = vec3(0.85);\n"
    "        overlayAlpha = 0.9;\n"
    "    } else {\n"
    "        overlayColor = vec3(0.05);\n"
    "        overlayAlpha = 0.55;\n"
    "    }\n"
    "    vec3 result = mix(bg.rgb, overlayColor, overlayAlpha);\n"
    "    imageStore(targetImage, coord, vec4(result, bg.a));\n"
    "}\n";

struct FxIndicatorConfigData {
    float originX;
    float originY;
    float glyphCount;
    float pad;
    int glyphs[8];
};

struct PipelineState {
    bool initTried = false;
    bool initOk = false;
    // The GL context these cached objects belong to - see GetGlContextGeneration().
    unsigned int generation = 0;
    unsigned int program = 0;
    unsigned int configUbo = 0;
};

PipelineState g_state;

bool CompileAndLink(const GlComputeApi& gl, unsigned int& outProgram) {
    unsigned int shader = gl.glCreateShader(GL_COMPUTE_SHADER);
    gl.glShaderSource(shader, 1, &kShaderSource, nullptr);
    gl.glCompileShader(shader);

    int compiled = 0;
    gl.glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char log[2048];
        int logLen = 0;
        gl.glGetShaderInfoLog(shader, sizeof(log), &logLen, log);
        printf("[opengl32_enh_cpp] fx_indicator: FAILED to compile compute shader: %s\n", log);
        gl.glDeleteShader(shader);
        return false;
    }

    unsigned int program = gl.glCreateProgram();
    gl.glAttachShader(program, shader);
    gl.glLinkProgram(program);
    gl.glDeleteShader(shader);

    int linked = 0;
    gl.glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[2048];
        int logLen = 0;
        gl.glGetProgramInfoLog(program, sizeof(log), &logLen, log);
        printf("[opengl32_enh_cpp] fx_indicator: FAILED to link compute program: %s\n", log);
        gl.glDeleteProgram(program);
        return false;
    }

    outProgram = program;
    return true;
}

}  // namespace

void DrawPlate(const GlComputeApi& gl, unsigned int texture, int originX, int originY,
               const int* glyphs, int glyphCount, int plateWidth) {
    FxIndicatorConfigData configData{};
    configData.originX = (float)originX;
    configData.originY = (float)originY;
    configData.glyphCount = (float)glyphCount;
    for (int i = 0; i < glyphCount && i < 8; ++i) {
        configData.glyphs[i] = glyphs[i];
    }
    gl.glBindBuffer(GL_UNIFORM_BUFFER, g_state.configUbo);
    gl.glBufferData(GL_UNIFORM_BUFFER, sizeof(FxIndicatorConfigData), &configData, GL_DYNAMIC_DRAW);
    gl.glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_state.configUbo);

    gl.glUseProgram(g_state.program);
    gl.glBindImageTexture(0, texture, 0, 0, 0, GL_READ_WRITE, GL_RGBA16F);
    unsigned int groupsX = (unsigned int)((plateWidth + 7) / 8);
    unsigned int groupsY = (unsigned int)((kPlateHeight + 7) / 8);
    gl.glDispatchCompute(groupsX, groupsY, 1);
    // The next plate, and then the present blit, read this same texture.
    gl.glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_FRAMEBUFFER_BARRIER_BIT);
}

void DrawFxIndicator(unsigned int texture, int width, int height, bool dlss5Active,
                     bool dlaaActive) {
    const GlComputeApi& gl = GetGlComputeApi();
    if (!gl.loaded) {
        // No warning log here, unlike every other stage - this runs on every frame the
        // pipeline is active, and if GL 4.3 compute were really unavailable, every actual
        // effect stage already printed that warning once before this ever gets called.
        return;
    }

    // Cached programs belong to the GL context that built them. If that context is gone, drop
    // the handle rather than deleting it (the owning context freed it already, and glDelete*
    // now would hit an unrelated object) and rebuild against the current one.
    if (g_state.generation != GetGlContextGeneration()) {
        g_state = PipelineState{};
        g_state.generation = GetGlContextGeneration();
    }

    if (!g_state.initTried) {
        g_state.initTried = true;
        g_state.initOk = CompileAndLink(gl, g_state.program);
        if (g_state.initOk && g_state.configUbo == 0) {
            gl.glGenBuffers(1, &g_state.configUbo);
            gl.glBindBuffer(GL_UNIFORM_BUFFER, g_state.configUbo);
            gl.glBufferData(GL_UNIFORM_BUFFER, sizeof(FxIndicatorConfigData), nullptr, GL_DYNAMIC_DRAW);
        }
        if (!g_state.initOk) {
            printf("[opengl32_enh_cpp] fx_indicator: shader init failed, badge disabled until "
                   "the GL context changes\n");
        }
    }
    if (!g_state.initOk) {
        return;
    }

    // Too small to fit the badge with its corner margin - leave the frame alone rather than
    // drawing a clipped/garbled badge.
    if (width < kPlateWidth + 2 * kMargin || height < kPlateHeight + 2 * kMargin) {
        return;
    }

    // GL image/texture y increases UPWARD on screen (texel (0,0) is the bottom-left), so
    // "kMargin from the TOP" means the plate's origin (its bottom-left texel) sits kMargin
    // below the texture's top edge, not at kMargin itself - that would be the BOTTOM margin.
    const int originY = height - kMargin - kPlateHeight;
    const int fxOriginX = width - kMargin - kPlateWidth;
    static const int kFx[] = {kGlyphF, kGlyphX};
    DrawPlate(gl, texture, fxOriginX, originY, kFx, 2, kPlateWidth);

    // The DLSS5 and DLAA plates, right to left from FX, each only when it fits whole - never
    // clipped.
    int nextRight = fxOriginX - kPlateGap;
    if (dlss5Active && nextRight - kDlssPlateWidth >= kMargin) {
        static const int kDlss5[] = {kGlyphD, kGlyphL, kGlyphS, kGlyphS, kGlyph5};
        DrawPlate(gl, texture, nextRight - kDlssPlateWidth, originY, kDlss5, 5, kDlssPlateWidth);
        nextRight -= kDlssPlateWidth + kPlateGap;
    }
    if (dlaaActive && nextRight - kDlaaPlateWidth >= kMargin) {
        static const int kDlaa[] = {kGlyphD, kGlyphL, kGlyphA, kGlyphA};
        DrawPlate(gl, texture, nextRight - kDlaaPlateWidth, originY, kDlaa, 4, kDlaaPlateWidth);
    }

    unsigned int err = gl.glGetError();
    if (err != GL_NO_ERROR) {
        printf("[opengl32_enh_cpp] fx_indicator: glGetError() = 0x%04X after dispatch\n", err);
    }
}
