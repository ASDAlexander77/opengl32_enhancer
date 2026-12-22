// See vr_mode.h.
#include <windows.h>
#include <cmath>
#include <cstdio>
#include <cstdint>

#include "openvr.h"

#include "config.h"
#include "gl_loader.h"
#include "modelview_capture.h"
#include "projection_capture.h"
#include "vr_bridge.h"
#include "vr_mode.h"
#include "vr_screen.h"

namespace {

constexpr unsigned int kGlTexture2D = 0x0DE1;
constexpr unsigned int kGlReadFramebuffer = 0x8CA8;
constexpr unsigned int kGlDrawFramebuffer = 0x8CA9;
constexpr unsigned int kGlReadFramebufferBinding = 0x8CAA;
constexpr unsigned int kGlDrawFramebufferBinding = 0x8CA6;
constexpr unsigned int kGlReadBufferQuery = 0x0C02;
constexpr unsigned int kGlTextureBinding2D = 0x8069;
constexpr unsigned int kGlBack = 0x0405;
constexpr unsigned int kGlColor = 0x1800;
constexpr unsigned int kGlColorBufferBit = 0x4000;
constexpr unsigned int kGlLinear = 0x2601;
constexpr unsigned int kGlScissorTest = 0x0C11;

enum class State { Off, Running, Failed };

State g_state = State::Off;
vr::IVRSystem* g_system = nullptr;

uint64_t g_adapterLuid = 0;  // the GPU SteamVR renders on
// Size of both bridge textures: per eye when the picture follows the head, or the screen's.
uint32_t g_texWidth = 0;
uint32_t g_texHeight = 0;

// The room-fixed screen: a SteamVR overlay, which the compositor redraws at the headset's own
// rate, so it stays put when the head moves however slowly the game runs. Invalid when the
// picture is attached to the head instead (vrHeadLook=1, or the overlay could not be created).
vr::VROverlayHandle_t g_overlay = vr::k_ulOverlayHandleInvalid;
constexpr uint32_t kScreenTexWidth = 2560;
constexpr uint32_t kScreenTexHeight = 1440;
constexpr float kScreenDistance = 2.5f;  // metres
constexpr float kScreenWidth = 3.2f;     // metres at vrZoom=1: about 65 degrees wide

bool g_screenPlaced = false;
bool g_worn = false;
bool g_recenterHeld = false;
float g_recenterIn = -1.0f;  // seconds until a pending recentre; negative = none

// Per-eye tangent extents from GetProjectionRaw, converted to "up is positive":
// left < 0 < right, down < 0 < up.
struct EyeTangents { float left, right, down, up; };
EyeTangents g_eyeTan[2] = {};

// Head tracking.
bool g_haveLastHead = false;
float g_lastYaw = 0.0f;
float g_lastPitch = 0.0f;
float g_carryX = 0.0f;  // sub-count remainders, so slow head motion is not lost to rounding
float g_carryY = 0.0f;
LARGE_INTEGER g_lastTick = {};

// Controller edge state: one bit per mapped input.
uint32_t g_heldMask = 0;

uint32_t g_frames = 0;

// Diagnostics, logged about once a second so a single run answers "does head look reach the
// game, and at what ratio": head rotation vs. counts injected vs. how far the game's camera
// actually turned.
struct Diag {
    float headYaw = 0.0f, headPitch = 0.0f;   // accumulated head deltas, degrees
    long countsX = 0, countsY = 0;            // accumulated injected counts
    float camYaw = 0.0f, camPitch = 0.0f;     // accumulated game camera deltas, degrees
    bool haveCam = false;
    float lastCamYaw = 0.0f, lastCamPitch = 0.0f;
    LARGE_INTEGER since = {};
};
Diag g_diag;

void CameraAngles(float& yaw, float& pitch, bool& ok) {
    CameraMatrix cam;
    ok = GetCapturedCamera(cam);
    if (!ok) {
        return;
    }
    CameraPose pose;
    DecomposeCamera(cam, pose);
    const float* f = pose.forward;
    // Quake world space: Z is up. Yaw measured so that turning right is positive.
    yaw = -atan2f(f[1], f[0]) * 57.2958f;
    pitch = atan2f(f[2], sqrtf(f[0] * f[0] + f[1] * f[1])) * 57.2958f;
}

void TrackDiagnostics() {
    float yaw, pitch;
    bool ok;
    CameraAngles(yaw, pitch, ok);
    if (ok) {
        if (g_diag.haveCam) {
            float d = yaw - g_diag.lastCamYaw;
            if (d > 180.0f) d -= 360.0f;
            if (d < -180.0f) d += 360.0f;
            g_diag.camYaw += d;
            g_diag.camPitch += pitch - g_diag.lastCamPitch;
        }
        g_diag.lastCamYaw = yaw;
        g_diag.lastCamPitch = pitch;
        g_diag.haveCam = true;
    }
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    if (g_diag.since.QuadPart == 0) {
        g_diag.since = now;
        return;
    }
    if ((now.QuadPart - g_diag.since.QuadPart) < freq.QuadPart) {
        return;
    }
    float measured = (g_diag.countsX != 0) ? g_diag.camYaw / (float)g_diag.countsX : 0.0f;
    printf("[opengl32_enh_cpp] vr: 1s head yaw %+.1f pitch %+.1f | sent x %+ld y %+ld | "
           "game cam yaw %+.1f pitch %+.1f%s | measured deg/count x %.4f (config %.4f)\n",
           g_diag.headYaw, g_diag.headPitch, g_diag.countsX, g_diag.countsY,
           g_diag.camYaw, g_diag.camPitch, ok ? "" : " (no 3D camera)", measured,
           GetAnaxConfig().vrDegreesPerCount);
    Diag fresh;
    fresh.haveCam = g_diag.haveCam;
    fresh.lastCamYaw = g_diag.lastCamYaw;
    fresh.lastCamPitch = g_diag.lastCamPitch;
    fresh.since = now;
    g_diag = fresh;
}

void CreateScreen() {
    vr::IVROverlay* overlay = vr::VROverlay();
    vr::VROverlayHandle_t handle = vr::k_ulOverlayHandleInvalid;
    vr::EVROverlayError err = vr::VROverlayError_RequestFailed;
    if (overlay != nullptr) {
        err = overlay->CreateOverlay("opengl32_enhancer.screen", "Game screen", &handle);
    }
    if (err != vr::VROverlayError_None) {
        printf("[opengl32_enh_cpp] vr: could not create the screen overlay (error %d), "
               "attaching the picture to the head\n", (int)err);
        return;
    }
    // The game's back buffer alpha is meaningless and often zero.
    overlay->SetOverlayFlag(handle, vr::VROverlayFlags_IgnoreTextureAlpha, true);
    overlay->SetOverlayWidthInMeters(handle, kScreenWidth * GetAnaxConfig().vrZoom);
    g_overlay = handle;
    g_texWidth = kScreenTexWidth;
    g_texHeight = kScreenTexHeight;
}

// Puts the screen in front of the head when the headset is put on and when asked to.
void UpdateScreen(const vr::TrackedDevicePose_t& hmd, float dt) {
    vr::VRControllerState_t state = {};
    bool worn = g_system->GetControllerState(vr::k_unTrackedDeviceIndex_Hmd, &state, sizeof(state)) &&
                (state.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_ProximitySensor)) != 0;
    if (worn && !g_worn) {
        g_recenterIn = 1.0f;  // give the wearer a moment to settle
    }
    g_worn = worn;
    bool due = false;
    if (g_recenterIn >= 0.0f) {
        g_recenterIn -= dt;
        due = g_recenterIn < 0.0f;
    }
    if (!hmd.bPoseIsValid) {
        if (due) {
            g_recenterIn = 0.0f;  // retry once tracking is back
        }
        return;
    }
    if (g_screenPlaced && !due) {
        return;
    }
    vr::HmdMatrix34_t screen;
    VrScreenTransform(hmd.mDeviceToAbsoluteTracking.m, kScreenDistance, screen.m);
    vr::EVROverlayError err = vr::VROverlay()->SetOverlayTransformAbsolute(
        g_overlay, vr::VRCompositor()->GetTrackingSpace(), &screen);
    printf("[opengl32_enh_cpp] vr: screen placed at %.2f %.2f %.2f (error %d)\n",
           screen.m[0][3], screen.m[1][3], screen.m[2][3], (int)err);
    g_screenPlaced = true;
}

