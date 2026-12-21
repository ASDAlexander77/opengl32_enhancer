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
// Two data planes:
//   - Zero-copy (op GpuSetup/GpuFrame), used whenever the host's Vulkan device is the GL
//     context's GPU. The host allocates the four images DLSS-NR reads and writes as exportable
//     dedicated memory, plus two exportable binary semaphores, and duplicates their NT handles
//     into the game process; the proxy imports them with GL_EXT_memory_object_win32 /
//     GL_EXT_semaphore_win32 (the nvpro-samples gl_vk_simple_interop pattern, across processes).
//     Per frame the proxy writes the inputs, signals `ready` from GL, and sends the request; the
//     host submits [wait ready, evaluate, signal done] and answers as soon as that is SUBMITTED,
//     not finished; GL then waits on `done` on the GPU. Nothing crosses the CPU.
//     Binary semaphores must stay paired. A GpuFrame answer says whether `done` was signalled
//     (lastResult 1 or 2); if so the proxy waits on it exactly once, late if it had already
//     given up on the request. If not (0 - the default, so a host that does not know the op is
//     safe), GL must NOT wait - it would block the game's GPU queue for good - and the proxy
//     drops the shared set instead, since its `ready` was left signalled.
//   - CPU (op CpuFrame), the fallback: the frame goes through the data mapping below.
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

#include <stddef.h>
#include <stdint.h>

const uint32_t kDlss5Magic = 0x35534C44u; // "DLS5"
const uint32_t kDlss5Version = 3;

enum Dlss5HostState : int32_t {
    kDlss5HostStarting = 0,  // launched, not yet through NGX init
    kDlss5HostReady = 1,     // NGX up and DLSS-NR available; frames are accepted
    kDlss5HostFailed = 2,    // gave up for good; hostMessage says why. The proxy stops asking.
};

enum Dlss5Op : int32_t {
    kDlss5OpCpuFrame = 0,  // planes in the data mapping, result written back into color
    kDlss5OpGpuSetup = 1,  // (re)create the shared images for width x height; publishes shared*
    kDlss5OpGpuFrame = 2,  // the shared images hold this frame; answered once submitted
};

// Which NGX feature a frame request runs. Both take the same four images; DLAA is DLSS Super
// Resolution at PerfQuality DLAA (render size = output size), so it resolves jittered frames into
// an antialiased one and needs taa's projection jitter armed.
enum Dlss5Feature : int32_t {
    kDlss5FeatureNeuralRendering = 0,  // DLSS-NR ("DLSS 5")
    kDlss5FeatureDlaa = 1,             // DLSS SR in DLAA mode
};

// Shared image slots, in this order everywhere (handles, sizes, GL textures).
enum Dlss5SharedImage { kDlss5Color = 0, kDlss5Depth = 1, kDlss5Motion = 2, kDlss5Output = 3,
                        kDlss5SharedImageCount = 4 };

// Shared images are TOP-DOWN (row 0 = top of the screen), as the network wants them; the proxy
// flips while packing and unpacking. Formats (Vulkan / GL):
//   color   R8G8B8A8_UNORM / GL_RGBA8, gamma-encoded
//   depth   R32_SFLOAT     / GL_R32F,  hardware depth, near = 0
//   motion  R32G32_SFLOAT  / GL_RG32F, pixels, previous minus current, y DOWN
//   output  R8G8B8A8_UNORM / GL_RGBA8
// Layout hand-over: the proxy signals `ready` with the inputs in SHADER_READ_ONLY and the
// output in GENERAL; the host leaves everything in SHADER_READ_ONLY when it signals `done`.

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
    int32_t op;                   // Dlss5Op

    // Sequencing. The proxy bumps requestSeq and signals; the host processes, copies requestSeq
    // into completedSeq and signals done. A done event whose completedSeq is not the one the
    // proxy is waiting for is a stale one from a request it already gave up on.
    volatile uint32_t requestSeq;
    volatile uint32_t completedSeq;
    volatile int32_t lastResult;  // CpuFrame: 1 = color holds the output. GpuSetup: 1 = shared*
                                  // published. GpuFrame: 1 = evaluate submitted, `done` will
                                  // follow it; GpuFrame: 2 = evaluated, `done` signalled; 1 = `done`
                                  // signalled, output untouched; 0 = nothing signalled.
    int32_t gpuCapable;           // host: 1 = its Vulkan device is the GL device and can export

    // Published by the host on a successful GpuSetup. Handles are valid in the GAME process
    // (duplicated into it); the proxy closes them once imported or discarded.
    uint32_t sharedGeneration;
    uint32_t sharedWidth;
    uint32_t sharedHeight;
    int32_t feature;              // proxy, per frame request: Dlss5Feature
    uint64_t memoryHandle[kDlss5SharedImageCount];
    uint64_t memorySize[kDlss5SharedImageCount];
    uint64_t readySemaphore;      // GL signals, Vulkan waits
    uint64_t doneSemaphore;       // Vulkan signals, GL waits

    // Test hook: a host run with --fake-network reports what it read from the shared depth and
    // motion images at top-down pixel (1, 2): depth, motion.x, motion.y, and the request's
    // feature.
    float probe[4];

    char hostMessage[256];        // a human-readable reason, NUL-terminated, from the host
};

