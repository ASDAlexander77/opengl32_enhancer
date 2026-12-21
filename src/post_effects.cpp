// Owns the shared post-effect pipeline: two RGBA16F ping-pong textures. Captures whatever
// framebuffer the game rendered into - the real back buffer, or the offscreen supersampling
// target when one is armed (see render_target.h) - into them exactly once per frame, chains every stage the config listed - in the
// order it listed them - by alternating which texture is "source" and which is "destination"
// (each stage's ApplyX reads one and writes the other, returning whether it actually wrote -
// see e.g. lut_grading.h's header comment for why a stage can legitimately no-op), and blits
// the final result back to the real back buffer exactly once. This replaces the old design where every effect captured
// and blitted independently (round-tripping through its own 8-bit RGBA8 texture even though
// five effects chain together in one frame) - working in float and capturing/blitting once
// meaningfully reduces the banding/precision loss that repeated 8-bit round-trips caused.
//
// Also owns the single GL state save/restore around the whole chain: since nothing outside
// this pipeline runs between the capture and the final blit, one outer save/restore here
// covers every stage - individual ApplyX functions don't need (and don't do) their own.
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "post_effects.h"
#include "perf_stats.h"
#include "config.h"
#include "render_target.h"
#include "debug_log.h"
#include "pixel_invert.h"
#include "bilinear_upscale.h"
#include "nis_effect.h"
#include "hdr_look.h"
#include "bloom.h"
#include "lut_grading.h"
#include "vignette.h"
#include "chromatic_aberration.h"
#include "taa.h"
#include "taa_jitter.h"
#include "dither.h"
#include "gamma.h"
#include "smaa.h"
#include "fsr.h"
#include "cas.h"
#include "nr.h"
#include "local_contrast.h"
#include "fx_indicator.h"
#include "depth_vignette.h"
#include "dof.h"
#include "fog.h"
#include "light_shafts.h"
#include "ssr.h"
#include "ssao.h"
#include "motion_blur.h"
#include "dlss5.h"
#include "dlss5_ipc.h"
#include "world_capture.h"
#include "modelview_capture.h"
#include "projection_capture.h"
#include "frame_dump.h"
#include "gl_loader.h"
#include "window_override.h"
#include "srgb_convert.h"
#include "hud_mask.h"

// Same no-<windows.h> discipline as the rest of this DLL (see config.cpp's equivalent block and
// wrapper.cpp's header comment): <windows.h> declares dllimport wgl*/gl* names that collide with
// wrapper.cpp's dllexport definitions of the same names. GetAsyncKeyState reads the keyboard
// without needing a message pump or a window hook, which is exactly why the frame dump is on a
// polled hotkey rather than a WndProc subclass - nothing about this DLL's relationship with the
// host process changes.
extern "C" {
    __declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey);
}

namespace {

const unsigned int GL_VIEWPORT                 = 0x0BA2;
const unsigned int GL_BACK                     = 0x0405;
const unsigned int GL_TEXTURE_2D               = 0x0DE1;
const unsigned int GL_TEXTURE0                 = 0x84C0;
const unsigned int GL_ACTIVE_TEXTURE           = 0x84E0;
const unsigned int GL_TEXTURE_BINDING_2D       = 0x8069;
const unsigned int GL_TEXTURE_MIN_FILTER       = 0x2801;
const unsigned int GL_TEXTURE_MAG_FILTER       = 0x2800;
const unsigned int GL_TEXTURE_WRAP_S           = 0x2802;
const unsigned int GL_TEXTURE_WRAP_T           = 0x2803;
const unsigned int GL_LINEAR                   = 0x2601;
const unsigned int GL_CLAMP_TO_EDGE            = 0x812F;
const unsigned int GL_RGBA16F                  = 0x881A;
const unsigned int GL_DEPTH_COMPONENT24        = 0x81A6;
const unsigned int GL_DEPTH_ATTACHMENT         = 0x8D00;
const unsigned int GL_DEPTH_BUFFER_BIT         = 0x00000100;
const unsigned int GL_CURRENT_PROGRAM          = 0x8B8D;
const unsigned int GL_FRAMEBUFFER              = 0x8D40;
const unsigned int GL_READ_FRAMEBUFFER         = 0x8CA8;
const unsigned int GL_DRAW_FRAMEBUFFER         = 0x8CA9;
const unsigned int GL_READ_FRAMEBUFFER_BINDING = 0x8CAA;
const unsigned int GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6;
const unsigned int GL_COLOR_ATTACHMENT0        = 0x8CE0;
const unsigned int GL_COLOR_BUFFER_BIT         = 0x00004000;
const unsigned int GL_NEAREST                  = 0x2600;
const unsigned int GL_UNIFORM_BUFFER           = 0x8A11;
const unsigned int GL_UNIFORM_BUFFER_BINDING   = 0x8A28;
const unsigned int GL_RGBA                     = 0x1908;
const unsigned int GL_UNSIGNED_BYTE            = 0x1401;
const unsigned int GL_DEPTH_COMPONENT          = 0x1902;
const unsigned int GL_FLOAT                    = 0x1406;
const unsigned int GL_NO_ERROR                 = 0;

struct PipelineTextures {
    bool valid = false;
    // The GL context these cached objects belong to - see GetGlContextGeneration().
    unsigned int generation = 0;
    // The DESTINATION-resolution ping-pong pair - the size most stages run at, and what every
    // stage after a real upscale (see ApplySelectedEffect()) runs at. Equal to the game's own
    // native render resolution whenever the real window isn't bigger than that (the common
    // case), in which case this is the ONLY pair in use, exactly as before this feature existed.
    int width = 0;
    int height = 0;
    unsigned int tex[2] = {0, 0};
    unsigned int presentFbo = 0;   // reused, re-attached to whichever tex[] is final each frame
    // The present resolve's draw framebuffer. presentFbo alone cannot serve, because a halving
    // step is a blit BETWEEN two of these textures and that needs a read attachment and a draw
    // attachment live at the same time. Only allocated when a resolve first needs it, so a
    // build that never supersamples never creates it. Shares presentFbo's lifetime otherwise -
    // neither is deleted on a size change, since an FBO is just a container for whatever is
    // attached to it this frame.
    unsigned int resolveFbo = 0;

    // EXPERIMENTAL (see depth_vignette.h). The depth attachment of whatever framebuffer the
    // game rendered into, blitted here once per frame, but only when a depth-consuming stage is actually listed - see
    // ApplySelectedEffect(). depthFbo exists purely as a blit target for depthTex; nothing ever
    // reads from it as a framebuffer otherwise. ALWAYS sized at the game's own native render
    // resolution (independent of width/height above) - that's the only resolution a depth buffer
    // actually exists at.
    unsigned int depthTex = 0;
    unsigned int depthFbo = 0;
    int depthWidth = 0;
    int depthHeight = 0;

    // The pristine back-buffer capture, kept only when a stage that needs the UNMODIFIED frame
    // is listed. By the time such a stage runs, the ping-pong buffers have been through ssao
    // and whatever else precedes it, so the frame as the game drew it has to be held
    // separately. Same native-resolution reasoning as depthTex. See motion_blur.h on what it
    // is compared against.
    unsigned int captureTex = 0;
    int captureWidth = 0;
    int captureHeight = 0;

    // A second ping-pong pair, sized at the game's own native render resolution, that only
    // exists while that native resolution is smaller than the real window (see
    // ApplySelectedEffect()): the initial capture and any stage listed before the upscaler run
    // here, until an upscale-capable stage (bilinear/nvscaler/fsr) copies the image over into
    // tex[]/width/height above at the window's real size.
    bool hasNativePair = false;
    int nativeWidth = 0;
    int nativeHeight = 0;
    unsigned int nativeTex[2] = {0, 0};
};

PipelineTextures g_pipeline;

unsigned int CreatePipelineTexture(const GlComputeApi& gl, int width, int height) {
    unsigned int texture = 0;
    gl.glGenTextures(1, &texture);
    gl.glBindTexture(GL_TEXTURE_2D, texture);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16F, width, height);
    return texture;
}

// EXPERIMENTAL (see depth_vignette.h). GL_NEAREST rather than GL_LINEAR: interpolating across a
// depth discontinuity (a near foreground edge against distant background) would blend two
// unrelated depths into a meaningless mid-value.
unsigned int CreateDepthTexture(const GlComputeApi& gl, int width, int height) {
    unsigned int texture = 0;
    gl.glGenTextures(1, &texture);
    gl.glBindTexture(GL_TEXTURE_2D, texture);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl.glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, width, height);
    return texture;
}

// `nativeWidth/nativeHeight` is the game's own render resolution (GL_VIEWPORT); `dstWidth/
// dstHeight` is the real window's client size - equal to native in the common case, larger when
// windowWidth/windowHeight (or a manual resize) makes the window bigger than what the game
// itself renders, which is what turns an upscale-capable stage into a REAL upscale rather than
// the same-size preview `scale` alone gives (see ApplySelectedEffect()'s header comment).
void EnsurePipelineTextures(const GlComputeApi& gl, int nativeWidth, int nativeHeight,
                             int dstWidth, int dstHeight, bool needDepth, bool needCapture) {
    // A context change invalidates every cached texture/FBO. Drop the handles rather than
    // deleting them (the owning context freed them already, and glDelete* now would hit
    // unrelated objects in the current context); everything below then recreates them.
    if (g_pipeline.generation != GetGlContextGeneration()) {
        g_pipeline = PipelineTextures{};
        g_pipeline.generation = GetGlContextGeneration();
    }

    // The destination-resolution pair - recreated only when that size actually changes.
    if (!g_pipeline.valid || g_pipeline.width != dstWidth || g_pipeline.height != dstHeight) {
        if (g_pipeline.valid) {
            gl.glDeleteTextures(2, g_pipeline.tex);
        }
        if (g_pipeline.presentFbo == 0) {
            gl.glGenFramebuffers(1, &g_pipeline.presentFbo);
        }
        g_pipeline.tex[0] = CreatePipelineTexture(gl, dstWidth, dstHeight);
        g_pipeline.tex[1] = CreatePipelineTexture(gl, dstWidth, dstHeight);
        g_pipeline.width = dstWidth;
        g_pipeline.height = dstHeight;
        g_pipeline.valid = true;
    }

    // The native-resolution pair only needs to exist while native and destination actually
    // differ - freed again if a later frame's native/window sizes end up matching (e.g. the game
    // changed its own video mode to match the window), so this feature costs nothing once it
    // isn't in play.
    bool needNativePair = (nativeWidth != dstWidth) || (nativeHeight != dstHeight);
    if (needNativePair) {
        if (!g_pipeline.hasNativePair || g_pipeline.nativeWidth != nativeWidth ||
            g_pipeline.nativeHeight != nativeHeight) {
            if (g_pipeline.hasNativePair) {
                gl.glDeleteTextures(2, g_pipeline.nativeTex);
            }
            g_pipeline.nativeTex[0] = CreatePipelineTexture(gl, nativeWidth, nativeHeight);
            g_pipeline.nativeTex[1] = CreatePipelineTexture(gl, nativeWidth, nativeHeight);
            g_pipeline.nativeWidth = nativeWidth;
            g_pipeline.nativeHeight = nativeHeight;
            g_pipeline.hasNativePair = true;
        }
    } else if (g_pipeline.hasNativePair) {
        gl.glDeleteTextures(2, g_pipeline.nativeTex);
        g_pipeline.nativeTex[0] = g_pipeline.nativeTex[1] = 0;
        g_pipeline.hasNativePair = false;
        g_pipeline.nativeWidth = g_pipeline.nativeHeight = 0;
    }

    // Depth is always native-resolution, and only allocated when a depth-consuming stage is
    // actually listed - everyone else pays nothing for this.
    if (needDepth && (g_pipeline.depthTex == 0 || g_pipeline.depthWidth != nativeWidth ||
                       g_pipeline.depthHeight != nativeHeight)) {
        if (g_pipeline.depthTex != 0) {
            gl.glDeleteTextures(1, &g_pipeline.depthTex);
            gl.glDeleteFramebuffers(1, &g_pipeline.depthFbo);
        }
        g_pipeline.depthTex = CreateDepthTexture(gl, nativeWidth, nativeHeight);
        gl.glGenFramebuffers(1, &g_pipeline.depthFbo);
        gl.glBindFramebuffer(GL_FRAMEBUFFER, g_pipeline.depthFbo);
        gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, g_pipeline.depthTex, 0);
        g_pipeline.depthWidth = nativeWidth;
        g_pipeline.depthHeight = nativeHeight;
    }

    // Same native-resolution, allocate-only-when-needed treatment as depthTex above, but a
    // plain RGBA16F color texture (via CreatePipelineTexture, matching world_capture.cpp's
    // format exactly) rather than a depth attachment - see captureTex's comment on
    // PipelineTextures.
    if (needCapture && (g_pipeline.captureTex == 0 || g_pipeline.captureWidth != nativeWidth ||
                         g_pipeline.captureHeight != nativeHeight)) {
        if (g_pipeline.captureTex != 0) {
            gl.glDeleteTextures(1, &g_pipeline.captureTex);
        }
        g_pipeline.captureTex = CreatePipelineTexture(gl, nativeWidth, nativeHeight);
        g_pipeline.captureWidth = nativeWidth;
        g_pipeline.captureHeight = nativeHeight;
    }
}