bool InitVr() {
    // Probe before the first delay-loaded call: a missing DLL would otherwise raise a structured
    // exception from inside the game's SwapBuffers.
    if (LoadLibraryA("openvr_api.dll") == nullptr) {
        printf("[opengl32_enh_cpp] vr: openvr_api.dll not found next to the game (error %lu), VR off\n",
               GetLastError());
        return false;
    }
    if (!vr::VR_IsRuntimeInstalled()) {
        printf("[opengl32_enh_cpp] vr: SteamVR runtime is not installed, VR off\n");
        return false;
    }
    vr::EVRInitError err = vr::VRInitError_None;
    g_system = vr::VR_Init(&err, vr::VRApplication_Scene);
    if (err != vr::VRInitError_None || g_system == nullptr) {
        printf("[opengl32_enh_cpp] vr: VR_Init failed: %s, VR off\n",
               vr::VR_GetVRInitErrorAsEnglishDescription(err));
        g_system = nullptr;
        return false;
    }
    if (vr::VRCompositor() == nullptr) {
        printf("[opengl32_enh_cpp] vr: no compositor, VR off\n");
        vr::VR_Shutdown();
        g_system = nullptr;
        return false;
    }
    g_system->GetRecommendedRenderTargetSize(&g_texWidth, &g_texHeight);
    for (int eye = 0; eye < 2; ++eye) {
        float l, r, t, b;
        g_system->GetProjectionRaw((vr::EVREye)eye, &l, &r, &t, &b);
        // OpenVR's raw top is negative for "up" and bottom positive for "down".
        g_eyeTan[eye] = {l, r, -b, -t};
        printf("[opengl32_enh_cpp] vr: eye %d tangents L%.3f R%.3f D%.3f U%.3f (%.0fx%.0f deg)\n",
               eye, l, r, -b, -t,
               (atanf(r) - atanf(l)) * 57.2958f, (atanf(-t) - atanf(-b)) * 57.2958f);
    }
    printf("[opengl32_enh_cpp] vr: SteamVR up, eye target %ux%u\n", g_texWidth, g_texHeight);
    if (!GetAnaxConfig().vrHeadLook) {
        CreateScreen();
    }
    g_system->GetOutputDevice(&g_adapterLuid, vr::TextureType_DirectX);
    // Prime the compositor: Submit before the first WaitGetPoses is an error.
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    vr::VRCompositor()->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
    QueryPerformanceCounter(&g_lastTick);
    return true;
}

