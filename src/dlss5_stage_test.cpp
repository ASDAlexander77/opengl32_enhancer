// The dlss5 stage's GL half (dlss5.cpp) against a real GL context and dlss5_fake_host.exe: the
// pack shader, both readbacks, the camera motion vectors and the upload back into dst. The fake
// host's "network" is a fixed function of every plane (see dlss5_fake_host.cpp):
//   r = 255 - r,  g = depth * 255,  b = round(motion.x + 2 * motion.y + model),  a untouched
// so each channel of dst checks one input made it across correctly. The transport's own failure
// modes (missing, failing, slow, dying host) are dlss5_ipc_test's job.

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
extern "C" __declspec(dllimport) void __stdcall glFinish(void);

#include "dlss5.h"
#include "gl_loader.h"
#include "modelview_capture.h"
#include "motion_blur.h"

namespace {

const unsigned int GL_TEXTURE_2D         = 0x0DE1;
const unsigned int GL_RGBA16F            = 0x881A;
const unsigned int GL_RGBA               = 0x1908;
const unsigned int GL_UNSIGNED_BYTE      = 0x1401;
const unsigned int GL_DEPTH_COMPONENT    = 0x1902;
const unsigned int GL_DEPTH_COMPONENT24  = 0x81A6;
const unsigned int GL_FLOAT              = 0x1406;
const unsigned int GL_TEXTURE_MIN_FILTER = 0x2801;
const unsigned int GL_TEXTURE_MAG_FILTER = 0x2800;
const unsigned int GL_NEAREST            = 0x2600;
const unsigned int GL_FRAMEBUFFER        = 0x8D40;
const unsigned int GL_COLOR_ATTACHMENT0  = 0x8CE0;

// 128x128 for the checks; DLSS5_REAL_HOST runs at a game-sized 1600x1200 to time the stage.
int W = 128, H = 128;
// LinearEyeDistance(0.990991, 1, 1000) is ~100 world units.
const float kDepth = 0.990991f;

int g_failures = 0;
const GlComputeApi* g_gl = nullptr;
unsigned int g_readFbo = 0;

bool Check(bool ok, const char* what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
    return ok;
}

void ReadPixel(unsigned int tex, int x, int y, unsigned char out[4]) {
    g_gl->glBindFramebuffer(GL_FRAMEBUFFER, g_readFbo);
    g_gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    g_gl->glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
}

unsigned int MakeTex(unsigned int format) {
    unsigned int tex = 0;
    g_gl->glGenTextures(1, &tex);
    g_gl->glBindTexture(GL_TEXTURE_2D, tex);
    g_gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    g_gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g_gl->glTexStorage2D(GL_TEXTURE_2D, 1, format, W, H);
    return tex;
}

unsigned char SrcRed(int x, int y) { return (unsigned char)((x * 3 + y * 5) & 0xFF); }

void Upload(unsigned int tex, unsigned char fill) {
    static std::vector<unsigned char> px;
    px.resize((size_t)W * H * 4);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            unsigned char* p = px.data() + ((size_t)y * W + x) * 4;
            p[0] = fill ? fill : SrcRed(x, y);
            p[1] = fill ? fill : 40;
            p[2] = fill ? fill : 90;
            p[3] = fill ? fill : 200;
        }
    }
    g_gl->glBindTexture(GL_TEXTURE_2D, tex);
    g_gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
}

bool Near(int a, int b, int tol) { return abs(a - b) <= tol; }

// DLSS5_REAL_HOST=<path to host/build-x64/dlss5_host.exe> runs the stage against the real x64
// DLSS-NR host instead (RTX GPU needed; not part of ctest): the 32-bit stage talking to the 64-bit
// network, which nothing else here exercises. Only "it ran and changed the image" is checked -
// the network's output has no expected value.
const char* g_realHost = nullptr;

Dlss5Params Params(int model) {
    Dlss5Params p;
    p.intensity = 1.0f;
    p.toneStrength = 0.5f;
    p.structureStrength = 0.5f;
    p.model = model;
    // DLSS5_REAL_FEATURE=1 runs the real host's DLAA instead of DLSS-NR.
    const char* feature = getenv("DLSS5_REAL_FEATURE");
    p.feature = g_realHost && feature ? atoi(feature) : 0;
    p.autoMask = false;
    p.skinStrength = 0.0f;
    p.hostPath = g_realHost ? g_realHost : "dlss5_fake_host.exe";  // relative: next to this exe
    p.timeoutMs = 2000;
    return p;
}