// True on the frame the dump hotkey transitions from up to down. Polling edge-triggers here
// rather than firing while held, since a held key would otherwise rewrite the dump every frame
// for as long as it is down.
bool ConsumeFrameDumpRequest(int frameDumpKey) {
    static bool wasDown = false;
    if (frameDumpKey == 0) {
        wasDown = false;
        return false;
    }
    bool isDown = (GetAsyncKeyState(frameDumpKey) & 0x8000) != 0;
    bool pressed = isDown && !wasDown;
    wasDown = isDown;
    return pressed;
}

// Edge-triggered like ConsumeFrameDumpRequest, with its own held-state.
bool ConsumeScreenshotRequest(int screenshotKey) {
    static bool wasDown = false;
    if (screenshotKey == 0) {
        wasDown = false;
        return false;
    }
    bool isDown = (GetAsyncKeyState(screenshotKey) & 0x8000) != 0;
    bool pressed = isDown && !wasDown;
    wasDown = isDown;
    return pressed;
}

// Saves the presented frame - the default framebuffer's back buffer, right after the present
// blit and before the game's SwapBuffers - as a 32-bit BMP. BMP because it needs no encoder
// (see frame_dump.h on avoiding image dependencies) and because its native row order is
// bottom-up, exactly what glReadPixels returns, so rows are written as read. The first free
// opengl32_enhancer_shot_NNN.bmp in the working directory is used, so shots never overwrite.
void SaveScreenshot(const GlComputeApi& gl, int width, int height) {
    if (width <= 0 || height <= 0) {
        return;
    }
    char path[64] = "";
    for (int i = 0; i < 1000; ++i) {
        snprintf(path, sizeof(path), "opengl32_enhancer_shot_%03d.bmp", i);
        FILE* probe = fopen(path, "rb");
        if (probe == nullptr) {
            break;
        }
        fclose(probe);
        path[0] = '\0';
    }
    if (path[0] == '\0') {
        printf("[opengl32_enh_cpp] screenshot: 1000 shots already saved, not writing another\n");
        return;
    }

    size_t bytes = (size_t)width * (size_t)height * 4;
    unsigned char* pixels = (unsigned char*)malloc(bytes);
    if (pixels == nullptr) {
        printf("[opengl32_enh_cpp] screenshot: out of memory for %dx%d\n", width, height);
        return;
    }
    const unsigned int GL_BGRA = 0x80E1;
    int savedReadFbo = 0;
    gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &savedReadFbo);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    gl.glReadBuffer(GL_BACK);
    gl.glReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, pixels);
    unsigned int err = gl.glGetError();
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned int)savedReadFbo);
    if (err != GL_NO_ERROR) {
        printf("[opengl32_enh_cpp] screenshot: glGetError() = 0x%04X reading the frame back\n", err);
        free(pixels);
        return;
    }
    for (size_t i = 3; i < bytes; i += 4) {
        pixels[i] = 255;   // the back buffer's alpha is meaningless; viewers may honour it
    }

    // BITMAPFILEHEADER (14 bytes) + BITMAPINFOHEADER (40), little-endian, 32 bpp, BI_RGB.
    unsigned char header[54] = {};
    auto put32 = [&](int at, unsigned int v) {
        header[at] = (unsigned char)v; header[at + 1] = (unsigned char)(v >> 8);
        header[at + 2] = (unsigned char)(v >> 16); header[at + 3] = (unsigned char)(v >> 24);
    };
    header[0] = 'B'; header[1] = 'M';
    put32(2, (unsigned int)(54 + bytes));
    put32(10, 54);
    put32(14, 40);
    put32(18, (unsigned int)width);
    put32(22, (unsigned int)height);   // positive: bottom-up rows, as read
    header[26] = 1;                    // planes
    header[28] = 32;                   // bits per pixel
    put32(34, (unsigned int)bytes);

    FILE* file = fopen(path, "wb");
    bool ok = file != nullptr && fwrite(header, 1, sizeof(header), file) == sizeof(header) &&
              fwrite(pixels, 1, bytes, file) == bytes;
    if (file != nullptr) {
        ok = (fclose(file) == 0) && ok;
    }
    free(pixels);
    if (ok) {
        printf("[opengl32_enh_cpp] screenshot: wrote '%s' (%dx%d)\n", path, width, height);
    } else {
        printf("[opengl32_enh_cpp] screenshot: FAILED to write '%s'\n", path);
    }
}

// Reads the game's finished frame straight off whatever framebuffer the game rendered into -
// color and depth both - and writes it out for the config editor. Deliberately reads THAT
// framebuffer rather than the pipeline's captured textures: this must be the unprocessed frame
// the game drew, and reading depth from it also means a dump needs no depth texture and
// therefore works regardless of whether any depth-consuming stage is listed.
//
// GetGameFramebuffer() rather than a literal 0, because the game does not always render into
// the default framebuffer any more - see render_target.h. It returns 0 whenever supersampling
// is not armed, so the unsupersampled case is byte-for-byte what it always was.
void DumpFrame(const GlComputeApi& gl, int width, int height, const char* path) {
    int savedReadFbo = 0;
    gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &savedReadFbo);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, GetGameFramebuffer());
    gl.glReadBuffer(GetGameReadBuffer());

    size_t texelCount = (size_t)width * (size_t)height;
    unsigned char* color = (unsigned char*)malloc(texelCount * 4);
    float* depth = (float*)malloc(texelCount * sizeof(float));
    if (color == nullptr || depth == nullptr) {
        printf("[opengl32_enh_cpp] frame_dump: out of memory for a %dx%d dump\n", width, height);
        free(color);
        free(depth);
        gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned int)savedReadFbo);
        return;
    }

    gl.glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, color);
    gl.glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    unsigned int err = gl.glGetError();

    ProjectionParams projection;
    bool hasProjection = GetCapturedProjection(projection);

    if (err != GL_NO_ERROR) {
        printf("[opengl32_enh_cpp] frame_dump: glGetError() = 0x%04X reading the frame back, "
               "not writing a dump\n", err);
    } else {
        if (!hasProjection) {
            printf("[opengl32_enh_cpp] frame_dump: no projection captured yet - dumping anyway, "
                   "but ssao cannot be tuned against this frame (see projection_capture.h)\n");
        }
        WriteFrameDump(path, width, height, hasProjection, projection, color, depth);
    }

    free(color);
    free(depth);
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned int)savedReadFbo);
}

// The stages that act on the 3D world rather than on the picture: they read depth (or, for
// lightshafts, look for a light source in the scene), so on a frame that drew no world - a
// loading screen, a menu, a cutscene plaque - they have nothing true to work with. Run anyway,
// they apply the LAST world frame's projection to whatever depth is left over: fog washes over a
// menu, ssr mirrors a loading screen, motionblur reprojects a plaque through a camera that is no
// longer there. These are also the stages whose output gets the HUD put back (see hud_mask.h).
bool IsSceneSpaceStage(EffectKind stage) {
    switch (stage) {
        case EffectKind::Ssao:
        case EffectKind::Dof:
        case EffectKind::Fog:
        case EffectKind::Ssr:
        case EffectKind::LightShafts:
        case EffectKind::DepthVignette:
        case EffectKind::MotionBlur:
        case EffectKind::Dlss5:
        case EffectKind::Dlaa:
            return true;
        default:
            return false;
    }
}

// Whether this frame does not continue the previous one, so anything temporal - taa's history,
// motionblur's camera delta - would be pairing two unrelated pictures. That is what changing
// rooms looked like: the first frame of the new room was resolved against the last frame of the
// old one (and against whatever the loading screen left in history in between), which showed
// as fragments of the previous scene's textures over the new one.
//
// A cut is any of: no world drawn this frame or the last; the render size changed; the camera
// history skipped a frame; or the camera moved further in one frame than anything but a
// teleport does. The camera tests only apply where a camera has ever been captured, so the
// config editor - which never captures one - is not treated as cutting on every frame.
bool DetectSceneCut(int width, int height, bool worldThisFrame) {
    static bool havePrevious = false;
    static bool previousWorld = false;
    static int previousWidth = 0;
    static int previousHeight = 0;

    bool cut = !havePrevious || !worldThisFrame || !previousWorld ||
               width != previousWidth || height != previousHeight;

    CameraMatrix current;
    CameraMatrix previous;
    if (!cut && GetCapturedCamera(current)) {
        if (!IsCameraHistoryContinuous() || !GetPreviousCamera(previous)) {
            cut = true;
        } else {
            CameraPose a, b;
            DecomposeCamera(current, a);
            DecomposeCamera(previous, b);
            float dx = a.position[0] - b.position[0];
            float dy = a.position[1] - b.position[1];
            float dz = a.position[2] - b.position[2];
            float moved = sqrtf(dx * dx + dy * dy + dz * dz);
            float facing = a.forward[0] * b.forward[0] + a.forward[1] * b.forward[1] +
                           a.forward[2] * b.forward[2];
            // 96 units is ~8 feet at Quake II scale in a single frame - several times a
            // running player's per-frame step even at 20fps. 0.5 is a 60-degree snap turn.
            // NaN fails both comparisons, so the !(...) form counts a garbage camera as a cut.
            if (!(moved < 96.0f) || !(facing > 0.5f)) {
                cut = true;
            }
        }
    }

    havePrevious = true;
    previousWorld = worldThisFrame;
    previousWidth = width;
    previousHeight = height;
    return cut;
}