// The game's frustum as tangents. Falls back to a 90 degree horizontal FOV at the window's
// aspect when no 3D pass has been seen (menus, loading screens).
void GameTangents(int winW, int winH, EyeTangents& out) {
    ProjectionParams p;
    if (GetCapturedProjection(p) && p.zNear > 0.0f) {
        out = {p.left / p.zNear, p.right / p.zNear, p.bottom / p.zNear, p.top / p.zNear};
        return;
    }
    float aspect = winH > 0 ? (float)winW / (float)winH : 4.0f / 3.0f;
    out = {-1.0f, 1.0f, -1.0f / aspect, 1.0f / aspect};
}

// Copies the back buffer into both eye textures and submits them (see vr_bridge.h).
void SubmitEyes(const GlComputeApi& gl, void* hdc) {
    HWND hwnd = WindowFromDC((HDC)hdc);
    RECT rc = {};
    if (hwnd == nullptr || !GetClientRect(hwnd, &rc)) {
        return;
    }
    int winW = rc.right - rc.left;
    int winH = rc.bottom - rc.top;
    if (winW <= 0 || winH <= 0) {
        return;
    }

    int prevRead = 0, prevDraw = 0, prevReadBuf = 0, prevTex = 0;
    gl.glGetIntegerv(kGlReadFramebufferBinding, &prevRead);
    gl.glGetIntegerv(kGlDrawFramebufferBinding, &prevDraw);
    gl.glGetIntegerv(kGlReadBufferQuery, &prevReadBuf);
    gl.glGetIntegerv(kGlTextureBinding2D, &prevTex);
    bool scissor = gl.glIsEnabled(kGlScissorTest) != 0;

    bool ready = VrBridgeEnsure(gl, g_adapterLuid, (int)g_texWidth, (int)g_texHeight) && VrBridgeLock();
    if (!ready) {
        gl.glBindFramebuffer(kGlReadFramebuffer, (unsigned int)prevRead);
        gl.glBindFramebuffer(kGlDrawFramebuffer, (unsigned int)prevDraw);
        gl.glBindTexture(kGlTexture2D, (unsigned int)prevTex);
        return;
    }
    if (scissor) {
        gl.glDisable(kGlScissorTest);
    }

    // Once a second, check the whole path down to the pixels: a frame SteamVR accepts can still
    // be blank.
    static ULONGLONG lastCheck = 0;
    ULONGLONG tick = GetTickCount64();
    bool check = tick - lastCheck >= 1000;
    if (check) {
        lastCheck = tick;
        for (int i = 0; i < 16 && gl.glGetError() != 0; ++i) {
        }
    }

    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    if (g_overlay != vr::k_ulOverlayHandleInvalid) {
        // Texture 0 is the screen, stretched to fill it (SetOverlayTexelAspect undoes that);
        // texture 1 is the empty black room behind it, for both eyes.
        gl.glBindFramebuffer(kGlDrawFramebuffer, VrBridgeFramebuffer(1));
        gl.glClearBufferfv(kGlColor, 0, black);
        gl.glBindFramebuffer(kGlDrawFramebuffer, VrBridgeFramebuffer(0));
        gl.glBindFramebuffer(kGlReadFramebuffer, 0);
        gl.glReadBuffer(kGlBack);
        // Upside down on purpose: row 0 of a D3D texture is the top.
        gl.glBlitFramebuffer(0, 0, winW, winH, 0, (int)g_texHeight, (int)g_texWidth, 0,
                             kGlColorBufferBit, kGlLinear);
    } else {
        const AnaxConfig& config = GetAnaxConfig();
        EyeTangents game;
        GameTangents(winW, winH, game);
        float zoom = config.vrZoom;

        for (int eye = 0; eye < 2; ++eye) {
            const EyeTangents& e = g_eyeTan[eye];
            auto px = [&](float t) { return (t - e.left) / (e.right - e.left) * (float)g_texWidth; };
            auto py = [&](float t) { return (t - e.down) / (e.up - e.down) * (float)g_texHeight; };

            gl.glBindFramebuffer(kGlDrawFramebuffer, VrBridgeFramebuffer(eye));
            gl.glClearBufferfv(kGlColor, 0, black);

            gl.glBindFramebuffer(kGlReadFramebuffer, 0);
            gl.glReadBuffer(kGlBack);
            // Out-of-range destination coordinates are fine: the blit clips and rescales the source
            // to match, which is exactly "the game is wider than the lens".
            // Upside down on purpose: row 0 of a D3D texture is the top.
            int h = (int)g_texHeight;
            gl.glBlitFramebuffer(0, 0, winW, winH,
                                 (int)lroundf(px(game.left * zoom)), h - (int)lroundf(py(game.down * zoom)),
                                 (int)lroundf(px(game.right * zoom)), h - (int)lroundf(py(game.up * zoom)),
                                 kGlColorBufferBit, kGlLinear);
        }
    }
    unsigned int glError = check ? gl.glGetError() : 0;
    bool unlocked = VrBridgeUnlock();

    vr::EVRCompositorError err[2] = {};
    vr::EVROverlayError overlayErr = vr::VROverlayError_None;
    bool fixed = g_overlay != vr::k_ulOverlayHandleInvalid;
    if (unlocked && fixed) {
        vr::Texture_t tex = {VrBridgeTexture(0), vr::TextureType_DirectX, vr::ColorSpace_Gamma};
        overlayErr = vr::VROverlay()->SetOverlayTexture(g_overlay, &tex);
        vr::VROverlay()->SetOverlayTexelAspect(
            g_overlay, ((float)winW / (float)winH) / ((float)g_texWidth / (float)g_texHeight));
        // Not before it has a place: it would flash up at the room's origin.
        if (g_screenPlaced && !vr::VROverlay()->IsOverlayVisible(g_overlay)) {
            vr::VROverlay()->ShowOverlay(g_overlay);
        }
    }
    for (int eye = 0; unlocked && eye < 2; ++eye) {
        vr::Texture_t tex = {VrBridgeTexture(fixed ? 1 : eye), vr::TextureType_DirectX, vr::ColorSpace_Gamma};
        err[eye] = vr::VRCompositor()->Submit((vr::EVREye)eye, &tex);
    }
    if (check) {
        // The brightest of a few samples: a single one can land on a legitimately dark spot.
        int brightest = 0;
        for (int i = 1; i <= 3; ++i) {
            unsigned char c[4] = {};
            VrBridgeReadPixel(0, (int)g_texWidth * i / 4, (int)g_texHeight / 2, c);
            for (int k = 0; k < 3; ++k) {
                if (c[k] > brightest) brightest = c[k];
            }
        }
        printf("[opengl32_enh_cpp] vr: image brightness %d/255 | unlock %s | submit L%d R%d screen %d | GL 0x%x | "
               "SteamVR showing us: %s (focus pid %u, ours %lu)\n",
               brightest, unlocked ? "ok" : "FAILED", (int)err[0], (int)err[1], (int)overlayErr, glError,
               vr::VRCompositor()->CanRenderScene() ? "yes" : "NO",
               vr::VRCompositor()->GetCurrentSceneFocusProcess(), GetCurrentProcessId());
    }

    if (scissor) {
        gl.glEnable(kGlScissorTest);
    }
    gl.glBindFramebuffer(kGlReadFramebuffer, (unsigned int)prevRead);
    gl.glBindFramebuffer(kGlDrawFramebuffer, (unsigned int)prevDraw);
    gl.glReadBuffer((unsigned int)prevReadBuf);
    gl.glBindTexture(kGlTexture2D, (unsigned int)prevTex);
}

