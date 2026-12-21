// The dlss5 stage's ZERO-COPY path end to end: this 32-bit GL process against the real x64
// dlss5_host.exe (host/, built with its own preset) run with --fake-network. No NGX - the host's
// "evaluate" is a fixed, checkable operation on the shared images (see GpuFrame in
// host/dlss5_host.cpp):
//   - output = the color image moved 2 rows DOWN the screen (top-down row r = input row r - 2),
//   - probe  = what it read from the shared depth and motion images at top-down pixel (1, 2).
// So a frame that comes back proves the images were imported on both sides and the semaphores
// paired up, the row shift's direction proves both flips (pack and unpack) are right, and the
// probe proves depth and motion arrive top-down with motion's y pointing down.
//
// Exit 77 (ctest SKIP) when the host has not been built: it needs the DLSS SDKs, which the
// 32-bit build does not.

#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "dlss5.h"
#include "gl_loader.h"
#include "modelview_capture.h"
#include "motion_blur.h"

#ifndef DLSS5_HOST_EXE
#define DLSS5_HOST_EXE "dlss5_host.exe"
#endif

namespace {

const unsigned int GL_TEXTURE_2D         = 0x0DE1;
const unsigned int GL_RGBA16F            = 0x881A;
const unsigned int GL_RGBA               = 0x1908;
const unsigned int GL_UNSIGNED_BYTE      = 0x1401;
const unsigned int GL_DEPTH_COMPONENT    = 0x1902;
const unsigned int GL_DEPTH_COMPONENT32F = 0x8CAC;
const unsigned int GL_FLOAT              = 0x1406;
const unsigned int GL_TEXTURE_MIN_FILTER = 0x2801;
const unsigned int GL_TEXTURE_MAG_FILTER = 0x2800;
const unsigned int GL_NEAREST            = 0x2600;
const unsigned int GL_FRAMEBUFFER        = 0x8D40;
const unsigned int GL_COLOR_ATTACHMENT0  = 0x8CE0;

const int W = 128, H = 128;
const float kDepth = 0.990991f;  // ~100 world units with near 1 / far 1000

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

// Green carries the GL row, so where a row ends up is readable straight off a pixel.
unsigned char SrcRed(int x, int y) { return (unsigned char)((x * 3 + y * 5) & 0xFF); }

void UploadColor(unsigned int tex, unsigned char fill, unsigned char blue = 90) {
    std::vector<unsigned char> px((size_t)W * H * 4);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            unsigned char* p = px.data() + ((size_t)y * W + x) * 4;
            p[0] = fill ? fill : SrcRed(x, y);
            p[1] = fill ? fill : (unsigned char)y;
            p[2] = fill ? fill : blue;
            p[3] = fill ? fill : 200;
        }
    }
    g_gl->glBindTexture(GL_TEXTURE_2D, tex);
    g_gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
}

// Depth per GL row: 0.5 + row/1000, so the probe's value names the row it was read from.
float RowDepth(int glRow) { return 0.5f + glRow * 0.001f; }

void UploadDepth(unsigned int tex, bool perRow) {
    std::vector<float> px((size_t)W * H);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            px[(size_t)y * W + x] = perRow ? RowDepth(y) : kDepth;
        }
    }
    g_gl->glBindTexture(GL_TEXTURE_2D, tex);
    g_gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_DEPTH_COMPONENT, GL_FLOAT, px.data());
}

// model 98 / 99 are the fake network's knobs: slow GPU / no evaluate (host/dlss5_host.cpp).
Dlss5Params Params(int model = 0) {
    Dlss5Params p;
    p.intensity = 1.0f;
    p.toneStrength = 0.5f;
    p.structureStrength = 0.5f;
    p.model = model;
    p.autoMask = false;
    p.skinStrength = 0.0f;
    p.hostPath = DLSS5_HOST_EXE;
    p.timeoutMs = 2000;
    p.hostArgs = "--fake-network";
    return p;
}

