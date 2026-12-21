#pragma once

// DLSS 5 (NVIDIA DLSS 3D-Guided Neural Rendering, "DLSS-NR") cannot run inside this proxy, for two
// reasons that are not going away:
//   - NGX and nvngx_dlssnr.dll exist only as x64 (and ARM) binaries, and the proxy is a 32-bit
//     DLL loaded into a 32-bit game. There is nothing to link and nothing that would load.
//   - DLSS-NR evaluates on Vulkan or D3D12 only. The game is OpenGL.
// So the network runs in a separate x64 Vulkan process, dlss5_host.exe (see host/), and the proxy
// hands each frame to it through named shared memory. This header is the whole contract between
// the two, which is why it uses only fixed-width types: the same struct is compiled 32-bit on
// one side and 64-bit on the other, and must lay out identically in both.
//
// Prototype transport, on purpose: the proxy reads the frame back to the CPU, the host uploads it,
// runs the network, and reads the result back for the proxy to upload again. That is several
// full-frame copies per frame. A zero-copy version (Vulkan-exported memory imported into GL with
// GL_EXT_memory_object_win32, plus shared semaphores) is the obvious follow-up; this file is
// shaped so only the data plane would change.
//
// Two mappings and two events, all named after the GAME's process id, so two games running at
// once never meet:
//   control  "Local\opengl32_enh_dlss5_<pid>_ctl"        Dlss5Control, fixed size
//   data     "Local\opengl32_enh_dlss5_<pid>_data_<gen>"  the frame, sized for one resolution;
//                                                          a resize makes a new one with gen+1
//   request  "Local\opengl32_enh_dlss5_<pid>_req"        proxy -> host: a frame is ready
//   done     "Local\opengl32_enh_dlss5_<pid>_done"       host -> proxy: the frame was processed
// The proxy creates all four; the host only opens them.
//
// Data mapping layout, every plane in OpenGL row order (row 0 is the BOTTOM of the image, as
// glReadPixels returns it). The host flips to top-down before the network sees anything - the
// network has priors about which way is up - and flips the result back.
//   color   width*height RGBA8, gamma-encoded (display space). Overwritten with the result.
//   depth   width*height float, hardware depth 0..1, NOT inverted (near = 0)
//   motion  width*height float2, pixels, previous minus current, in GL's y-up convention

#include <stdint.h>

const uint32_t kDlss5Magic = 0x35534C44u; // "DLS5"
const uint32_t kDlss5Version = 1;

enum Dlss5HostState : int32_t {
    kDlss5HostStarting = 0,  // launched, not yet through NGX init
    kDlss5HostReady = 1,     // NGX up and DLSS-NR available; frames are accepted
    kDlss5HostFailed = 2,    // gave up for good; hostMessage says why. The proxy stops asking.
};

struct Dlss5Control {
    uint32_t magic;
    uint32_t version;
    volatile int32_t hostState;   // Dlss5HostState, written by the host only
    uint32_t dataGeneration;      // which data mapping is current, written by the proxy only

    // This request's frame. Written by the proxy before it signals the request event.
    uint32_t width;
    uint32_t height;
    float jitterX;                // this frame's sub-pixel projection offset, in pixels
    float jitterY;
    int32_t reset;                // 1 = no history (first frame, scene cut, resize)
    float intensity;              // DLSS-NR's own parameters - see Dlss5Params in config.h
    float toneStrength;
    float structureStrength;
    int32_t model;                // 0..2: models A, B, C
    int32_t useAutoMask;
    float skinStructureStrength;

    // Sequencing. The proxy bumps requestSeq and signals; the host processes, copies requestSeq
    // into completedSeq and signals done. A done event whose completedSeq is not the one the
    // proxy is waiting for is a stale one from a request it already gave up on.
    volatile uint32_t requestSeq;
    volatile uint32_t completedSeq;
    volatile int32_t lastResult;  // 1 = color now holds the network's output, 0 = untouched

    char hostMessage[256];        // a human-readable reason, NUL-terminated, from the host
};

// Byte offsets of the three planes, and the total size of a data mapping for width x height.
inline uint64_t Dlss5ColorOffset(uint32_t, uint32_t) { return 0; }
inline uint64_t Dlss5DepthOffset(uint32_t w, uint32_t h) { return (uint64_t)w * h * 4; }
inline uint64_t Dlss5MotionOffset(uint32_t w, uint32_t h) { return (uint64_t)w * h * 8; }
inline uint64_t Dlss5DataBytes(uint32_t w, uint32_t h) { return (uint64_t)w * h * 16; }

// Kernel object names for a game process id. `out` must hold at least 96 chars.
void Dlss5ControlName(uint32_t pid, char* out, int outSize);
void Dlss5DataName(uint32_t pid, uint32_t generation, char* out, int outSize);
void Dlss5RequestEventName(uint32_t pid, char* out, int outSize);
void Dlss5DoneEventName(uint32_t pid, char* out, int outSize);

// ---- Proxy side ---------------------------------------------------------------------------

// The proxy's end: owns the mappings and events and the host process. Never blocks the game for
// longer than the timeout handed to Submit(), and never at all while the host is still starting.
class Dlss5Client {
public:
    ~Dlss5Client() { Shutdown(); }

    // Creates the control mapping and both events for this process, then launches
    // `hostExePath --serve <this pid>`. False if any of that failed (the reason is logged); the
    // caller then treats the stage as unavailable for the rest of the process.
    bool Launch(const char* hostExePath);

    // Starting until the host finishes NGX init; Failed also when the host process has exited.
    Dlss5HostState State();
    const char* HostMessage() const;

    // Makes the data mapping fit width x height (a new generation when the size changed) and
    // returns the three planes to fill. False if the mapping could not be made, or while the
    // host is still working on a request Submit() already timed out on (it will write into
    // these planes when it finishes) - the caller passes that frame through.
    bool Prepare(uint32_t width, uint32_t height, unsigned char** color, float** depth,
                 float** motion);

    // Sends the planes filled since Prepare() with `params`' per-frame fields (everything from
    // jitterX to skinStructureStrength; width/height come from Prepare), and waits up to
    // timeoutMs. True only if the host answered THIS request and wrote color.
    bool Submit(const Dlss5Control& params, unsigned timeoutMs);

    // Closes everything and ends the host. Safe to call twice.
    void Shutdown();

private:
    void* controlMapping_ = nullptr;
    Dlss5Control* control_ = nullptr;
    void* dataMapping_ = nullptr;
    unsigned char* data_ = nullptr;
    uint32_t dataWidth_ = 0;
    uint32_t dataHeight_ = 0;
    void* requestEvent_ = nullptr;
    void* doneEvent_ = nullptr;
    void* hostProcess_ = nullptr;
    uint32_t pid_ = 0;
};

// ---- Host side (dlss5_host.exe and the test fake host) ------------------------------------

// What a host does with one frame: rewrite `color` in place from the other planes. Returns true
// when color now holds the result, false to leave the frame untouched. Planes are as above.
typedef bool (*Dlss5ProcessFn)(void* user, const Dlss5Control& request, unsigned char* color,
                               const float* depth, const float* motion);

// Serves the game process `gamePid` until it exits (or its control mapping disappears): opens
// the objects the proxy made, reports `initialState` (Ready, or Failed with `failMessage`), then
// processes each request through `process`. Returns the process exit code. A Failed host keeps
// running only long enough to publish why, then returns.
int Dlss5ServeGame(uint32_t gamePid, Dlss5HostState initialState, const char* failMessage,
                   Dlss5ProcessFn process, void* user);