// sRGB-encoded colour component -> linear light, the standard piecewise curve.
float SrgbToLinear(float c) {
    if (c <= 0.04045f) {
        return c / 12.92f;
    }
    return powf((c + 0.055f) / 1.055f, 2.4f);
}

}  // namespace

// Diagnostic for "motion blur is on but I see nothing", which has three quite different causes
// that look identical on screen: the stage never ran, it ran on a camera that did not move, or it
// ran correctly and something downstream undid it. One line separates them.
//
// The angle between the two cameras' forward vectors is the honest quantity to print. It needs no
// depth readback (which would stall the pipeline every frame), and rotation dominates the
// screen-space velocity for everything except geometry very close to the eye. Reads
// cameraLogInterval rather than adding a knob - the same interval that already validates the
// camera and world captures, for the same reason.
//
// Reading it: a near-zero angle while you are visibly turning means the camera history is wrong,
// not the blur. A healthy angle with wrote=no means a guard above rejected the frame. A healthy
// angle with wrote=yes means the blur really is being applied, and anything invisible after that
// is magnitude or a later stage.
void LogMotionBlurIfDue(const CameraMatrix& current, const CameraMatrix& previous, bool wrote) {
    int interval = GetAnaxConfig().cameraLogInterval;
    if (interval <= 0) {
        return;
    }
    static unsigned int frames = 0;
    unsigned int thisFrame = frames++;
    if ((thisFrame % (unsigned int)interval) != 0) {
        return;
    }

    // Row 2 of a view matrix is the camera's backward axis in world space (see DecomposeCamera in
    // modelview_capture.cpp, which negates it to get forward), so the dot product of the two
    // frames' rows is the cosine of the angle the view turned through.
    float dot = current.m[2] * previous.m[2] +
                current.m[6] * previous.m[6] +
                current.m[10] * previous.m[10];
    if (dot > 1.0f) { dot = 1.0f; }
    if (dot < -1.0f) { dot = -1.0f; }
    float degrees = acosf(dot) * 57.2957795f;

    printf("[opengl32_enh_cpp] motion_blur: frame %u turned %.3f deg since the previous frame, "
           "wrote=%s\n", thisFrame, degrees, wrote ? "yes" : "no");
}

// See post_effects.h. Every stage that passes g_pipeline.depthTex to its Apply*() in the switch
// below must be named here. `taa` is named because its real path, ApplyTaaReal(), takes
// g_pipeline.depthTex and unprojects it - it is a depth consumer like any other here. (Its
// TAA-lite fallback, ApplyTaa(), does not read depth; that is what
// StageIsSkippedWhenDepthUnavailable() below is for, and it is a question about what to do when
// depth is missing, not about whether the stage ever wants it.)
bool StageNeedsDepth(EffectKind stage) {
    switch (stage) {
        case EffectKind::DepthVignette:
        case EffectKind::Ssao:
        case EffectKind::Dof:
        case EffectKind::Fog:
        case EffectKind::Ssr:
        case EffectKind::MotionBlur:
        case EffectKind::Dlss5:
        case EffectKind::Dlaa:
        case EffectKind::Taa:
            return true;
        default:
            return false;
    }
}

// See post_effects.h.
ColorSpace ColorSpaceFor(EffectKind stage) {
    switch (stage) {
        case EffectKind::LutGrading:
        case EffectKind::Dither:
        case EffectKind::Gamma:
        // DLSS-NR is trained on tone-mapped, gamma-encoded SDR - see dlss5.h. DLAA is created
        // without IsHDR, i.e. for the same display-referred LDR input.
        case EffectKind::Dlss5:
        case EffectKind::Dlaa:
            return ColorSpace::Display;
        default:
            return ColorSpace::Linear;
    }
}

// See post_effects.h. Only asked about stages StageNeedsDepth() already returned true for, and
// only once the pipeline has moved past a real upscale, where the game's depth buffer no longer
// exists at the current resolution.
//
// `taa` is the one false, and deliberately not a general exemption: it is the only depth stage
// with a second, depth-free implementation to fall back to (ApplyTaa's motion-vector-free
// TAA-lite - see taa.h, which exposes both paths). Skipping it would silently delete a stage
// that used to work: `taa` after `bilinear`/`nvscaler`/`fsr` was the shipped effect= layout
// before the real path existed, and every such config would lose its anti-aliasing entirely for
// one log line. Every other depth stage here has nothing to run without depth, so skipping it
// and saying so is the whole of what can be done.
bool StageIsSkippedWhenDepthUnavailable(EffectKind stage) {
    return StageNeedsDepth(stage) && stage != EffectKind::Taa;
}

// See post_effects.h. Named stages are exactly the ones with an upscale mode (a `scale` that
// maps a smaller source across a larger destination); everything else either doesn't resize at
// all or resizes without reconstructing (e.g. the implicit stretch this file falls back to when
// hasRealUpscale is true and no such stage ran).
bool AnyUpscaleStageListed(const AnaxConfig& config) {
    for (int i = 0; i < config.stageCount; ++i) {
        switch (config.stages[i]) {
            case EffectKind::Bilinear:
            case EffectKind::NVScaler:
            case EffectKind::Fsr:
                return true;
            default:
                break;
        }
    }
    return false;
}

// See post_effects.h. The only case that must stay non-skipping is the one that regressed
// before this predicate existed: stageCount 0, no real upscale, supersampling active - the
// chain has nothing to run, but the present blit further down is still the only thing that
// puts the offscreen render target on screen, so skipping there means black.
bool ShouldSkipEffectChain(int stageCount, bool hasRealUpscale, bool supersampleActive) {
    return stageCount == 0 && !hasRealUpscale && !supersampleActive;
}

// See post_effects.h. Same reasoning as ShouldSkipEffectChain's supersampling term, one return
// earlier: with a render target armed, this function's present blit is the only thing that puts
// the offscreen image on the screen, so returning here shows the player nothing at all. That
// made effect=none + frameDumpKey=0 + renderWidth/renderHeight a black screen, and the
// end-to-end test could not see it because it inherited the shipped ini's frameDumpKey=0x7B and
// so never reached this return with all three of the other terms false.
bool ShouldSkipAllWork(int stageCount, int frameDumpKey, bool windowSizeOverrideActive,
                       bool supersampleActive) {
    return stageCount == 0 && frameDumpKey == 0 && !windowSizeOverrideActive &&
           !supersampleActive;
}

// See post_effects.h.
int ResolveHalvingSteps(int srcWidth, int srcHeight, int dstWidth, int dstHeight) {
    if (srcWidth <= 0 || srcHeight <= 0 || dstWidth <= 0 || dstHeight <= 0) {
        return 0;
    }
    int steps = 0;
    int w = srcWidth;
    int h = srcHeight;
    // Both axes halve together or neither does: the resolve must not change the aspect ratio
    // partway through, and the final blit is the only step allowed to stretch.
    //
    // The bound is a belt-and-braces stop, not a rule: each iteration halves, so 16 would
    // already take any representable size below any positive destination. It exists so that a
    // future change which makes the loop body stop shrinking cannot hang the game's swap.
    while (w / 2 >= dstWidth && h / 2 >= dstHeight && steps < 16) {
        w /= 2;
        h /= 2;
        ++steps;
    }
    return steps;
}

// See post_effects.h.
void FitPresentRect(int contentWidth, int contentHeight, int windowWidth, int windowHeight,
                    int& outX, int& outY, int& outWidth, int& outHeight) {
    outX = 0;
    outY = 0;
    outWidth = windowWidth;
    outHeight = windowHeight;
    if (contentWidth <= 0 || contentHeight <= 0 || windowWidth <= 0 || windowHeight <= 0) {
        return;
    }
    // Cross-multiplied in 64 bits: which side is wider, without a division.
    long long contentByWindow = (long long)contentWidth * windowHeight;
    long long windowByContent = (long long)windowWidth * contentHeight;
    if (contentByWindow < windowByContent) {
        // Window is wider than the content: full height, bars left and right.
        int w = (int)((contentByWindow + contentHeight / 2) / contentHeight);
        if (w * 100 >= windowWidth * 99) {
            return;
        }
        outWidth = w;
        outX = (windowWidth - w) / 2;
    } else if (contentByWindow > windowByContent) {
        // Window is taller than the content: full width, bars top and bottom.
        int h = (int)((windowByContent + contentWidth / 2) / contentWidth);
        if (h * 100 >= windowHeight * 99) {
            return;
        }
        outHeight = h;
        outY = (windowHeight - h) / 2;
    }
}