int Run() {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "AnaxDlss5ZeroCopyTestWindow";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "dlss5_zero_copy_test", WS_OVERLAPPEDWINDOW,
                                0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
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
        return 1;
    }
    const GlComputeApi& gl = GetGlComputeApi();
    if (!gl.loaded) {
        printf("FAIL: no GL 4.3 compute support\n");
        return 1;
    }
    g_gl = &gl;
    gl.glGenFramebuffers(1, &g_readFbo);

    unsigned int src = MakeTex(GL_RGBA16F);
    unsigned int dst = MakeTex(GL_RGBA16F);
    unsigned int depth = MakeTex(GL_DEPTH_COMPONENT32F);
    UploadColor(src, 0);
    UploadDepth(depth, true);

    ProjectionParams proj;
    proj.left = -0.6f; proj.right = 0.6f;
    proj.bottom = -0.6f; proj.top = 0.6f;
    proj.zNear = 1.0f; proj.zFar = 1000.0f;
    CameraMatrix still;
    float stillReproj[16];
    MotionBlurReprojection(still, still, stillReproj);

    // Launch, Ready, setup, import: several frames pass through before the first one lands.
    UploadColor(dst, 7);
    bool wrote = false;
    int framesUntilFirst = 0;
    for (int i = 0; i < 300 && !wrote; ++i, ++framesUntilFirst) {
        wrote = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params());
        if (!wrote) Sleep(20);
    }
    if (!Check(wrote, "a frame comes back from the host")) {
        return 1;
    }
    printf("  first frame after %d calls\n", framesUntilFirst);
    Check(LastDlss5Path() == Dlss5Path::ZeroCopy, "... through the zero-copy path, not the CPU");

    // Output row r (top-down) = input row r - 2: in GL rows, dst row Y = src row Y + 2.
    {
        bool ok = true;
        const int probes[3][2] = {{10, 3}, {64, 64}, {100, 120}};
        unsigned char px[4];
        for (const auto& p : probes) {
            ReadPixel(dst, p[0], p[1], px);
            printf("  dst(%d,%d) = %d %d %d %d\n", p[0], p[1], px[0], px[1], px[2], px[3]);
            ok &= px[1] == p[1] + 2;
            ok &= abs(px[0] - SrcRed(p[0], p[1] + 2)) <= 1;
            ok &= px[2] == 90;
            ok &= px[3] == 200;
        }
        Check(ok, "the network's output lands right side up (dst row Y = src row Y+2), alpha kept");
    }

    // Top-down pixel (1, 2) is GL row H-3.
    float probe[4];
    Dlss5HostProbe(probe);
    printf("  probe: depth %.5f (want %.5f), motion %.3f %.3f\n", probe[0], RowDepth(H - 3),
           probe[1], probe[2]);
    Check(fabsf(probe[0] - RowDepth(H - 3)) < 1e-4f, "depth arrives top-down");
    Check(fabsf(probe[1]) < 0.01f && fabsf(probe[2]) < 0.01f, "still camera: zero motion");
    Check(probe[3] == 0.0f, "a dlss5 frame asks the host for DLSS-NR");

    // The dlaa stage's frames ask for the DLAA feature, through the same shared set.
    {
        Dlss5Params dlaa = Params();
        dlaa.feature = 1;
        bool ok = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, dlaa);
        Dlss5HostProbe(probe);
        Check(ok && probe[3] == 1.0f, "a dlaa frame asks the host for DLAA");
        ok = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params());
        Dlss5HostProbe(probe);
        Check(ok && probe[3] == 0.0f, "and the next dlss5 frame for DLSS-NR again");
    }

    // Previous camera 10 units along +X and +Y at ~100 units: GL motion (+10.67, +10.67) px; the
    // network's frame is y-down, so it must read (+10.67, -10.67).
    {
        UploadDepth(depth, false);
        CameraMatrix prev;
        prev.m[12] = 10.0f;
        prev.m[13] = 10.0f;
        float reproj[16];
        MotionBlurReprojection(still, prev, reproj);
        bool ok = ApplyDlss5(src, dst, depth, W, H, proj, proj, reproj, 0, 0, 0, 0, Params());
        Dlss5HostProbe(probe);
        printf("  moved camera: motion %.3f %.3f (want +10.667 -10.667)\n", probe[1], probe[2]);
        Check(ok && fabsf(probe[1] - 10.667f) < 0.05f && fabsf(probe[2] + 10.667f) < 0.05f,
              "motion arrives in pixels with y pointing down the screen");
    }

    // A slow GPU: the host answers as soon as it has SUBMITTED, and the work then sits for 50 ms
    // behind a host-set event. The call must come back well before that (nothing on the CPU
    // waits for the GPU), and what GL reads afterwards must still be THIS frame's output - which
    // only holds if GL waited `done` on the GPU. A new blue marks this frame's input.
    {
        UploadDepth(depth, false);
        UploadColor(src, 0, 150);
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        bool ok = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params(98));
        QueryPerformanceCounter(&t1);
        double callMs = 1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart;
        unsigned char px[4];
        ReadPixel(dst, 64, 64, px);
        printf("  slow GPU: call %.2f ms, then dst blue %d (want 150)\n", callMs, px[2]);
        Check(ok && callMs < 40.0, "slow GPU: the call returns without waiting for the GPU");
        Check(px[2] == 150, "slow GPU: GL waits for the network's output on the GPU");
        UploadColor(src, 0);
    }

    // No evaluate (the host's answer: `done` signalled, output untouched): passed through, dst
    // left alone - and the next normal frame still comes back, so the semaphores stayed paired.
    {
        UploadColor(dst, 7);
        bool skipped = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0,
                                  Params(99));
        unsigned char px[4];
        ReadPixel(dst, 64, 64, px);
        Check(!skipped && px[0] == 7 && px[2] == 7, "no evaluate: frame passed through, dst untouched");
        bool next = ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0, Params());
        Check(next, "... and the next frame comes back");
    }

    // Steady state: many frames in a row, each one back (the semaphores keep pairing up).
    {
        int back = 0;
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        for (int f = 0; f < 60; ++f) {
            back += ApplyDlss5(src, dst, depth, W, H, proj, proj, stillReproj, 0, 0, 0, 0,
                               Params()) ? 1 : 0;
        }
        QueryPerformanceCounter(&t1);
        printf("  60 frames: %d back, %.2f ms each\n", back,
               1000.0 * (t1.QuadPart - t0.QuadPart) / freq.QuadPart / 60.0);
        Check(back == 60, "60 frames in a row all come back");
    }

    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(rc);
    ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    return 0;
}

}  // namespace

int main() {
    if (GetFileAttributesA(DLSS5_HOST_EXE) == INVALID_FILE_ATTRIBUTES) {
        printf("SKIP: %s not built (build host/ with its x64-host preset)\n", DLSS5_HOST_EXE);
        return 77;
    }
    int rc = Run();
    bool ok = rc == 0 && g_failures == 0;
    printf(ok ? "ALL PASS\n" : "FAILURE(S)\n");
    return ok ? 0 : 1;
}
