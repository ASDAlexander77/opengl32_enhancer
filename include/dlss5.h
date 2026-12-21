#pragma once

#include "projection_capture.h"

// DLSS 5 - NVIDIA's DLSS 3D-Guided Neural Rendering ("DLSS-NR") - as a post-effect stage.
// PROTOTYPE. The network cannot run in this process (see dlss5_ipc.h: x64-only, Vulkan/D3D12
// only), so this stage packages the frame for dlss5_host.exe and waits for it to come back:
//
//   1. one compute pass writes this frame's color as gamma-encoded RGBA8 and a guide image of
//      camera motion vectors plus raw depth;
//   2. both are read back to the CPU straight into the shared-memory planes;
//   3. the host runs DLSS-NR over them and writes the color plane back;
//   4. the result is uploaded into dstTexture.
// That is a synchronous CPU round trip through another process every frame - fine for judging
// what the network does to this game, not how a shipping version would move the pixels.
//
// What DLSS-NR is given, and what it is not:
//   - color: the image as the chain has it at this point, clamped to 0..1. DLSS-NR expects
//     tone-mapped, gamma-encoded SDR - which is what this game draws - so this stage asks for
//     the Display color space (see ColorSpaceFor in post_effects.cpp).
//   - depth: the game's hardware depth, not inverted.
//   - motion vectors: CAMERA motion only, from depth and the previous camera, the same
//     reprojection taa's real path uses. As motion_blur.h explains, per-object motion does not
//     exist in anything this proxy can intercept, so animated characters look static to the
//     network and its temporal history can smear them.
//   - no UI buffer: HUD pixels go through the network and are put back afterwards by the
//     pipeline's generic HUD restore. The network's history still sees them.
//
// Every failure - host missing, still starting, failed, slow, crashed, inputs missing - returns
// false, and the caller then leaves the frame exactly as it was. A host that is slower than
// `timeoutMs` costs one frame of that wait, and the following frames pass through until it
// catches up (see Dlss5Client::Prepare).

struct Dlss5Params {
    float intensity;
    float toneStrength;
    float structureStrength;
    int model;
    bool autoMask;
    float skinStrength;
    const char* hostPath;   // relative paths are resolved against this DLL's folder
    int timeoutMs;
};

// Runs the stage. srcTexture and dstTexture are width x height RGBA16F, depthTexture the frame's
// depth at the same size. currentProjection is the frustum the depth was rendered with (jittered
// if taa's jitter is armed), previousProjection last frame's with its jitter removed,
// reprojection MotionBlurReprojection()'s matrix. jitterUv is this frame's jitter in UV units and
// jitterPixelsX/Y the same in pixels, both zero when nothing jitters.
bool ApplyDlss5(unsigned int srcTexture, unsigned int dstTexture, unsigned int depthTexture,
                int width, int height, const ProjectionParams& currentProjection,
                const ProjectionParams& previousProjection, const float reprojection[16],
                float jitterUvX, float jitterUvY, float jitterPixelsX, float jitterPixelsY,
                const Dlss5Params& params);

// The next frame starts DLSS-NR's history over: a scene cut, as for taa (ResetTaaHistory).
void ResetDlss5History();
