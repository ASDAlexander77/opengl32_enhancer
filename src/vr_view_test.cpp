// Checks the full VR view's matrices (vr_view.h). No GPU or headset needed.
#include <cmath>
#include <cstdio>

#include "vr_view.h"

namespace {
int g_failures = 0;

struct P { float x, y, z; };

P Project(const VrMat4& a, float x, float y, float z, float w = 1) {
    float o[4];
    for (int r = 0; r < 4; ++r) o[r] = a.m[r] * x + a.m[4 + r] * y + a.m[8 + r] * z + a.m[12 + r] * w;
    return {o[0] / o[3], o[1] / o[3], o[2] / o[3]};
}
void Check(bool ok, const char* what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}
bool Near(float a, float b) { return fabsf(a - b) < 0.002f; }

VrMat4 Pose(float yaw, float x, float y, float z) {  // yaw + = turned right
    float a = yaw / 57.29578f;
    const float p[3][4] = {{cosf(a), 0, -sinf(a), x}, {0, 1, 0, y}, {sinf(a), 0, cosf(a), z}};
    return VrFromPose(p);
}
}  // namespace

int main() {
    const VrTangents eye = {-1.0f, 0.9f, -1.1f, 1.2f};
    VrMat4 proj = VrFrustum(eye, 4, 8192);
    P c = Project(proj, 100 * eye.right, 100 * eye.up, -100);
    Check(Near(c.x, 1) && Near(c.y, 1), "frustum: the lens's corner is the image's corner");
    Check(Near(Project(proj, 0, 0, -4).z, -1) && Near(Project(proj, 0, 0, -8192).z, 1), "frustum: near and far");

    // A headset that sees much further down than up, as OpenVR hands its projection over.
    const VrTangents lens = {-1.376f, 0.839f, -1.428f, 0.966f};
    VrMat4 lensProj = VrFrustum(lens, 0.1f, 100);
    float rows[4][4];
    for (int r = 0; r < 4; ++r) {
        for (int col = 0; col < 4; ++col) rows[r][col] = lensProj.m[col * 4 + r];
    }
    VrTangents back = VrTangentsFromProjection(rows);
    Check(Near(back.left, lens.left) && Near(back.right, lens.right) && Near(back.down, lens.down) &&
              Near(back.up, lens.up),
          "tangents: read back from a projection matrix, up and down not swapped");

    VrMat4 none = Pose(0, 0, 0, 0);
    VrMat4 anchor = Pose(30, 1, 1.6f, 2);
    P s = Project(VrEyeView(anchor, anchor, none, 32), 5, 6, -7);
    Check(Near(s.x, 5) && Near(s.y, 6) && Near(s.z, -7), "view: head at the anchor sees the game's own camera view");

    VrMat4 leftEye = Pose(0, -0.032f, 0, 0), rightEye = Pose(0, 0.032f, 0, 0);
    P l = Project(VrEyeView(anchor, anchor, leftEye, 32), 0, 0, -100);
    P r = Project(VrEyeView(anchor, anchor, rightEye, 32), 0, 0, -100);
    Check(l.x > 0 && r.x < 0 && Near(l.x - r.x, 0.064f * 32), "view: eyes are apart, and not swapped");

    P t = Project(VrEyeView(none, Pose(90, 0, 0, 0), none, 32), 100, 0, 0);
    Check(Near(t.x, 0) && Near(t.z, -100), "view: turning right brings what was on the right ahead");
    P u = Project(VrEyeView(none, Pose(0, 0, 0, -1), none, 32), 0, 0, -100);
    Check(Near(u.z, -68), "view: leaning 1 m forward moves 32 units closer");

    // Panel sized to the game's own view: its content must line up with the world behind it, or
    // the mouse cursor would not be over what it points at.
    const VrTangents full = {-1, 1, -1, 1};
    const float tx = 1.0f, ty = 0.75f, d = 3;
    VrMat4 centre = VrEyeView(none, none, none, 1);
    VrMat4 panel = VrPanel(eye, centre, full, d * tx, d * ty, d);
    P world = Project(proj, 0.5f * tx * 200, -0.25f * ty * 200, -200);
    P hud = Project(panel, 0.5f, -0.25f, 0);
    Check(Near(world.x, hud.x) && Near(world.y, hud.y), "panel: lines up with the world");
    P sub = Project(VrPanel(eye, centre, {0, 1, 0, 1}, d * tx, d * ty, d), -1, 1, 0);
    P mid = Project(panel, 0, 1, 0);
    Check(Near(sub.x, mid.x) && Near(sub.y, mid.y), "panel: a small view lands in its own part");
    VrMat4 turned = VrPanel(eye, VrEyeView(none, Pose(40, 0.1f, 0, 0), none, 1), full, d * tx, d * ty, d);
    P nearP = Project(turned, 0.2f, 0, -1), farP = Project(turned, 0.2f, 0, 1);
    Check(nearP.z < farP.z && nearP.z > -1 && farP.z < 1, "panel: keeps the game's depth order, inside the clip volume");

    printf(g_failures == 0 ? "ALL PASS\n" : "%d FAILURES\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