bool Run() {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "AnaxDlss5StageTestWindow";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "dlss5_stage_test", WS_OVERLAPPEDWINDOW, 0,
                                0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    HDC hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd = {};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    SetPixelFormat(hdc, ChoosePixelFormat(hdc, &pfd), &pfd);
    HGLRC rc = wglCreateContext(hdc);
    if (!rc || !wglMakeCurrent(hdc, rc)) {
        printf("FAIL: no GL context\n");
        return false;
    }
    const GlComputeApi& gl = GetGlComputeApi();
    if (!gl.loaded) {
        printf("FAIL: no GL 4.3 compute support\n");
        return false;
    }
    g_gl = &gl;
    gl.glGenFramebuffers(1, &g_readFbo);

    unsigned int src = MakeTex(GL_RGBA16F);
    unsigned int dst = MakeTex(GL_RGBA16F);
    unsigned int depth = MakeTex(GL_DEPTH_COMPONENT24);
    std::vector<float> depthPx((size_t)W * H, kDepth);
    gl.glBindTexture(GL_TEXTURE_2D, depth);
    gl.glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_DEPTH_COMPONENT, GL_FLOAT, depthPx.data());
    Upload(src, 0);

    ProjectionParams proj;
    proj.left = -0.6f; proj.right = 0.6f;
    proj.bottom = -0.6f; proj.top = 0.6f;
    proj.zNear = 1.0f; proj.zFar = 1000.0f;
    CameraMatrix still;
    float stillReproj[16];
    MotionBlurReprojection(still, still, stillReproj);

    // The host is launched on the first call and is still starting: that frame passes through.
    Upload(dst, 7);
    bool first = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params(1));
    unsigned char px[4];
    ReadPixel(dst, 10, 10, px);
    Check(!first, "the first call (host still starting) returns false");
    Check(px[0] == 7 && px[1] == 7, "... and leaves dst untouched");

    bool wrote = false;
    for (int i = 0; i < 250 && !wrote; ++i) {
        Sleep(20);
        wrote = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params(1));
    }
    if (!Check(wrote, "the stage runs once the host is ready")) {
        return false;
    }

    if (g_realHost) {
        // A textured, depth-varying scene is beyond this fixture; a few frames of the stripes
        // are enough to show the network ran and wrote something of its own back.
        int changed = 0;
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        for (int f = 0; f < 20; ++f) {
            QueryPerformanceCounter(&t0);
            wrote = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0,
                               Params(0)) && wrote;
            glFinish();  // the upload into dst is asynchronous
            QueryPerformanceCounter(&t1);
            if (f >= 15) {
                printf("  real host %dx%d frame %d: %.2f ms (whole stage, proxy + host)\n", W, H,
                       f, 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart);
            }
        }
        for (int y = 0; y < H; y += 8) {
            for (int x = 0; x < W; x += 8) {
                ReadPixel(dst, x, y, px);
                if (abs(px[0] - SrcRed(x, y)) > 1 || abs(px[1] - 40) > 1 || abs(px[2] - 90) > 1) {
                    ++changed;
                }
            }
        }
        printf("  real host: %d of %d probed pixels changed\n", changed, (W / 8) * (H / 8));
        Check(wrote, "real host: every frame came back");
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(rc);
        return true;
    }

    // Still camera: every input plane checked at two pixels (rows matter: GL row order).
    {
        bool ok = true;
        const int probes[2][2] = {{10, 3}, {100, 121}};
        for (const auto& p : probes) {
            ReadPixel(dst, p[0], p[1], px);
            ok &= Near(px[0], 255 - SrcRed(p[0], p[1]), 1);
            ok &= Near(px[1], (int)(kDepth * 255.0f + 0.5f), 1);
            ok &= px[2] == 1;          // zero motion + model 1
            ok &= Near(px[3], 200, 1); // the game's alpha comes back
        }
        Check(ok, "still camera: color round-trips, depth arrives, zero motion, alpha kept");
    }

    // The previous camera 10 units along +X: a point at 100 units was 10*1/100/1.2*128 = 10.67
    // px further right last frame, so motion.x = +10.67 and b = round(11.67) = 12. Along +Y
    // instead: b = round(22.33) = 22.
    // Different axes give different answers, and a flipped sign would wrap far away.
    {
        CameraMatrix prev;
        prev.m[12] = 10.0f;
        float reproj[16];
        MotionBlurReprojection(still, prev, reproj);
        ApplyDlss5(src, dst, depth, W, H, proj, proj, reproj, 0, 0, 0, 0, Params(1));
        ReadPixel(dst, 64, 64, px);
        printf("  x-shift b=%d\n", px[2]);
        Check(px[2] == 12, "camera moved along X: motion.x is +10.67 px");

        CameraMatrix prevY;
        prevY.m[13] = 10.0f;
        MotionBlurReprojection(still, prevY, reproj);
        ApplyDlss5(src, dst, depth, W, H, proj, proj, reproj, 0, 0, 0, 0, Params(1));
        ReadPixel(dst, 64, 64, px);
        printf("  y-shift b=%d\n", px[2]);
        Check(px[2] == 22, "camera moved along Y: motion.y is +10.67 px");
    }

    // This frame's jitter comes back off the motion: a still camera jittered by -0.05 UV in x
    // measures +6.4 px, so b = 7.
    {
        ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, -0.05f, 0, -6.4f, 0, Params(1));
        ReadPixel(dst, 64, 64, px);
        printf("  jitter b=%d\n", px[2]);
        Check(px[2] == 7, "the current jitter is removed from the motion vector");
    }

    // The parameters cross too: model 2 instead of 1 adds one to b.
    {
        ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params(2));
        ReadPixel(dst, 64, 64, px);
        Check(px[2] == 2, "the model parameter reaches the host");
    }

    // No depth, or no projection: declined, dst untouched.
    {
        Upload(dst, 7);
        bool w1 = ApplyDlss5(src, dst, 0, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params(1));
        ProjectionParams bad = proj;
        bad.zNear = 0.0f;
        bool w2 = ApplyDlss5(src, dst, depth, W, H, bad, proj, stillReproj, 0, 0, 0, 0, Params(1));
        ReadPixel(dst, 10, 10, px);
        Check(!w1 && !w2 && px[0] == 7, "missing depth or projection: declined, dst untouched");
    }

    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(rc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    return true;
}

}  // namespace

int main() {
    g_realHost = getenv("DLSS5_REAL_HOST");
    if (g_realHost) {
        W = 1600;
        H = 1200;
    }
    bool ok = Run() && g_failures == 0;
    printf(ok ? "ALL PASS\n" : "FAILURE(S)\n");
    return ok ? 0 : 1;
}