void SendKey(WORD vk, bool down) {
    INPUT in = {};
    in.type = INPUT_KEYBOARD;
    // Quake II-family engines map keys from the scan code in WM_KEYDOWN's lParam, so send the
    // scan code, not just the virtual key.
    in.ki.wScan = (WORD)MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof(in));
}

void SendMouseButton(bool right, bool down) {
    INPUT in = {};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = right ? (down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP)
                          : (down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP);
    SendInput(1, &in, sizeof(in));
}

void MoveMouse(int dx, int dy, int method) {
    if (dx == 0 && dy == 0) {
        return;
    }
    if (method == 1) {
        INPUT in = {};
        in.type = INPUT_MOUSE;
        in.mi.dx = dx;
        in.mi.dy = dy;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &in, sizeof(in));
    } else {
        POINT p;
        if (GetCursorPos(&p)) {
            SetCursorPos(p.x + dx, p.y + dy);
        }
    }
}

// One mapped input: a key or mouse button driven by a held/released predicate.
struct Binding {
    uint32_t bit;
    WORD vk;      // 0 = mouse button
    bool rightMouse;
};

void ApplyBinding(const Binding& b, bool pressed) {
    bool held = (g_heldMask & b.bit) != 0;
    if (pressed == held) {
        return;
    }
    if (b.vk != 0) {
        SendKey(b.vk, pressed);
    } else {
        SendMouseButton(b.rightMouse, pressed);
    }
    g_heldMask = pressed ? (g_heldMask | b.bit) : (g_heldMask & ~b.bit);
}

