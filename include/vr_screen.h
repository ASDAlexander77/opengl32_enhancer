#pragma once

#include <cmath>

// Where vr_mode.cpp hangs its room-fixed screen: `distance` metres straight ahead of the head, at
// eye height, upright and facing the viewer. Head pitch and roll are ignored so that recentring
// while glancing down does not tilt the screen or sink it into the floor.
//
// Matrices are OpenVR's HmdMatrix34_t layout: [row][column], columns = right, up, back, position.
// Header-only and free of OpenVR so vr_screen_test can check it without a headset.
inline void VrScreenTransform(const float head[3][4], float distance, float out[3][4]) {
    float fx = -head[0][2], fz = -head[2][2];  // the headset looks down its -Z axis
    float len = sqrtf(fx * fx + fz * fz);
    if (len < 0.1f) {
        // Looking almost straight up or down: the top of the head (or the chin) points ahead.
        float sign = head[1][2] > 0.0f ? 1.0f : -1.0f;  // back axis up = looking down
        fx = sign * head[0][1];
        fz = sign * head[2][1];
        len = sqrtf(fx * fx + fz * fz);
    }
    fx /= len;
    fz /= len;
    const float result[3][4] = {
        {-fz, 0.0f, -fx, head[0][3] + fx * distance},
        {0.0f, 1.0f, 0.0f, head[1][3]},
        {fx, 0.0f, -fz, head[2][3] + fz * distance},
    };
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r][c] = result[r][c];
        }
    }
}
