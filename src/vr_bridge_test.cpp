// GPU test for vr_bridge.h: what GL draws must be what D3D11 (so SteamVR) reads, for both eyes,
// the right way up - and must stay so after the game destroys its GL context and makes another,
// which is what blanked the headset when OpenVR owned the interop.
#include <windows.h>
#include <GL/gl.h>
#include <cstdio>
#include <cstdlib>

#include "gl_loader.h"
#include "vr_bridge.h"

namespace {

int g_failures = 0;

void Check(bool condition, const char* label, const char* what) {
    printf("%s: %s: %s\n", condition ? "PASS" : "FAIL", label, what);
    if (!condition) ++g_failures;
}

const int kSize = 64;

bool Near(const unsigned char* p, int r, int g, int b) {
    return abs(p[0] - r) < 8 && abs(p[1] - g) < 8 && abs(p[2] - b) < 8;
}

// Left eye: `r,g,b` on top, black below. Right eye: solid blue.
bool DrawEyes(const GlComputeApi& gl, float r, float g, float b) {
    if (!VrBridgeLock()) return false;
    const float black[4] = {0, 0, 0, 1};
    const float top[4] = {r, g, b, 1};
    const float blue[4] = {0, 0, 1, 1};
    gl.glBindFramebuffer(0x8D40, VrBridgeFramebuffer(0));
    gl.glClearBufferfv(0x1800, 0, black);
    // Row 0 is the image's top on the D3D side, hence GL y = 0 for the top half.
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, kSize, kSize / 2);
    gl.glClearBufferfv(0x1800, 0, top);
    glDisable(GL_SCISSOR_TEST);
    gl.glBindFramebuffer(0x8D40, VrBridgeFramebuffer(1));
    gl.glClearBufferfv(0x1800, 0, blue);
    gl.glBindFramebuffer(0x8D40, 0);
    return VrBridgeUnlock();
}

void VerifyEyes(const char* label, int r, int g, int b) {
    unsigned char top[4] = {}, bottom[4] = {}, right[4] = {};
    Check(VrBridgeReadPixel(0, kSize / 2, 4, top) && VrBridgeReadPixel(0, kSize / 2, kSize - 4, bottom) &&
              VrBridgeReadPixel(1, kSize / 2, kSize / 2, right), label, "D3D readback works");
    printf("  %s: left top %d,%d,%d bottom %d,%d,%d | right %d,%d,%d\n", label, top[0], top[1], top[2],
           bottom[0], bottom[1], bottom[2], right[0], right[1], right[2]);
    Check(Near(top, r, g, b), label, "left eye's top half has the drawn color");
    Check(Near(bottom, 0, 0, 0), label, "left eye's bottom half is black (not upside down)");
    Check(Near(right, 0, 0, 255), label, "right eye has its own image");
}

}  // namespace

int main() {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "AnaxVrBridgeTestWindow";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA(wc.lpszClassName, "", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                              wc.hInstance, nullptr);
    HDC hdc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd = {sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                 PFD_TYPE_RGBA, 32};
    SetPixelFormat(hdc, ChoosePixelFormat(hdc, &pfd), &pfd);

    HGLRC first = wglCreateContext(hdc);
    wglMakeCurrent(hdc, first);
    if (wglGetProcAddress("wglDXOpenDeviceNV") == nullptr) {
        printf("SKIP: driver has no WGL_NV_DX_interop2\n");
        return 0;
    }
    {
        const GlComputeApi& gl = GetGlComputeApi();
        Check(VrBridgeEnsure(gl, 0, kSize, kSize), "context 1", "bridge created");
        Check(DrawEyes(gl, 1, 0, 0), "context 1", "drew into both eyes");
        VerifyEyes("context 1", 255, 0, 0);
        while (gl.glGetError() != 0) {}
    }

    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(first);
    HGLRC second = wglCreateContext(hdc);
    wglMakeCurrent(hdc, second);
    {
        const GlComputeApi& gl = GetGlComputeApi();
        // The failure being guarded against, shown rather than assumed: the old objects, used
        // from the new context, do not deliver the new image.
        bool drew = DrawEyes(gl, 0, 1, 0);
        unsigned char stale[4] = {};
        VrBridgeReadPixel(0, kSize / 2, 4, stale);
        printf("  stale bridge: draw %s, D3D sees %d,%d,%d, GL error 0x%x\n", drew ? "claimed OK" : "failed",
               stale[0], stale[1], stale[2], gl.glGetError());
        Check(!Near(stale, 0, 255, 0), "stale bridge", "does not deliver the new image");
        while (gl.glGetError() != 0) {}

        Check(VrBridgeEnsure(gl, 0, kSize, kSize), "context 2", "bridge rebuilt");
        Check(DrawEyes(gl, 0, 1, 0), "context 2", "drew into both eyes");
        VerifyEyes("context 2", 0, 255, 0);
        Check(gl.glGetError() == 0, "context 2", "no GL error");
    }
    printf(g_failures == 0 ? "ALL PASS\n" : "%d FAILURES\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