// Stick hysteresis: press past 0.5, release under 0.3.
bool StickDir(float v, uint32_t bit, bool positive) {
    bool held = (g_heldMask & bit) != 0;
    float s = positive ? v : -v;
    return held ? s > 0.3f : s > 0.5f;
}

// turnDegrees: + = right. lookDegrees: + = up.
void PollControllers(float dt, float& turnDegrees, float& lookDegrees) {
    vr::VRControllerState_t left = {}, right = {};
    bool haveLeft = false, haveRight = false;
    vr::TrackedDeviceIndex_t li = g_system->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand);
    vr::TrackedDeviceIndex_t ri = g_system->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand);
    if (li != vr::k_unTrackedDeviceIndexInvalid) {
        haveLeft = g_system->GetControllerState(li, &left, sizeof(left));
    }
    if (ri != vr::k_unTrackedDeviceIndexInvalid) {
        haveRight = g_system->GetControllerState(ri, &right, sizeof(right));
    }

    auto btn = [](const vr::VRControllerState_t& s, vr::EVRButtonId id) {
        return (s.ulButtonPressed & vr::ButtonMaskFromId(id)) != 0;
    };

    float lx = haveLeft ? left.rAxis[0].x : 0.0f;
    float ly = haveLeft ? left.rAxis[0].y : 0.0f;
    float ltrig = haveLeft ? left.rAxis[1].x : 0.0f;
    float rtrig = haveRight ? right.rAxis[1].x : 0.0f;
    float rx = haveRight ? right.rAxis[0].x : 0.0f;
    float ry = haveRight ? right.rAxis[0].y : 0.0f;

    static const Binding kForward = {1u << 0, 'W', false};
    static const Binding kBack = {1u << 1, 'S', false};
    static const Binding kLeft = {1u << 2, 'A', false};
    static const Binding kRight = {1u << 3, 'D', false};
    static const Binding kLeftClick = {1u << 4, 0, false};
    static const Binding kRightClick = {1u << 5, 0, true};
    static const Binding kA = {1u << 6, VK_SPACE, false};
    static const Binding kB = {1u << 7, VK_ESCAPE, false};
    static const Binding kX = {1u << 8, VK_RETURN, false};
    static const Binding kY = {1u << 9, VK_TAB, false};
    static const Binding kLTrig = {1u << 10, 'E', false};
    static const Binding kLGrip = {1u << 11, VK_SHIFT, false};

    // Right stick click: bring the screen back in front.
    bool recenter = haveRight && btn(right, vr::k_EButton_SteamVR_Touchpad);
    if (recenter && !g_recenterHeld) {
        g_recenterIn = 0.0f;
    }
    g_recenterHeld = recenter;

    ApplyBinding(kForward, StickDir(ly, kForward.bit, true));
    ApplyBinding(kBack, StickDir(ly, kBack.bit, false));
    ApplyBinding(kLeft, StickDir(lx, kLeft.bit, false));
    ApplyBinding(kRight, StickDir(lx, kRight.bit, true));
    ApplyBinding(kLeftClick, rtrig > 0.6f || (haveRight && btn(right, vr::k_EButton_SteamVR_Trigger)));
    ApplyBinding(kRightClick, haveRight && btn(right, vr::k_EButton_Grip));
    ApplyBinding(kA, haveRight && btn(right, vr::k_EButton_A));
    ApplyBinding(kB, haveRight && btn(right, vr::k_EButton_ApplicationMenu));
    ApplyBinding(kX, haveLeft && btn(left, vr::k_EButton_A));
    ApplyBinding(kY, haveLeft && btn(left, vr::k_EButton_ApplicationMenu));
    ApplyBinding(kLTrig, ltrig > 0.6f || (haveLeft && btn(left, vr::k_EButton_SteamVR_Trigger)));
    ApplyBinding(kLGrip, haveLeft && btn(left, vr::k_EButton_Grip));

    // Smooth, with a dead zone scaled so its edge is zero speed.
    auto rate = [dt](float v) {
        const float dead = 0.2f;
        float s = (fabsf(v) - dead) / (1.0f - dead);
        return s > 0.0f ? copysignf(s, v) * GetAnaxConfig().vrTurnSpeed * dt : 0.0f;
    };
    turnDegrees = rate(rx);
    lookDegrees = rate(ry);
}

