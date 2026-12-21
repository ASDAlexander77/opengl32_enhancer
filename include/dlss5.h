#pragma once

#include "projection_capture.h"

// DLSS 5 - NVIDIA's DLSS 3D-Guided Neural Rendering ("DLSS-NR") - as a post-effect stage.
// PROTOTYPE. The network cannot run in this process (see dlss5_ipc.h: x64-only, Vulkan/D3D12
// only), so this stage hands the frame to dlss5_host.exe. Two ways, chosen per run:
//
//   Zero-copy (when the host's Vulkan device is this GL context's GPU and the driver has
//   GL_EXT_memory_object_win32 + GL_EXT_semaphore_win32): the host's images are imported as GL
//   textures. One compute pass writes color, depth and motion straight into them (top-down, as
//   the network wants), GL signals `ready`, the host evaluates on the GPU and signals `done`,
//   GL waits on that ON THE GPU and a second pass writes the result into dstTexture. The CPU
//   only carries a small request and its answer.
//
//   CPU fallback: the same pass, read back into shared-memory planes, the host uploads, runs
//   DLSS-NR, reads back; the result is uploaded into dstTexture. Several full-frame copies.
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
    const char* hostArgs = nullptr;  // extra host command line (tests: --fake-network)
    bool allowZeroCopy = true;       // false forces the CPU path (tests)
    int feature = 0;                 // Dlss5Feature (dlss5_ipc.h): 0 DLSS-NR, 1 DLAA
};

// Which path the last ApplyDlss5 that produced a frame took (tests and logging).
enum class Dlss5Path { None, ZeroCopy, Cpu };
Dlss5Path LastDlss5Path();
// Tests: what a --fake-network host read from the shared depth/motion images (see dlss5_ipc.h).
void Dlss5HostProbe(float out[4]);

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
