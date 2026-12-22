// Checks where the room-fixed VR screen is placed (vr_screen.h). No GPU or headset needed.
#include <cmath>
#include <cstdio>

#include "vr_screen.h"

namespace {

int g_failures = 0;

// Head at (1, 1.6, 2), turned right by yaw, then looking up by pitch (degrees).
void Head(float yaw, float pitch, float m[3][4]) {
    float y = yaw / 57.29578f, p = pitch / 57.29578f;
    float cy = cosf(y), sy = sinf(y), cp = cosf(p), sp = sinf(p);
    const float r[3][4] = {{cy, sy * -sp, -sy * cp, 1.0f},
                           {0.0f, cp, -sp, 1.6f},
                           {sy, cy * sp, cy * cp, 2.0f}};
    for (int i = 0; i < 12; ++i) m[i / 4][i % 4] = r[i / 4][i % 4];
}

void Expect(const char* what, float yaw, float pitch, float px, float pz, float rightX, float rightZ) {
    float head[3][4], s[3][4];
    Head(yaw, pitch, head);
    VrScreenTransform(head, 2.0f, s);
    auto near = [](float a, float b) { return fabsf(a - b) < 0.001f; };
    // Right axis = the viewer's right (else the image is mirrored); back axis points at the viewer.
    bool ok = near(s[0][3], px) && near(s[1][3], 1.6f) && near(s[2][3], pz) &&
              near(s[0][0], rightX) && near(s[1][0], 0) && near(s[2][0], rightZ) &&
              near(s[0][1], 0) && near(s[1][1], 1) && near(s[2][1], 0) &&
              near(s[0][2], (1.0f - px) / 2) && near(s[1][2], 0) && near(s[2][2], (2.0f - pz) / 2);
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) {
        ++g_failures;
        for (auto& row : s) printf("  %.3f %.3f %.3f %.3f\n", row[0], row[1], row[2], row[3]);
    }
}

}  // namespace

int main() {
    Expect("facing forward", 0, 0, 1, 0, 1, 0);
    Expect("turned right", 90, 0, 3, 2, 0, 1);
    Expect("turned around", 180, 0, 1, 4, -1, 0);
    Expect("looking 40 degrees down keeps it level", 0, -40, 1, 0, 1, 0);
    Expect("turned right, looking 40 degrees up", 90, 40, 3, 2, 0, 1);
    Expect("looking straight down", 90, -90, 3, 2, 0, 1);
    Expect("looking straight up", 90, 90, 3, 2, 0, 1);
    printf(g_failures == 0 ? "ALL PASS\n" : "%d FAILURES\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