void ReleaseAll() {
    // Never leave a key stuck down if VR stops mid-press.
    if (g_heldMask == 0) {
        return;
    }
    static const WORD kKeys[] = {'W', 'S', 'A', 'D', 0, 0, VK_SPACE, VK_ESCAPE, VK_RETURN, VK_TAB, 'E', VK_SHIFT};
    for (int i = 0; i < 12; ++i) {
        if (g_heldMask & (1u << i)) {
            if (kKeys[i] != 0) {
                SendKey(kKeys[i], false);
            } else {
                SendMouseButton(i == 5, false);
            }
        }
    }
    g_heldMask = 0;
}

// Head rotation since the last call, degrees: + = turned right / looking up. Zero when tracking
// was lost, so regaining it does not snap the view.
void HeadDelta(const vr::TrackedDevicePose_t& hmd, float& dYaw, float& dPitch) {
    dYaw = dPitch = 0.0f;
    if (!hmd.bPoseIsValid) {
        g_haveLastHead = false;
        return;
    }
    const vr::HmdMatrix34_t& m = hmd.mDeviceToAbsoluteTracking;
    // The headset looks down its -Z axis.
    float fx = -m.m[0][2], fy = -m.m[1][2], fz = -m.m[2][2];
    float yaw = atan2f(fx, -fz) * 57.2958f;
    float pitch = atan2f(fy, sqrtf(fx * fx + fz * fz)) * 57.2958f;
    if (g_haveLastHead) {
        dYaw = yaw - g_lastYaw;
        if (dYaw > 180.0f) dYaw -= 360.0f;
        if (dYaw < -180.0f) dYaw += 360.0f;
        dPitch = pitch - g_lastPitch;
    }
    g_lastYaw = yaw;
    g_lastPitch = pitch;
    g_haveLastHead = true;
}