// The struct is compiled 32-bit in the proxy and 64-bit in the host: pin the layout.
static_assert(sizeof(Dlss5Control) == 448, "Dlss5Control layout must match across arches");
static_assert(offsetof(Dlss5Control, memoryHandle) == 96, "uint64 fields must stay 8-aligned");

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
    // `glDeviceUuid` (16 bytes, GL_DEVICE_UUID_EXT) lets the host pick the same GPU and offer
    // zero-copy; null means CPU frames only. `extraArgs` (may be null) is appended to the host's
    // command line - tests use it for --fake-network.
    bool Launch(const char* hostExePath, const unsigned char* glDeviceUuid = nullptr,
                const char* extraArgs = nullptr);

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

    // Last sequence number this side sent (for the late `done` wait after a timeout).
    uint32_t LastSentSeq() const;

    // ---- Zero-copy -------------------------------------------------------------------------
    // The host said it can share images with this GL device.
    bool GpuCapable() const;
    // No request outstanding (the host has answered the last one sent). Never waits.
    bool Idle() const;
    // Sends a GpuSetup for width x height and returns at once; the answer shows up as a new
    // SharedInfo() once Idle(). False if not Idle() or the host is not Ready.
    bool RequestGpuSetup(uint32_t width, uint32_t height);
    // The last published shared set; false if none was published since the last call (each
    // generation is handed out once, so its handles are closed exactly once).
    bool TakeSharedInfo(Dlss5Control& out);
    // Sends a GpuFrame (per-frame fields from `params`, size from the shared set) and waits up
    // to timeoutMs for the host to SUBMIT it: the host's lastResult (2/1/0, see above), or -1 =
    // no answer in time or the host died.
    int SubmitGpu(const Dlss5Control& params, unsigned timeoutMs);
    // lastResult of the newest answered request (meaningful once Idle()).
    int LastResult() const;
    // The host's probe values (a --fake-network host only; see Dlss5Control::probe).
    void Probe(float out[4]) const;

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
    uint32_t takenGeneration_ = 0;

    uint32_t Send(const Dlss5Control& params, int32_t op, uint32_t width, uint32_t height);
    int WaitFor(uint32_t seq, unsigned timeoutMs);
};

// ---- Host side (dlss5_host.exe and the test fake host) ------------------------------------

// What a host does with one frame: rewrite `color` in place from the other planes. Returns true
// when color now holds the result, false to leave the frame untouched. Planes are as above.
typedef bool (*Dlss5ProcessFn)(void* user, const Dlss5Control& request, unsigned char* color,
                               const float* depth, const float* motion);

// What a host does with a GpuSetup or GpuFrame request: reads the request fields from, and
// publishes shared* / probe into, the live control block. Returns lastResult.
typedef int32_t (*Dlss5GpuFn)(void* user, Dlss5Control* control);

// Serves the game process `gamePid` until it exits (or its control mapping disappears): opens
// the objects the proxy made, reports `initialState` (Ready, or Failed with `failMessage`), then
// processes each request through `process`. Returns the process exit code. A Failed host keeps
// running only long enough to publish why, then returns.
// GpuSetup/GpuFrame requests go to `gpu` (null: answered with lastResult 0); `gpuCapable` is
// published alongside Ready.
int Dlss5ServeGame(uint32_t gamePid, Dlss5HostState initialState, const char* failMessage,
                   Dlss5ProcessFn process, void* user, Dlss5GpuFn gpu = nullptr,
                   int32_t gpuCapable = 0);