void ApplySelectedEffect(void* hdc) {
    // Idempotent, and cheap after the first call. Also covers the case where a game somehow
    // reaches a swap without ApplyWindowSizeOverride having run first.
    RedirectStdoutToDebugLog();

    const AnaxConfig& config = GetAnaxConfig();

    // Nothing to do at all - don't even reach GetGlComputeApi(). windowWidth/windowHeight being
    // configured counts as something to do (even with an empty effect= list and no frame dump),
    // since that alone can put the game's native resolution and the real window at odds - see
    // the native/dst split below - and this proxy needs to at least stretch-fill the window for
    // that, without the player having to also list an upscale stage just to avoid a small image
    // in the corner of a bigger window. Reaching the loader on a GPU that can't support the
    // effects is no longer a per-frame log: it resolves at most once per context (see
    // gl_loader.cpp's GetGlComputeApi).
    // Supersampling being armed also counts as something to do, for exactly the reason
    // ShouldSkipEffectChain() carries further down - the present blit below is the ONLY thing
    // that moves the offscreen render target onto the display. See ShouldSkipAllWork() in
    // post_effects.h.
    bool windowSizeOverrideActive = config.windowWidth > 0 && config.windowHeight > 0;
    if (ShouldSkipAllWork(config.stageCount, config.frameDumpKey, windowSizeOverrideActive,
                          IsSupersampleActive())) {
        return;
    }

    const GlComputeApi& gl = GetGlComputeApi();
    if (!gl.loaded) {
        // Every stage below independently no-ops and logs once when GL 4.3 compute support
        // is unavailable - skip the capture/blit machinery here too rather than round-trip
        // the back buffer through a pipeline nothing can actually run.
        return;
    }

    // Everything the GPU did since the previous swap belongs to the game - see perf_stats.h.
    PerfGpuMark("game");

    // Drain anything the app left pending before any stage of ours checks glGetError(). The
    // flag is global and carries no notion of who set it, so without this the first stage to
    // look reports the GAME's error as its own - see texture_effect.cpp, where exactly that
    // made a healthy CAS dispatch look like it was failing on every run.
    unsigned int pendingErr = gl.glGetError();
    if (pendingErr != GL_NO_ERROR) {
        static bool warnedPending = false;
        if (!warnedPending) {
            printf("[opengl32_enh_cpp] post_effects: the app had glGetError() = 0x%04X pending "
                   "at swap; draining it so it is not blamed on a stage\n", pendingErr);
            warnedPending = true;
        }
    }

    // The game's own render resolution - whatever it last set via glViewport.
    int viewport[4] = {0, 0, 0, 0};
    gl.glGetIntegerv(GL_VIEWPORT, viewport);
    int viewportX = viewport[0];
    int viewportY = viewport[1];
    int nativeWidth = viewport[2];
    int nativeHeight = viewport[3];
    if (nativeWidth <= 0 || nativeHeight <= 0) {
        return;
    }

    // With supersampling armed, what the game drew into is the offscreen render target, and its
    // size is known exactly rather than inferred. Taking the SIZE from GL_VIEWPORT instead would
    // assume the frame's LAST viewport is the full-frame one - a second empirical assumption on
    // top of render_target.h's documented first-viewport one, and one nothing checks: a game
    // that leaves a sub-viewport set at swap would have its frame captured, sized and presented
    // as if that sub-viewport were the whole image.
    //
    // This fixes the size for every consumer of it at once: the frame dump, the colour and depth
    // captures, the pipeline texture sizes, hasRealUpscale's comparison against the window, and
    // the present blit's source rectangle via curWidth/curHeight.
    //
    // It does NOT remove the assumption from this function entirely, and two readers of the live
    // viewport deliberately remain. viewportX/viewportY below are still the LAST viewport's
    // origin, so a game whose final pass targets an offset sub-viewport still fails
    // hasRealUpscale's origin test and loses reconstruction for that frame. And the degenerate
    // check just above still rejects the frame on the last viewport's size, so a game that ends
    // its frame on a zero-sized viewport is skipped even though the render target is fine. Both
    // are narrow and both self-heal on the next frame; neither is fixed here.
    if (IsSupersampleActive()) {
        GetRenderTargetSize(nativeWidth, nativeHeight);
    }

    // Before the pipeline runs, so the dump is the game's own unprocessed frame - which is what
    // the editor needs in order to apply stages to it itself. Always at the native resolution:
    // a dump is meant to capture exactly what the game drew, independent of any window resize.
    if (ConsumeFrameDumpRequest(config.frameDumpKey)) {
        DumpFrame(gl, nativeWidth, nativeHeight, config.frameDumpPath);
    }

    // The real window's client size. Whenever this is bigger than the game's own native render
    // resolution above, an upscale-capable stage (bilinear/nvscaler/fsr) becomes a REAL upscale -
    // reconstructing a genuinely smaller source up to fill the window - rather than the
    // same-size "preview a lower-res look" trick `scale` alone provides on a capture that was
    // already rendered at full size (see fsr.h's header comment). Falls back to the native size
    // (no mismatch, no behavior change from before this feature existed) if the window's size
    // can't be determined.
    //
    // The fallback is NOT nativeWidth/nativeHeight when supersampling is armed: those are then
    // the render target's size, which is deliberately LARGER than the window, so a failed query
    // would make the present blit a 1:1 copy of an oversized image into a smaller window - the
    // cropped-corner failure that blit's own comment warns about. The game's own full-frame
    // viewport is the right stand-in there, because that is what the window would be showing if
    // this feature were off. GetReferenceViewport leaves its arguments alone when no reference
    // has been latched yet, as does GetWindowClientSize when it fails.
    int fallbackWidth = nativeWidth;
    int fallbackHeight = nativeHeight;
    if (IsSupersampleActive()) {
        GetReferenceViewport(fallbackWidth, fallbackHeight);
    }
    int dstWidth = fallbackWidth;
    int dstHeight = fallbackHeight;
    GetWindowClientSize(hdc, dstWidth, dstHeight);
    if (dstWidth <= 0 || dstHeight <= 0) {
        dstWidth = fallbackWidth;
        dstHeight = fallbackHeight;
    }
    // The config editor presenting a loaded frame dump into a sub-rectangle of its window - see
    // SetExternalSourceFramebuffer in render_target.h. No-op in a game.
    GetExternalPresentSize(dstWidth, dstHeight);

    // keepAspect: from here on dstWidth/dstHeight is the centred rectangle inside the window
    // that keeps the game's aspect ratio, so every stage, upscale and resolve below works at the
    // size the image is really shown at; only the final blit offsets it, and the bars around it
    // are cleared to black there. The game's aspect is its own viewport - with supersampling
    // armed, the reference viewport the target was armed against, since the target's own size
    // is whatever renderWidth/renderHeight says. Not applied to the config editor's external
    // present, which already fits its frame to the preview area.
    int windowWidth = dstWidth;
    int windowHeight = dstHeight;
    int presentX = 0;
    int presentY = 0;
    if (config.keepAspect && !IsExternalSourceActive()) {
        int contentWidth = nativeWidth;
        int contentHeight = nativeHeight;
        if (IsWidescreenActive()) {
            // The game's view has been widened to fill the target - its shape IS the target's.
            GetRenderTargetSize(contentWidth, contentHeight);
        } else if (IsSupersampleActive()) {
            GetReferenceViewport(contentWidth, contentHeight);
        }
        FitPresentRect(contentWidth, contentHeight, windowWidth, windowHeight, presentX, presentY,
                       dstWidth, dstHeight);
    }
    bool hasBars = dstWidth != windowWidth || dstHeight != windowHeight;

    // Deliberately strict about what counts as "the game is rendering smaller than its window":
    //
    //   - The viewport must start at the back buffer's origin. A game whose final pass targets a
    //     SUB-viewport (a pillarboxed 4:3 view inside a wider window, a letterboxed cutscene) is
    //     not rendering small-and-then-scaled, it is rendering into part of a full-size buffer -
    //     treating it as an upscale would stretch that region over the whole window. The capture
    //     below reads from (0,0) regardless, so an offset viewport also wouldn't be the region
    //     the upscale then blew up.
    //   - The window must be strictly BIGGER on both axes. A client area smaller than the render
    //     resolution (windowWidth/windowHeight set below the game's own mode, or a frame caught
    //     mid-resize) would otherwise produce a ratio above 1.0, which every upscaler either
    //     clamps away or rejects outright.
    //
    // Anything that fails these falls through to the original same-size path: captured, run
    // through the chain and blitted back exactly where it came from.
    bool hasRealUpscale = viewportX == 0 && viewportY == 0 &&
                           dstWidth > nativeWidth && dstHeight > nativeHeight;

    // Supersampling usually supersedes an upscale stage still listed in effect=: it already
    // renders above the window and downsamples on present, so that stage's source and
    // destination are the same size by the time it would run and it falls back to its same-size
    // behaviour. USUALLY, not always - renderWidth can be set above the game's own resolution
    // but still below the window's (a 640x480 game, renderWidth=960, a 1920-wide window), and
    // then the target really is smaller than the window and the stage really does reconstruct.
    // hasRealUpscale is precisely that distinction, so it decides which of these two is true
    // rather than the message asserting the first unconditionally. Purely informational either
    // way; nothing about the chain changes here.
    if (IsSupersampleActive()) {
        static bool warnedUpscalerSuperseded = false;
        if (!warnedUpscalerSuperseded && AnyUpscaleStageListed(config)) {
            if (hasRealUpscale) {
                printf("[opengl32_enh_cpp] post_effects: supersampling is active at %dx%d, but "
                       "the window is %dx%d - the upscale stage in effect= still reconstructs "
                       "the difference\n", nativeWidth, nativeHeight, dstWidth, dstHeight);
            } else {
                printf("[opengl32_enh_cpp] post_effects: supersampling is active, so the upscale "
                       "stage in effect= has nothing left to reconstruct and falls back to its "
                       "same-size behaviour\n");
            }
            warnedUpscalerSuperseded = true;
        }
    }

    // The exact ratio that maps the real (physically smaller) native-resolution source across a
    // destination-sized output - see fsr.h/bilinear_upscale.cpp/nis_effect.cpp: their `scale`
    // describes a virtual source grid laid over the full output size, which is precisely what a
    // genuinely smaller physical source texture needs.
    float realUpscaleRatio = hasRealUpscale ? (float)nativeWidth / (float)dstWidth : 1.0f;

    if (hasRealUpscale) {
        // The upscalers apply one scalar ratio to both axes - correct as long as native and
        // window share an aspect ratio, which is what setting windowWidth/windowHeight to a clean
        // multiple of the game's own resolution gives you. A mismatched aspect ratio still runs
        // (using the width ratio), it just comes out stretched vertically - flagged once rather
        // than silently producing a subtly wrong image.
        float heightRatio = (float)nativeHeight / (float)dstHeight;
        static bool warnedAspect = false;
        if (!warnedAspect && fabsf(realUpscaleRatio - heightRatio) > 0.01f) {
            printf("[opengl32_enh_cpp] post_effects: native resolution %dx%d and window %dx%d "
                   "don't share an aspect ratio - an upscale stage will stretch the image\n",
                   nativeWidth, nativeHeight, dstWidth, dstHeight);
            warnedAspect = true;
        }
    }

    // See ShouldSkipEffectChain() in post_effects.h for why supersampling being active is part
    // of this decision.
    if (ShouldSkipEffectChain(config.stageCount, hasRealUpscale, IsSupersampleActive())) {
        return;
    }

    int savedActiveTexture = 0;
    gl.glGetIntegerv(GL_ACTIVE_TEXTURE, &savedActiveTexture);
    // Every unit any stage binds on (0..4 - nis_effect's coefficient tables are the highest),
    // not just unit 0. id Tech 2-era engines cache their per-unit bindings and skip a
    // glBindTexture they think is redundant, so a unit left pointing at one of our pipeline
    // textures is sampled by the game's next multitextured draw - see texture_effect.cpp,
    // where the same mistake drew menu art as solid white quads.
    const int kPipelineUnits = 5;
    int savedUnitBinding[kPipelineUnits] = {};
    for (int unit = kPipelineUnits - 1; unit >= 0; --unit) {
        gl.glActiveTexture(GL_TEXTURE0 + unit);
        gl.glGetIntegerv(GL_TEXTURE_BINDING_2D, &savedUnitBinding[unit]);
    }
    int savedProgram = 0;
    gl.glGetIntegerv(GL_CURRENT_PROGRAM, &savedProgram);
    int savedReadFbo = 0;
    gl.glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &savedReadFbo);
    int savedDrawFbo = 0;
    gl.glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &savedDrawFbo);
    int savedUniformBuffer = 0;
    gl.glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &savedUniformBuffer);

    bool needDepth = false;
    for (int i = 0; i < config.stageCount; ++i) {
        if (StageNeedsDepth(config.stages[i])) {
            needDepth = true;
            break;
        }
    }
    bool needCapture = AnyStageNeedsWorldCapture(config);
    EnsurePipelineTextures(gl, nativeWidth, nativeHeight, dstWidth, dstHeight, needDepth, needCapture);

    auto restoreState = [&]() {
        gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned int)savedReadFbo);
        gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (unsigned int)savedDrawFbo);
        gl.glUseProgram((unsigned int)savedProgram);
        gl.glBindBufferBase(GL_UNIFORM_BUFFER, 0, (unsigned int)savedUniformBuffer);
        gl.glBindBuffer(GL_UNIFORM_BUFFER, (unsigned int)savedUniformBuffer);
        for (int unit = kPipelineUnits - 1; unit >= 0; --unit) {
            gl.glActiveTexture(GL_TEXTURE0 + unit);
            gl.glBindTexture(GL_TEXTURE_2D, (unsigned int)savedUnitBinding[unit]);
        }
        gl.glActiveTexture((unsigned int)savedActiveTexture);
    };

    // The pair of ping-pong textures actually in use right now: the native-resolution pair
    // whenever native and destination sizes actually differ (g_pipeline.hasNativePair, set by
    // EnsurePipelineTextures above) - covering BOTH directions that can produce a mismatch, a
    // real upscale (dst bigger than native; nothing has reconstructed up to the window's size
    // yet) and supersampling (native bigger than dst; nothing has downsampled to the window's
    // size yet, which is what Task 5's present blit alone does) - otherwise directly the
    // destination pair, which IS the native-resolution pair, size-for-size, when there's no
    // mismatch at all. Deliberately NOT keyed on hasRealUpscale alone: that condition is false
    // throughout a supersampled frame (dst is smaller than native, not bigger), so capturing
    // nativeWidth x nativeHeight pixels into g_pipeline.tex - sized at the SMALLER dst
    // resolution - overflowed the destination texture (GL_INVALID_VALUE from
    // glCopyTexSubImage2D below) and skipped the frame with nothing presented, silently
    // reintroducing the black screen Task 4's ShouldSkipEffectChain fix was meant to prevent.
    unsigned int* pair = g_pipeline.hasNativePair ? g_pipeline.nativeTex : g_pipeline.tex;

    // Force the read framebuffer to the one the game rendered into before capture, same
    // reasoning as every individual effect used to: whatever the host app had bound as its
    // read framebuffer at swap time would otherwise still be bound here. That is the live back
    // buffer normally, and the offscreen supersampling target when one is armed - see
    // render_target.h, and note GetGameReadBuffer() exists because glReadBuffer(GL_BACK) is
    // invalid against a framebuffer object. Always captures at the NATIVE resolution - the real
    // size of what the game actually drew, regardless of how much bigger the window is.
    gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, GetGameFramebuffer());
    gl.glReadBuffer(GetGameReadBuffer());
    gl.glBindTexture(GL_TEXTURE_2D, pair[0]);
    gl.glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, nativeWidth, nativeHeight);

    if (needCapture && g_pipeline.captureTex != 0) {
        gl.glBindTexture(GL_TEXTURE_2D, g_pipeline.captureTex);
        gl.glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, nativeWidth, nativeHeight);
    }

    unsigned int captureErr = gl.glGetError();
    if (captureErr != GL_NO_ERROR) {
        printf("[opengl32_enh_cpp] post_effects: glGetError() = 0x%04X after capture, "
               "skipping this frame\n", captureErr);
        restoreState();
        return;
    }

    // Blit the depth attachment of whatever the game rendered into onto g_pipeline.depthTex,
    // same read-framebuffer reasoning as the color capture above. No glReadBuffer call here, and
    // that is not an omission: the read-buffer selector is a colour concept and a depth blit
    // does not consult it. Only attempted when a stage that
    // consumes depth is actually listed - everyone else pays nothing for this. A blit error
    // (e.g. this GL context's pixel format has no depth buffer at all) is logged once and leaves
    // depthCaptured false, which makes the depth-consuming stages below no-op for this frame
    // exactly like any other stage that can't run. Always native resolution - see depthTex's
    // comment on PipelineTextures.
    //
    // A depth blit additionally requires the two depth FORMATS to match exactly, and the default
    // framebuffer's usually does not: ask a driver for 24 depth bits and it typically hands back
    // D24S8 (or D32), against depthTex's DEPTH_COMPONENT24, and the blit fails with
    // GL_INVALID_OPERATION on every frame. That silently switched off every depth stage
    // whenever supersampling was off - including on the config editor's synthetic scene, which
    // is why its ssao/ssr/fog/dof sliders did nothing. glCopyTexSubImage2D into a depth texture
    // reads the read framebuffer's depth with format conversion, so it is the fallback; once the
    // blit has failed under a context, that context goes straight to the copy.
    bool depthCaptured = false;
    if (needDepth) {
        static unsigned int copyDepthGeneration = 0;
        bool useCopy = copyDepthGeneration == GetGlContextGeneration();
        unsigned int depthErr = GL_NO_ERROR;
        if (!useCopy) {
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_pipeline.depthFbo);
            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, GetGameFramebuffer());
            gl.glBlitFramebuffer(0, 0, nativeWidth, nativeHeight, 0, 0, nativeWidth, nativeHeight,
                                  GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            depthErr = gl.glGetError();
            if (depthErr != GL_NO_ERROR) {
                printf("[opengl32_enh_cpp] post_effects: depth blit failed (0x%04X) - the "
                       "framebuffer's depth format differs from the capture's; copying depth "
                       "instead\n", depthErr);
                copyDepthGeneration = GetGlContextGeneration();
                useCopy = true;
            }
        }
        if (useCopy) {
            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, GetGameFramebuffer());
            gl.glBindTexture(GL_TEXTURE_2D, g_pipeline.depthTex);
            gl.glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, nativeWidth, nativeHeight);
            depthErr = gl.glGetError();
        }
        depthCaptured = (depthErr == GL_NO_ERROR);
        if (!depthCaptured) {
            static bool warnedNoDepth = false;
            if (!warnedNoDepth) {
                printf("[opengl32_enh_cpp] post_effects: glGetError() = 0x%04X capturing depth, "
                       "depth-based stages will no-op until this changes\n", depthErr);
                warnedNoDepth = true;
            }
        }
    }

    PerfGpuMark("capture");

    // Scene state for this frame - see IsSceneSpaceStage() and DetectSceneCut() above.
    // worldThisFrame is only allowed to veto when a camera has ever been seen: the config editor
    // never captures one, and its loaded-frame view may not set a frustum at all.
    CameraMatrix anyCamera;
    bool gameHasCamera = GetCapturedCamera(anyCamera);
    bool worldThisFrame = WasProjectionCapturedThisFrame() || !gameHasCamera;
    bool sceneCut = DetectSceneCut(nativeWidth, nativeHeight, worldThisFrame);
    if (sceneCut) {
        ResetTaaHistory();
        ResetDlss5History();
    }

    // The world-only frame and the pristine capture, for the HUD mask after scene stages. The
    // mask is rebuilt from them once this frame, on the first restore - see hud_mask.h.
    InvalidateHudMask();
    unsigned int hudWorldTex = 0;
    int hudWorldW = 0, hudWorldH = 0;
    bool hudMaskAvailable = needCapture && g_pipeline.captureTex != 0 &&
                            GetWorldOnlyFrame(hudWorldTex, hudWorldW, hudWorldH) &&
                            hudWorldW == nativeWidth && hudWorldH == nativeHeight &&
                            g_pipeline.captureWidth == nativeWidth &&
                            g_pipeline.captureHeight == nativeHeight;

    // Run the stages in exactly the order the config listed them - there is no hard-coded
    // pipeline order any more, and no distinction between a "primary" effect and an "addon".
    // `cur` indexes whichever ping-pong texture currently holds the live image (within `pair`);
    // a stage reads it, writes the other one, and only when the stage reports it actually wrote
    // does `cur` flip to follow the image (see e.g. lut_grading.h for why a stage can
    // legitimately no-op). A stage that no-ops therefore drops out of the chain cleanly instead
    // of handing the next stage an untouched buffer.
    //
    // `atNativeRes` tracks which side of a real upscale the pipeline is currently on. It starts
    // true (the just-captured image is native-resolution) and flips, at most once, the moment
    // the FIRST upscale-capable stage (bilinear/nvscaler/fsr) actually runs while hasRealUpscale
    // is set - from then on `pair`/`cur`/curWidth/curHeight all refer to the destination
    // (window-sized) pair instead, exactly like every stage always has when there's no real
    // upscale in play at all.
    int cur = 0;
    int curWidth = nativeWidth;
    int curHeight = nativeHeight;
    bool atNativeRes = true;
    static bool warnedDepthAfterUpscale = false;

    // The sRGB bracket opens here - see srgb_convert.h and the design doc. The frame the game
    // drew is sRGB-encoded; every stage below wants light. Decoding once here and encoding
    // once on present is what makes the whole chain correct, rather than each stage having to
    // know about the encoding.
    //
    // Decoded into pair[1] and the ping-pong advanced, exactly like a stage - the conversion
    // IS a stage in every respect except that the user did not list it. It sits here, just
    // below the ping-pong's own declarations rather than up at the capture itself, because
    // cur/curWidth/curHeight are what it advances and they do not exist any earlier; nothing
    // between the capture and this point touches colour.
    ColorSpace space = ColorSpace::Display;
    // ...unless the first stage is nr, which decodes as it loads its tile - see nr.h. The
    // conversion check inside the loop below hands it the encoded frame instead.
    bool firstStageDecodes = config.stageCount > 0 && config.stages[0] == EffectKind::Nr;
    if (config.srgbCorrect && !firstStageDecodes) {
        if (ApplySrgbDecode(pair[cur], pair[1 - cur], curWidth, curHeight)) {
            cur = 1 - cur;
            space = ColorSpace::Linear;
        }
        // captureTex is deliberately NOT decoded, and this is the trap: it LOOKS like a frame
        // that ought to be linear alongside the rest of the pipeline, and it is not read as
        // light anywhere. Its only two consumers, taa.cpp and motion_blur.cpp, each fetch it at
        // exactly one place - inside IsHud - where it is compared against worldTex and against
        // nothing else:
        //
        //     IsHud(c) = any(abs(captureTex[c] - worldTex[c]) > 1/128)
        //
        // A difference between two textures is space-invariant as long as BOTH sides share a
        // space. worldTex belongs to world_capture.h and nothing here converts it, so decoding
        // captureTex alone converts one operand of that comparison and not the other. Mid-grey
        // is 0.5 encoded and 0.214 linear - a delta of 0.286, thirty-six times the threshold -
        // so every non-black pixel would read as HUD, motionblur would return its source
        // frame-wide and taa's reprojected resolve would be bypassed everywhere. The feature
        // would silently switch both stages off rather than make them more correct.
        //
        // Decoding BOTH would be self-consistent but still worse: the threshold is documented
        // in both shaders as sitting "just clear of 8-bit quantisation (1/255)", which is a
        // claim about ENCODED values. Decoding compresses differences near black, so the mask
        // would quietly lose sensitivity in shadows. Leaving the pair encoded is the calibrated
        // choice, not merely the cheap one. The pipeline image those stages actually filter
        // arrives separately, through currentTex/colorTex, and that one IS linear.
    }

    PerfGpuMark("srgb decode");

    // A stage that another stage already performed inside its own pass this frame (acestonemap
    // fused into bloom - see bloom.h) - skipped when the loop reaches it.
    int fusedIntoPrevious = -1;
    // Whether the dlss5 stage really produced this frame - drives the badge's DLSS5 plate.
    bool dlss5Ran = false;
    bool dlaaRan = false;
    for (int i = 0; i < config.stageCount; ++i) {
        EffectKind stage = config.stages[i];
        if (i == fusedIntoPrevious) {
            PerfGpuMark(EffectNameFor(stage));
            continue;
        }

        // No world on screen this frame - see IsSceneSpaceStage().
        if (IsSceneSpaceStage(stage) && !worldThisFrame) {
            continue;
        }

        // The game's depth buffer only exists at its own native resolution (see depthTex's
        // comment on PipelineTextures) - once the chain has moved on to the larger destination
        // resolution there is no depth data left to sample, so a depth-consuming stage listed
        // after the upscaler can only no-op. Logged once so a misordered effect= list is
        // diagnosable instead of silently doing nothing.
        //
        // `taa` is the one depth stage that is NOT dropped here, because it is the one with a
        // depth-free fallback to run instead - see StageIsSkippedWhenDepthUnavailable() above
        // for why that is not a general exemption. It falls through with taaRealPathAvailable
        // false, which is what its case below tests to decline the real path: running that
        // path here would hand it a native-resolution depth buffer against a window-resolution
        // frame. The fallback still runs, so NotifyTaaRealPathRan(false) is still reached and
        // the jitter still disarms.
        bool isDepthStage = StageNeedsDepth(stage);
        bool taaRealPathAvailable = true;
        if (isDepthStage && !atNativeRes) {
            if (StageIsSkippedWhenDepthUnavailable(stage)) {
                if (!warnedDepthAfterUpscale) {
                    printf("[opengl32_enh_cpp] post_effects: '%s' is listed after an upscale "
                           "stage - the game's depth buffer only exists at its native "
                           "resolution, so this stage is being skipped. List ssao/dof/fog/ssr/"
                           "motionblur/depthvignette BEFORE bilinear/nvscaler/fsr in effect= "
                           "instead.\n", EffectNameFor(stage));
                    warnedDepthAfterUpscale = true;
                }
                continue;
            }

            taaRealPathAvailable = false;
            static bool warnedTaaAfterUpscale = false;
            if (!warnedTaaAfterUpscale) {
                printf("[opengl32_enh_cpp] post_effects: 'taa' is listed after an upscale stage "
                       "- the game's depth buffer only exists at its native resolution, so the "
                       "reprojected path is unavailable at this position and the "
                       "motion-vector-free fallback runs instead (sub-pixel jitter stays off, "
                       "since nothing is resolving it). List 'taa' BEFORE bilinear/nvscaler/fsr "
                       "in effect= to get the real one.\n");
                warnedTaaAfterUpscale = true;
            }
        }

        bool isUpscaleStage = (stage == EffectKind::Bilinear || stage == EffectKind::NVScaler ||
                                stage == EffectKind::Fsr);
        // Only the FIRST upscale-capable stage still at native resolution performs the real
        // resolution change - any later one (e.g. a second upscaler listed by mistake) just runs
        // at destination resolution like any other same-size stage, using config.scale as usual.
        bool doRealUpscale = isUpscaleStage && atNativeRes && hasRealUpscale;

        // NVScaler (NIS) is only defined for a 1x..2x resize: nis_effect.cpp's
        // NVScalerUpdateConfig rejects a ratio outside [0.5, 1] outright, and being a public
        // entry point it has no way to know it is being called once per frame. Skip the stage
        // rather than hand it a ratio it will refuse every frame - the implicit stretch after
        // this loop still fills the window, and fsr/bilinear have no such limit.
        if (doRealUpscale && stage == EffectKind::NVScaler && realUpscaleRatio < 0.5f) {
            static bool warnedNvScalerRange = false;
            if (!warnedNvScalerRange) {
                printf("[opengl32_enh_cpp] post_effects: 'nvscaler' cannot upscale beyond 2x "
                       "(window %dx%d is more than double the game's %dx%d), so it is being "
                       "skipped. Use 'fsr' or 'bilinear' for this ratio.\n",
                       dstWidth, dstHeight, nativeWidth, nativeHeight);
                warnedNvScalerRange = true;
            }
            continue;
        }

        unsigned int src = pair[cur];
        unsigned int dst;
        int dstW, dstH;
        if (doRealUpscale) {
            dst = g_pipeline.tex[0];
            dstW = dstWidth;
            dstH = dstHeight;
        } else {
            dst = pair[1 - cur];
            dstW = curWidth;
            dstH = curHeight;
        }

        // config.scale is deliberately NOT used for a real upscale: it would additionally
        // simulate a lower-res look on top of a resize that is already real.
        float upscaleRatio = doRealUpscale ? realUpscaleRatio : config.scale;

        // The image is in whatever space the last stage left it in; this stage may want the
        // other one. Only generated when they actually disagree, so a chain that is entirely
        // Linear (the common case) pays for the bracket and nothing more.
        // Dither can do the sRGB encode itself, in the same pass - see dither.h.
        bool ditherEncodes = config.srgbCorrect && stage == EffectKind::Dither &&
                             space == ColorSpace::Linear;
        // nr can do the opening decode itself, likewise - see nr.h.
        bool nrDecodes = config.srgbCorrect && stage == EffectKind::Nr &&
                         space == ColorSpace::Display;
        if (config.srgbCorrect && ColorSpaceFor(stage) != space && !ditherEncodes && !nrDecodes) {
            bool converted = (space == ColorSpace::Display)
                                 ? ApplySrgbDecode(pair[cur], pair[1 - cur], curWidth, curHeight)
                                 : ApplySrgbEncode(pair[cur], pair[1 - cur], curWidth, curHeight);
            if (converted) {
                cur = 1 - cur;
                space = ColorSpaceFor(stage);
                // src and dst were taken from the ping-pong a few lines above and the
                // conversion has just advanced it, so both are stale. Left alone, this stage
                // would read the pre-conversion texture - and when it is not a real upscale it
                // would also WRITE the texture it is reading, a feedback loop that is obvious
                // on screen and silent in a suite that never lists a display-space stage. A
                // real upscale keeps its own destination (g_pipeline.tex[0]), which the
                // ping-pong does not name, so only dst outside that case needs recomputing.
                src = pair[cur];
                if (!doRealUpscale) {
                    dst = pair[1 - cur];
                }
            }
        }

        bool wrote = false;
        // Set by a scene stage that already left HUD pixels untouched in its own pass, so the
        // separate restore below is not run on top of it.
        bool hudRestoredByStage = false;
        // This frame's HUD mask for a scene stage that skips HUD pixels in its own pass (depth
        // vignette, fog, ssr, lightshafts, ssao - see each one's header), or 0 where the separate
        // restore below is the only option: off the native-resolution grid the mask does not
        // describe this image.
        auto stageHudMask = [&]() -> unsigned int {
            if (!hudMaskAvailable || !atNativeRes || dstW != nativeWidth || dstH != nativeHeight) {
                return 0;
            }
            return GetHudMaskTexture(hudWorldTex, g_pipeline.captureTex, dstW, dstH);
        };
        switch (stage) {
            case EffectKind::None:
                break;
            case EffectKind::Invert:
                wrote = ApplyInvert(src, dst, dstW, dstH);
                break;
            case EffectKind::Bilinear:
                wrote = ApplyBilinearUpscale(src, dst, dstW, dstH, upscaleRatio);
                break;
            case EffectKind::Cas:
                wrote = ApplyCas(src, dst, dstW, dstH, config.sharpness);
                break;
            case EffectKind::Fsr:
                wrote = ApplyFsr(src, dst, dstW, dstH, upscaleRatio, config.sharpness,
                                 config.fsrDenoise, config.fsrFilmGrain);
                break;
            case EffectKind::NVScaler:
                wrote = ApplyNVScaler(src, dst, dstW, dstH, upscaleRatio, config.sharpness);
                break;
            case EffectKind::AcesToneMap:
                wrote = ApplyHdrLook(src, dst, dstW, dstH, config.acesStrength);
                break;
            case EffectKind::Bloom: {
                // acestonemap straight after bloom is applied in bloom's composite - see bloom.h.
                // Both are linear-space, per-pixel at the end, and at the same resolution, so
                // nothing that would have happened between them is skipped.
                bool fuseToneMap = i + 1 < config.stageCount &&
                                   config.stages[i + 1] == EffectKind::AcesToneMap;
                wrote = ApplyBloom(src, dst, dstW, dstH, config.bloomThreshold, config.bloomIntensity,
                                   fuseToneMap ? config.acesStrength : -1.0f);
                if (wrote && fuseToneMap) {
                    fusedIntoPrevious = i + 1;
                }
                break;
            }
            case EffectKind::Sharpen:
                wrote = ApplyNVSharpen(src, dst, dstW, dstH, config.sharpness);
                break;
            case EffectKind::LutGrading:
                wrote = ApplyLutGrading(src, dst, dstW, dstH, config.lutPath, config.lutStrength);
                break;
            case EffectKind::Vignette:
                wrote = ApplyVignette(src, dst, dstW, dstH, config.vignetteIntensity, config.vignetteRadius);
                break;
            case EffectKind::ChromaticAberration:
                wrote = ApplyChromaticAberration(src, dst, dstW, dstH, config.chromaticAberrationStrength);
                break;
            case EffectKind::Taa: {
                // The real path needs depth, both projections, both cameras and the pre-HUD
                // capture. Any one missing falls back to ApplyTaa's motion-vector-free path
                // rather than guessing - and the report back to taa_jitter.h is what arms or
                // disarms the NEXT frame's jitter, so it must happen on BOTH paths, every
                // frame this stage runs. Jitter that nothing resolves is pure added shimmer.
                ProjectionParams taaCur;
                ProjectionParams taaPrev;
                CameraMatrix taaCamCur;
                CameraMatrix taaCamPrev;
                unsigned int taaWorldTex = 0;
                int taaWorldW = 0, taaWorldH = 0;
                // taaRealPathAvailable is false only when this stage was listed after a real
                // upscale: g_pipeline.depthTex is then the game's native-resolution depth and
                // dstW/dstH are the window's, so the real path must decline rather than be fed
                // mismatched inputs. The gate above has already logged it once.
                bool taaHaveInputs = taaRealPathAvailable &&
                                     depthCaptured && GetCapturedProjection(taaCur) &&
                                     GetPreviousProjection(taaPrev) &&
                                     GetCapturedCamera(taaCamCur) &&
                                     GetPreviousCamera(taaCamPrev) &&
                                     GetWorldOnlyFrame(taaWorldTex, taaWorldW, taaWorldH) &&
                                     g_pipeline.captureTex != 0;

                bool ranReal = false;
                if (taaHaveInputs) {
                    // Split out from taaHaveInputs for the same reason motionblur's is below:
                    // a size mismatch is a diagnosable event, not one of several legitimately
                    // transient "not available yet" conditions. Behaviour is the same either
                    // way - the fallback path runs this frame.
                    bool taaDimsMatch = taaWorldW == dstW && taaWorldH == dstH &&
                                        g_pipeline.captureWidth == dstW &&
                                        g_pipeline.captureHeight == dstH;
                    if (!taaDimsMatch) {
                        static bool warnedTaaDimMismatch = false;
                        if (!warnedTaaDimMismatch) {
                            printf("[opengl32_enh_cpp] post_effects: taa's captured inputs "
                                   "don't match this frame's size (world %dx%d, capture %dx%d, "
                                   "need %dx%d) - the viewport likely changed between this "
                                   "frame's first glOrtho and now. The motion-vector-free "
                                   "fallback runs until the sizes agree again.\n",
                                   taaWorldW, taaWorldH, g_pipeline.captureWidth,
                                   g_pipeline.captureHeight, dstW, dstH);
                            warnedTaaDimMismatch = true;
                        }
                    } else {
                        // The previous frustum as CAPTURED is the jittered one. History holds
                        // the previous frame's resolved output, which is defined at pixel
                        // centres, so the projection into it must be unjittered - subtract
                        // exactly the offset that was applied to THAT frame, not this one.
                        float prevDx = 0.0f, prevDy = 0.0f;
                        if (GetPreviousTaaJitterApplied(prevDx, prevDy)) {
                            taaPrev.left -= prevDx;
                            taaPrev.right -= prevDx;
                            taaPrev.bottom -= prevDy;
                            taaPrev.top -= prevDy;
                        }

                        // THIS frame's offset, by contrast, stays on taaCur - the depth
                        // buffer really was rendered with the jittered frustum - and is handed
                        // over separately so the resolve can take it back off the history fetch
                        // coordinate. Unprojecting jittered and projecting unjittered finds the
                        // scene point; history is indexed on the pixel grid, and the two differ
                        // by exactly this. It is the one legitimate use of GetTaaJitterApplied
                        // here, as against GetPreviousTaaJitterApplied above.
                        float curDx = 0.0f, curDy = 0.0f;
                        GetTaaJitterApplied(curDx, curDy);

                        float taaReprojection[16];
                        MotionBlurReprojection(taaCamCur, taaCamPrev, taaReprojection);
                        wrote = ApplyTaaReal(src, dst, g_pipeline.depthTex, taaWorldTex,
                                             g_pipeline.captureTex, dstW, dstH, taaCur, taaPrev,
                                             taaReprojection, curDx, curDy, config.taaBlend);
                        ranReal = wrote;
                    }
                }

                if (!ranReal) {
                    wrote = ApplyTaa(src, dst, dstW, dstH, config.taaBlend,
                                     config.shimmerSuppression);
                }
                NotifyTaaRealPathRan(ranReal);
                break;
            }
            case EffectKind::Dither:
                wrote = ApplyDither(src, dst, dstW, dstH, config.ditherStrength, ditherEncodes);
                if (wrote && ditherEncodes) {
                    space = ColorSpace::Display;
                }
                break;
            case EffectKind::Gamma:
                wrote = ApplyGamma(src, dst, dstW, dstH, config.gamma, config.brightness);
                break;
            case EffectKind::Dlss5:
            case EffectKind::Dlaa: {
                // dlaa is the same transport and inputs, run through DLSS Super Resolution at
                // DLAA quality instead of DLSS-NR; it resolves taa's jitter (armed below).
                const bool dlaa = stage == EffectKind::Dlaa;
                // The same inputs taa's real path needs, minus the HUD pair (the generic
                // restore below handles HUD pixels for this stage). Anything missing - or the
                // host not up yet - leaves wrote false and the frame untouched; see dlss5.h.
                ProjectionParams nrCur;
                ProjectionParams nrPrev;
                CameraMatrix nrCamCur;
                CameraMatrix nrCamPrev;
                if (depthCaptured && GetCapturedProjection(nrCur) &&
                    GetPreviousProjection(nrPrev) && GetCapturedCamera(nrCamCur) &&
                    GetPreviousCamera(nrCamPrev)) {
                    // As in the taa case: the previous frustum loses ITS jitter, the current
                    // one keeps its own (the depth was rendered with it) and the offset is
                    // handed over separately.
                    float prevDx = 0.0f, prevDy = 0.0f;
                    if (GetPreviousTaaJitterApplied(prevDx, prevDy)) {
                        nrPrev.left -= prevDx;
                        nrPrev.right -= prevDx;
                        nrPrev.bottom -= prevDy;
                        nrPrev.top -= prevDy;
                    }
                    float curDx = 0.0f, curDy = 0.0f;
                    GetTaaJitterApplied(curDx, curDy);
                    float jitterUvX = curDx / (nrCur.right - nrCur.left);
                    float jitterUvY = curDy / (nrCur.top - nrCur.bottom);
                    float nrReprojection[16];
                    MotionBlurReprojection(nrCamCur, nrCamPrev, nrReprojection);
                    Dlss5Params nrParams;
                    nrParams.intensity = config.dlss5Intensity;
                    nrParams.toneStrength = config.dlss5ToneStrength;
                    nrParams.structureStrength = config.dlss5StructureStrength;
                    nrParams.model = config.dlss5Model;
                    nrParams.autoMask = config.dlss5AutoMask;
                    nrParams.skinStrength = config.dlss5SkinStrength;
                    nrParams.hostPath = config.dlss5HostPath;
                    nrParams.timeoutMs = config.dlss5TimeoutMs;
                    nrParams.feature = dlaa ? kDlss5FeatureDlaa : kDlss5FeatureNeuralRendering;
                    wrote = ApplyDlss5(src, dst, g_pipeline.depthTex, dstW, dstH, nrCur, nrPrev,
                                       nrReprojection, jitterUvX, jitterUvY,
                                       jitterUvX * (float)dstW, jitterUvY * (float)dstH,
                                       nrParams);
                    (dlaa ? dlaaRan : dlss5Ran) = wrote;
                }
                if (dlaa) {
                    NotifyDlaaRan(wrote);
                }
                break;
            }
            case EffectKind::Smaa:
                wrote = ApplySmaa(src, dst, dstW, dstH);
                break;
            case EffectKind::Nr:
                wrote = ApplyNr(src, dst, dstW, dstH, config.nrIntensity, config.nrPasses,
                                 config.nrColorStrength, config.nrTonePreservation,
                                 config.nrGrainPreservation, nrDecodes);
                if (wrote && nrDecodes) {
                    space = ColorSpace::Linear;
                }
                break;
            case EffectKind::LocalContrast:
                wrote = ApplyLocalContrast(src, dst, dstW, dstH, config.localStructureStrength,
                                            config.localToneStrength);
                break;
            case EffectKind::DepthVignette: {
                // Restores the HUD itself, in its own pass - see depth_vignette.h.
                unsigned int dvMask = stageHudMask();
                wrote = depthCaptured && ApplyDepthVignette(src, dst, g_pipeline.depthTex, dstW, dstH,
                                                              config.depthVignetteIntensity,
                                                              config.depthVignetteThreshold, dvMask);
                hudRestoredByStage = wrote && dvMask != 0;
                break;
            }
            case EffectKind::LightShafts:
                // No depth and no projection: the light is found in the colour buffer itself,
                // so this is the one late-era stage with no scene-geometry prerequisites.
            {
                unsigned int lsMask = stageHudMask();
                wrote = ApplyLightShafts(src, dst, dstW, dstH, config.shaftsIntensity,
                                          config.shaftsDensity, config.shaftsDecay,
                                          config.shaftsThreshold, lsMask);
                hudRestoredByStage = wrote && lsMask != 0;
                break;
            }
            case EffectKind::Ssr: {
                // Reconstructs view-space positions and normals from depth, so it needs the
                // projection for the same reason ssao does.
                ProjectionParams ssrProjection;
                // The camera is optional where the projection is not: without a projection raw
                // depth cannot be unprojected at all, but without a camera the gate simply falls
                // back to view-space up - the behaviour this stage shipped with. So this is
                // computed outside the short-circuit and handed over as nullptr when absent.
                CameraMatrix ssrCamera;
                float ssrWorldUp[3] = {0.0f, 0.0f, 0.0f};
                const float* ssrWorldUpPtr = nullptr;
                if (GetCapturedCamera(ssrCamera)) {
                    SsrViewSpaceWorldUp(ssrCamera, (SsrWorldUpAxis)config.ssrWorldUpAxis,
                                        ssrWorldUp);
                    ssrWorldUpPtr = ssrWorldUp;
                }
                wrote = depthCaptured && GetCapturedProjection(ssrProjection) &&
                         ApplySsr(src, dst, g_pipeline.depthTex, dstW, dstH, ssrProjection,
                                  ssrWorldUpPtr,
                                  config.ssrIntensity, config.ssrMaxDistance,
                                  config.ssrThickness, config.ssrUpThreshold, stageHudMask());
                hudRestoredByStage = wrote && stageHudMask() != 0;
                break;
            }
            case EffectKind::MotionBlur: {
                // Needs four things the frame may not have: depth, a projection, both cameras,
                // and a world-only capture. Any one missing no-ops the stage rather than
                // guessing - see motion_blur.h.
                ProjectionParams mbProjection;
                CameraMatrix mbCurrent;
                CameraMatrix mbPrevious;
                unsigned int worldTex = 0;
                int worldW = 0, worldH = 0;
                // !sceneCut: across a cut the two cameras belong to different places, and the
                // "velocity" between them is a teleport, not motion.
                bool mbHaveInputs = !sceneCut && depthCaptured &&
                                    GetCapturedProjection(mbProjection) &&
                                    GetCapturedCamera(mbCurrent) && GetPreviousCamera(mbPrevious) &&
                                    GetWorldOnlyFrame(worldTex, worldW, worldH) &&
                                    g_pipeline.captureTex != 0;
                if (mbHaveInputs) {
                    // Split out from mbHaveInputs above so a size mismatch - the viewport
                    // changing between this frame's first glOrtho (when world_capture.cpp
                    // latched worldTex) and this later point in the same frame - is
                    // diagnosable rather than silently sitting in the same guard as four
                    // legitimately-transient "not available yet" conditions. Same
                    // warn-once-with-the-actual-numbers pattern as warnedDepthAfterUpscale
                    // above; behaviour is unchanged either way - no blur this frame.
                    bool mbDimsMatch = worldW == dstW && worldH == dstH &&
                                       g_pipeline.captureWidth == dstW &&
                                       g_pipeline.captureHeight == dstH;
                    if (!mbDimsMatch) {
                        static bool warnedMotionBlurDimMismatch = false;
                        if (!warnedMotionBlurDimMismatch) {
                            printf("[opengl32_enh_cpp] post_effects: motionblur's captured "
                                   "inputs don't match this frame's size (world %dx%d, capture "
                                   "%dx%d, need %dx%d) - the viewport likely changed between "
                                   "this frame's first glOrtho and now. Stage skipped until the "
                                   "sizes agree again.\n",
                                   worldW, worldH, g_pipeline.captureWidth,
                                   g_pipeline.captureHeight, dstW, dstH);
                            warnedMotionBlurDimMismatch = true;
                        }
                    } else {
                        float reprojection[16];
                        MotionBlurReprojection(mbCurrent, mbPrevious, reprojection);
                        wrote = ApplyMotionBlur(src, dst, g_pipeline.depthTex, worldTex,
                                                g_pipeline.captureTex, dstW, dstH, mbProjection,
                                                reprojection, config.motionBlurStrength,
                                                config.motionBlurMaxRadius);
                        LogMotionBlurIfDue(mbCurrent, mbPrevious, wrote);
                    }
                }
                break;
            }
            case EffectKind::Fog: {
                // World-unit distances, so it needs the projection for the same reason dof does.
                ProjectionParams fogProjection;
                // fogColor is picked as a display colour (it is what the editor's colour picker
                // shows), so on a linear chain it has to be decoded first. Mixed in raw, 0.55
                // grey is treated as 0.55 LIGHT - about 0.77 on screen - and even a 3% fog
                // lifts dark scenes into a visible haze.
                float fogR = config.fogColorR, fogG = config.fogColorG, fogB = config.fogColorB;
                if (space == ColorSpace::Linear) {
                    fogR = SrgbToLinear(fogR);
                    fogG = SrgbToLinear(fogG);
                    fogB = SrgbToLinear(fogB);
                }
                wrote = depthCaptured && GetCapturedProjection(fogProjection) &&
                         ApplyFog(src, dst, g_pipeline.depthTex, dstW, dstH, fogProjection,
                                  config.fogStart, config.fogEnd, config.fogIntensity,
                                  fogR, fogG, fogB, stageHudMask());
                hudRestoredByStage = wrote && stageHudMask() != 0;
                break;
            }
            case EffectKind::Dof: {
                // Needs the projection for the same reason ssao does - dof.h's distances are in
                // world units, and raw depth cannot be turned into those without the frustum.
                ProjectionParams dofProjection;
                wrote = depthCaptured && GetCapturedProjection(dofProjection) &&
                         ApplyDof(src, dst, g_pipeline.depthTex, dstW, dstH, dofProjection,
                                  config.dofFocusDistance, config.dofFocusRange,
                                  config.dofBlurStrength);
                break;
            }
            case EffectKind::Ssao: {
                // Unlike every other stage, this needs the game's projection to unproject depth
                // - see ssao.h. GetCapturedProjection() is false until the game first sets up a
                // 3D view (menu-only frames), which no-ops the stage rather than guessing.
                ProjectionParams projection;
                wrote = depthCaptured && GetCapturedProjection(projection) &&
                         ApplySsao(src, dst, g_pipeline.depthTex, dstW, dstH, projection,
                                   config.ssaoRadius, config.ssaoIntensity, config.ssaoBias,
                                   stageHudMask());
                hudRestoredByStage = wrote && stageHudMask() != 0;
                break;
            }
        }
        // Undo the stage's change wherever the game drew HUD over the world - see hud_mask.h.
        // motionblur already skips HUD pixels itself. Only at native resolution, which is the
        // only resolution the world-only frame and the pristine capture exist at.
        if (wrote && !hudRestoredByStage && hudMaskAvailable && atNativeRes &&
            IsSceneSpaceStage(stage) && stage != EffectKind::MotionBlur &&
            dstW == nativeWidth && dstH == nativeHeight) {
            ApplyHudRestore(src, dst, hudWorldTex, g_pipeline.captureTex, dstW, dstH);
        }
        PerfGpuMark(EffectNameFor(stage));

        if (wrote) {
            if (doRealUpscale) {
                pair = g_pipeline.tex;
                cur = 0;
                curWidth = dstWidth;
                curHeight = dstHeight;
                atNativeRes = false;
            } else {
                cur = 1 - cur;
            }
        }
    }

    // No listed stage performed the resolution change - effect=none, an all-no-op pipeline, or
    // simply no bilinear/nvscaler/fsr stage in the list. Stretch the native image up to fill the
    // real window anyway: without this, a window forced bigger than the game's own render
    // resolution would show the game's frame in only one corner, the rest left showing whatever
    // was there before.
    if (hasRealUpscale && atNativeRes) {
        float autoRatio = (float)nativeWidth / (float)dstWidth;
        bool wrote = ApplyBilinearUpscale(pair[cur], g_pipeline.tex[0], dstWidth, dstHeight, autoRatio);
        if (wrote) {
            pair = g_pipeline.tex;
            cur = 0;
            curWidth = dstWidth;
            curHeight = dstHeight;
            atNativeRes = false;
        }
    }

    // Draws directly on top of the final texture, unconditionally - not a stage, doesn't
    // participate in the src/dst chain above. Gated on stageCount rather than just reaching this
    // point, since the implicit stretch above can also get here with an empty effect= list (only
    // windowWidth/windowHeight configured) - the badge is specifically about the effect=
    // pipeline having run, not about this proxy having touched the frame at all.
    if (config.fxIndicator && config.stageCount > 0) {
        DrawFxIndicator(pair[cur], curWidth, curHeight, dlss5Ran, dlaaRan);
    }

    // Present: blit whichever texture ended up final back onto the real back buffer, at
    // whichever resolution it ended up at - curWidth/curHeight is dstWidth/dstHeight once a real
    // upscale (explicit or the implicit stretch above) has run, or nativeWidth/nativeHeight
    // (== dstWidth/dstHeight when there's no real upscale in play) if it never did.
    //
    // The source rectangle is curWidth/curHeight and not GetRenderTargetSize() even on a
    // supersampled frame, and that is not the GL_VIEWPORT assumption it looks like:
    // nativeWidth/nativeHeight IS the render target's size on such a frame, set from
    // GetRenderTargetSize() at the top of this function, and curWidth/curHeight tracks the image
    // from there. Reading the target's size again here would be wrong in the one case where the
    // two legitimately differ - supersampling armed AND the target still smaller than the
    // window, where an upscale stage has moved the image to dstWidth/dstHeight.
    int presentWidth = IsSupersampleActive() ? dstWidth : curWidth;
    int presentHeight = IsSupersampleActive() ? dstHeight : curHeight;

    // THE RESOLVE, part one: bring the image to within 2x of the window by exact halvings.
    //
    // A single shrinking GL_LINEAR blit is ONE bilinear tap - a 2x2 box at best, and only where
    // the destination pixel's centre happens to fall. At exactly 2x that is the whole answer;
    // at 4x it reads 4 of every 16 source texels and at 5x, 4 of every 25, so the samples
    // supersampling just paid 16x or 25x the fill rate to produce are thrown away and the image
    // aliases anyway. Each halving here is itself a GL_LINEAR blit, but an EXACT 2:1 one, which
    // is a true 2x2 box average - so N of them average a 2^N x 2^N box and the final blit below
    // covers the remainder. See ResolveHalvingSteps in post_effects.h.
    //
    // Ping-pongs within `pair`, writing into the top-left sub-rectangle of the other texture:
    // both members of a pair are the same size, and a blit's rectangles are explicit, so the
    // shrinking image simply occupies less of an unchanged allocation each step. That is why
    // this needs no textures of its own - only the second framebuffer, because a blit between
    // two of them needs a read attachment and a draw attachment at once.
    //
    // steps is 0 whenever the source is already within 2x, which includes every frame with
    // supersampling off - so this whole block is skipped and the present stays the single blit
    // it has always been.

    // The resolve's halvings are averages, and averages are the whole reason this feature
    // exists - so the resolve must see light. A chain ending in a display-space stage is
    // decoded once more first.
    //
    // Conditional on there BEING halvings - and this is where the coverage actually ends. This
    // decode only reaches the halving loop below; the encode that closes the bracket runs right
    // after that loop and BEFORE the remainder blit in part two below, so only an EXACT
    // power-of-two ratio (2x, 4x, 8x...) resolves entirely in linear light. At 3x, one halving
    // here runs linear and the residual 1.5x shrink in part two runs on already-encoded values.
    // Below 2x, steps is 0: the whole downsample IS that single remainder blit, on encoded
    // values, so srgbCorrect changes nothing about the resolve at that ratio at all.
    // ResolveHalvingSteps explicitly supports 3x and 5x, so this is not a corner case - it is a
    // known follow-up. Not fixed here: shrinking the remainder in linear too is a structural
    // change to the present path and needs its own non-power-of-two test: this file's suite
    // only exercises exact 2x and 4x, so it cannot see the gap.
    //
    // Without this, the SHIPPED effect= line - which ends '... dither, gamma', both
    // display-space stages - would have gone straight back into the bug this feature fixes.
    int steps = ResolveHalvingSteps(curWidth, curHeight, presentWidth, presentHeight);
    if (config.srgbCorrect && steps > 0 && space == ColorSpace::Display) {
        if (ApplySrgbDecode(pair[cur], pair[1 - cur], curWidth, curHeight)) {
            cur = 1 - cur;
            space = ColorSpace::Linear;
        }
    }
    if (steps > 0) {
        if (g_pipeline.resolveFbo == 0) {
            gl.glGenFramebuffers(1, &g_pipeline.resolveFbo);
        }
        for (int step = 0; step < steps; ++step) {
            int halfWidth = curWidth / 2;
            int halfHeight = curHeight / 2;
            gl.glBindFramebuffer(GL_READ_FRAMEBUFFER, g_pipeline.presentFbo);
            gl.glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                      pair[cur], 0);
            gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_pipeline.resolveFbo);
            gl.glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                                      pair[1 - cur], 0);
            gl.glBlitFramebuffer(0, 0, curWidth, curHeight, 0, 0, halfWidth, halfHeight,
                                 GL_COLOR_BUFFER_BIT, GL_LINEAR);
            cur = 1 - cur;
            curWidth = halfWidth;
            curHeight = halfHeight;
        }
    }

    // The bracket closes here. After the resolve, so the halvings above averaged light -
    // encoding first would have fixed the chain while leaving the largest single instance of
    // the bug (the downsample) in place.
    if (config.srgbCorrect && space == ColorSpace::Linear) {
        if (ApplySrgbEncode(pair[cur], pair[1 - cur], curWidth, curHeight)) {
            cur = 1 - cur;
            space = ColorSpace::Display;
        }
    }

    gl.glBindFramebuffer(GL_FRAMEBUFFER, g_pipeline.presentFbo);
    gl.glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pair[cur], 0);
    gl.glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    // With supersampling armed the finished image is larger than the window, and THIS BLIT IS
    // THE RESOLVE - the linear shrink is what turns the extra samples into antialiasing. Without
    // it the blit is the 1:1 copy it has always been.
    // dstWidth/dstHeight is the window's client size, computed near the top of this same
    // function - NOT the game's own viewport, which is the size the image would have been
    // WITHOUT this feature. Blitting to that would put the finished frame in a corner.
    // THE RESOLVE, part two: the remainder, which after the halvings above is always under 2x.
    //
    // The filter is chosen by comparing the rectangles rather than by asking whether
    // supersampling is armed. Those two questions used to have the same answer and no longer
    // do: an exact 2x, 4x or 8x ratio now arrives here already resolved to the window's size,
    // and an interpolating filter on a 1:1 blit is at best a no-op and at worst a driver's
    // rounding. Everything that is still shrinking - the non-power-of-two remainders - gets
    // GL_LINEAR, exactly as before. With supersampling off this is 1:1 and therefore GL_NEAREST,
    // which is the filter that path has always used.
    // keepAspect's bars. Cleared every frame: without supersampling the game drew its own
    // (stretched) frame across the whole back buffer, and either way the back buffer's contents
    // outside the image are otherwise undefined after a swap. The game's scissor test would clip
    // the clear, so it is lifted for the clear and put back.
    if (hasBars && gl.glClearBufferfv != nullptr && gl.glIsEnabled != nullptr &&
        gl.glEnable != nullptr && gl.glDisable != nullptr) {
        const unsigned int GL_SCISSOR_TEST_CAP = 0x0C11;
        const unsigned int GL_COLOR_BUFFER = 0x1800;
        bool scissorOn = gl.glIsEnabled(GL_SCISSOR_TEST_CAP) != 0;
        if (scissorOn) {
            gl.glDisable(GL_SCISSOR_TEST_CAP);
        }
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        gl.glClearBufferfv(GL_COLOR_BUFFER, 0, black);
        if (scissorOn) {
            gl.glEnable(GL_SCISSOR_TEST_CAP);
        }
    }

    bool exactSize = (curWidth == presentWidth && curHeight == presentHeight);
    gl.glBlitFramebuffer(0, 0, curWidth, curHeight, presentX, presentY, presentX + presentWidth,
                         presentY + presentHeight, GL_COLOR_BUFFER_BIT,
                         exactSize ? GL_NEAREST : GL_LINEAR);

    unsigned int err = gl.glGetError();
    if (err != GL_NO_ERROR) {
        printf("[opengl32_enh_cpp] post_effects: glGetError() = 0x%04X after present\n", err);
    }
    PerfGpuMark("present");

    if (ConsumeScreenshotRequest(config.screenshotKey)) {
        SaveScreenshot(gl, hasBars ? windowWidth : presentWidth,
                       hasBars ? windowHeight : presentHeight);
    }

    restoreState();
}