// Waits for the compositor's pacing, then turns this frame's head rotation and controller
// state into input for the game's next frame.
void UpdatePosesAndInput(void* hdc) {
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
    vr::VRCompositor()->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);

    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    float dt = (float)(now.QuadPart - g_lastTick.QuadPart) / (float)freq.QuadPart;
    g_lastTick = now;
    if (dt > 0.1f) {
        dt = 0.1f;  // a hitch (loading) must not turn into a huge spin
    }

    if (g_overlay != vr::k_ulOverlayHandleInvalid) {
        UpdateScreen(poses[vr::k_unTrackedDeviceIndex_Hmd], dt);
    }

    // Input goes only to the game: if it isn't the foreground window, drop any held keys and
    // reset head tracking so alt-tabbing back does not snap the view.
    HWND hwnd = WindowFromDC((HDC)hdc);
    if (hwnd == nullptr || GetForegroundWindow() != GetAncestor(hwnd, GA_ROOT)) {
        ReleaseAll();
        g_haveLastHead = false;
        return;
    }

    const AnaxConfig& config = GetAnaxConfig();
    float turn = 0.0f, look = 0.0f;
    PollControllers(dt, turn, look);

    float dYaw = 0.0f, dPitch = 0.0f;
    if (config.vrHeadLook) {
        HeadDelta(poses[vr::k_unTrackedDeviceIndex_Hmd], dYaw, dPitch);
        look = config.vrHeadPitch ? dPitch : 0.0f;
    }

    float perCount = config.vrDegreesPerCount;
    // Mouse +x turns right, mouse +y looks down (unless the game's own invert is on).
    g_carryX += (dYaw + turn) / perCount;
    g_carryY += (config.vrInvertPitch ? look : -look) / perCount;
    int dx = (int)g_carryX;
    int dy = (int)g_carryY;
    g_carryX -= (float)dx;
    g_carryY -= (float)dy;
    MoveMouse(dx, dy, config.vrMouseMethod);
    g_diag.headYaw += dYaw;
    g_diag.headPitch += dPitch;
    g_diag.countsX += dx;
    g_diag.countsY += dy;
}

}  // namespace

void VrPresentFrame(void* hdc) {
    const AnaxConfig& config = GetAnaxConfig();
    if (!config.vr) {
        if (g_state == State::Running) {
            ReleaseAll();
        }
        return;
    }
    if (g_state == State::Failed) {
        return;
    }
    if (g_state == State::Off) {
        g_state = InitVr() ? State::Running : State::Failed;
        if (g_state != State::Running) {
            return;
        }
    }

    const GlComputeApi& gl = GetGlComputeApi();
    if (!gl.loaded) {
        return;
    }
    SubmitEyes(gl, hdc);
    TrackDiagnostics();
    UpdatePosesAndInput(hdc);

    ++g_frames;
    if ((g_frames % 900) == 1) {
        printf("[opengl32_enh_cpp] vr: frame %u submitted\n", g_frames);
    }
}
