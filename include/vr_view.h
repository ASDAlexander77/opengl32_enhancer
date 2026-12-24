#pragma once

#include "vr_screen.h"

// Matrix math for the full VR view (vr_mode.cpp). Header-only and free of OpenVR and GL so
// vr_view_test can check it without either.
//
// VrMat4 is GL's layout: element (row, col) is m[col * 4 + row]. float[3][4] poses are OpenVR's
// [row][column] rigid transforms, columns = right, up, back, position - the same axes as GL eye
// space, so a pose converts without any swizzle.

struct VrMat4 { float m[16]; };

// Extents of a view at unit distance: left < right, down < up.
struct VrTangents { float left, right, down, up; };

inline VrMat4 VrMultiply(const VrMat4& a, const VrMat4& b) {
    VrMat4 out;
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            out.m[c * 4 + r] = 0.0f;
            for (int k = 0; k < 4; ++k) out.m[c * 4 + r] += a.m[k * 4 + r] * b.m[c * 4 + k];
        }
    }
    return out;
}

inline VrMat4 VrFromPose(const float p[3][4]) {
    return {{p[0][0], p[1][0], p[2][0], 0, p[0][1], p[1][1], p[2][1], 0,
             p[0][2], p[1][2], p[2][2], 0, p[0][3], p[1][3], p[2][3], 1}};
}

// Inverse of a rotation + translation.
inline VrMat4 VrRigidInverse(const VrMat4& a) {
    VrMat4 o = {{a.m[0], a.m[4], a.m[8], 0, a.m[1], a.m[5], a.m[9], 0, a.m[2], a.m[6], a.m[10], 0, 0, 0, 0, 1}};
    for (int r = 0; r < 3; ++r) {
        o.m[12 + r] = -(o.m[r] * a.m[12] + o.m[4 + r] * a.m[13] + o.m[8 + r] * a.m[14]);
    }
    return o;
}

// Takes the seated viewer's space (the upright frame `anchor`, which stands in for the game's
// own camera) to one eye's space, with metres multiplied by unitsPerMetre.
inline VrMat4 VrEyeView(const VrMat4& anchor, const VrMat4& head, const VrMat4& eyeToHead,
                        float unitsPerMetre) {
    VrMat4 v = VrRigidInverse(VrMultiply(VrMultiply(VrRigidInverse(anchor), head), eyeToHead));
    for (int i = 12; i < 15; ++i) v.m[i] *= unitsPerMetre;
    return v;
}

inline VrMat4 VrFrustum(const VrTangents& t, float n, float f) {
    float w = t.right - t.left, h = t.up - t.down;
    return {{2 / w, 0, 0, 0, 0, 2 / h, 0, 0, (t.right + t.left) / w, (t.up + t.down) / h,
             -(f + n) / (f - n), -1, 0, 0, -2 * f * n / (f - n), 0}};
}

// The extents of a projection matrix in OpenVR's layout (row-major, y up, looking down -z), such
// as IVRSystem::GetProjectionMatrix returns. Taken from the matrix because GetProjectionRaw's
// "top" and "bottom" are easy to read the wrong way up, which only shows on a headset that sees
// further down than up.
inline VrTangents VrTangentsFromProjection(const float m[4][4]) {
    return {(m[0][2] - 1.0f) / m[0][0], (m[0][2] + 1.0f) / m[0][0],
            (m[1][2] - 1.0f) / m[1][1], (m[1][2] + 1.0f) / m[1][1]};
}

// Multiplied onto the game's own projection, puts what the game would draw into the part
// `rect` (its viewport, as NDC extents of the whole game screen) onto a flat panel `distance`
// metres ahead, halfWidth x halfHeight metres. eyeView is VrEyeView at 1 unit per metre.
//
// Clip z is taken from the game rather than the panel's plane, so a small 3D view (a portrait)
// still depth-sorts; 0.4 keeps it inside the clip volume when the panel is seen at an angle.
inline VrMat4 VrPanel(const VrTangents& eye, const VrMat4& eyeView, const VrTangents& rect,
                      float halfWidth, float halfHeight, float distance) {
    float cx = 0.5f * (rect.left + rect.right), sx = 0.5f * (rect.right - rect.left);
    float cy = 0.5f * (rect.down + rect.up), sy = 0.5f * (rect.up - rect.down);
    VrMat4 place = {{halfWidth * sx, 0, 0, 0, 0, halfHeight * sy, 0, 0, 0, 0, 0, 0,
                     halfWidth * cx, halfHeight * cy, -distance, 1}};
    VrMat4 out = VrMultiply(VrMultiply(VrFrustum(eye, 0.05f, 100.0f), eyeView), place);
    out.m[2] = out.m[6] = out.m[14] = 0.0f;
    out.m[10] = 0.4f * distance;
    return out;
}
