// See vr_game.h.
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "vr_game.h"

namespace {

// Addresses as the files are linked; anox.exe has no relocations, ref_gl.dll may be moved.
constexpr uintptr_t kExeBase = 0x00400000;
constexpr uintptr_t kRefBase = 0x10000000;
constexpr uintptr_t kStereoCvar = 0x01099E78;      // cvar_t* cl_stereo
constexpr uintptr_t kSeparationCvar = 0x01099E7C;  // cvar_t* cl_stereo_separation
constexpr uintptr_t kLoopExit = 0x0042D429;        // jmp out of the per-eye loop
constexpr uintptr_t kQueueClear = 0x0041DAA1;      // mov [interface queue length], 0
constexpr uintptr_t kQueueLength = 0x004B02B4;
// The per-eye loop's call of V_RenderView(float separation), which builds the scene and draws the
// world, and the function itself.
constexpr uintptr_t kRenderViewCall = 0x0042D3E0;
constexpr uintptr_t kRenderView = 0x00433A15;
// anoxgfx.dll, which may be moved: the build these offsets were read from, and its clocks (ATime) -
// three of them, 0x60 bytes each. Clock 1 is the game's, clock 2 stops with it.
constexpr DWORD kGfxTimeStamp = 0x3ED48362;
constexpr uintptr_t kGfxIsPaused = 0x18180, kGfxFrameUsec = 0x17FF0, kGfxClocks = 0x60288;
constexpr size_t kClockSize = 0x60, kClockPauses = 0x04;
constexpr size_t kClockElapsed[3] = {0x30, 0x40, 0x58};  // this frame's milliseconds, microseconds, seconds
constexpr uintptr_t kCursorX = 0x010E76CC;         // int, 0..639; y follows, 0..479
constexpr uintptr_t kRefStereoEnabled = 0x100D962C;
constexpr uintptr_t kRefFrustum = 0x100D9200;      // cplane_t[4]
constexpr size_t kCvarValue = 0x14;

struct Plane {
    float normal[3];
    float dist;
    unsigned char type, signbits, pad[2];
};
static_assert(sizeof(Plane) == 0x14, "cplane_t");

bool InImage(uintptr_t base, uintptr_t address, size_t size) {
    auto dos = (const IMAGE_DOS_HEADER*)base;
    auto nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    return address >= base && address + size <= base + nt->OptionalHeader.SizeOfImage;
}

bool Matches(uintptr_t base, uintptr_t address, const unsigned char* bytes, size_t size) {
    return InImage(base, address, size) && memcmp((const void*)address, bytes, size) == 0;
}

// The game's clocks, or null if anoxgfx.dll is not the build they were found in.
unsigned char* GfxClocks() {
    HMODULE gfx = GetModuleHandleA("anoxgfx.dll");
    if (gfx == nullptr) return nullptr;
    uintptr_t base = (uintptr_t)gfx;
    auto nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kGfxTimeStamp ||
        (uintptr_t)GetProcAddress(gfx, "ATime_IsPaused") != base + kGfxIsPaused ||
        (uintptr_t)GetProcAddress(gfx, "ATime_GetFrameUsec") != base + kGfxFrameUsec ||
        !InImage(base, base + kGfxClocks, 3 * kClockSize)) {
        return nullptr;
    }
    return (unsigned char*)(base + kGfxClocks);
}

VrGameImage g_image = VrGameImage::Single;

// Stands in for V_RenderView in the per-eye loop. For the second eye the game's clock is paused
// and shows no time elapsed while the world is drawn, which is a state the game has of its own:
// it then redraws the scene it already has, and its renderer moves nothing on. Only the world -
// paused for the 2D that follows, the game would put its pause banner in that eye.
void __cdecl RenderViewHook(float separation) {
    unsigned char* clocks = g_image == VrGameImage::SecondEye ? GfxClocks() : nullptr;
    uint64_t saved[2][3];
    if (clocks != nullptr) {
        for (int c = 1; c <= 2; ++c) {
            for (int i = 0; i < 3; ++i) {
                uint64_t* elapsed = (uint64_t*)(clocks + c * kClockSize + kClockElapsed[i]);
                saved[c - 1][i] = *elapsed;
                *elapsed = 0;  // all-zero bits is also 0.0
            }
        }
        ++*(int*)(clocks + kClockSize + kClockPauses);
        static bool said = false;
        if (!said) {
            said = true;
            printf("[opengl32_enh_cpp] vr: the second eye is drawn with the game's clock stopped (%llu us held back)\n",
                   (unsigned long long)saved[0][1]);
        }
    }
    ((void(__cdecl*)(float))kRenderView)(separation);
    if (clocks != nullptr) {
        --*(int*)(clocks + kClockSize + kClockPauses);
        for (int c = 1; c <= 2; ++c) {
            for (int i = 0; i < 3; ++i) {
                *(uint64_t*)(clocks + c * kClockSize + kClockElapsed[i]) = saved[c - 1][i];
            }
        }
    }
}

bool ExeMatches() {
    uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
    const unsigned char separation[] = {0xA1, 0x7C, 0x9E, 0x09, 0x01, 0xD9, 0x40, 0x14};
    const unsigned char stereo[] = {0x8B, 0x15, 0x78, 0x9E, 0x09, 0x01, 0xD9, 0x42, 0x14};
    const unsigned char nextEye[] = {0xE9, 0xA6, 0xFE, 0xFF, 0xFF};
    if (base != kExeBase || !InImage(base, kSeparationCvar, 4) ||
        !Matches(base, 0x0042D224, separation, sizeof(separation)) ||
        !Matches(base, 0x0042D274, stereo, sizeof(stereo)) ||
        !Matches(base, kLoopExit + 2, nextEye, sizeof(nextEye))) {
        return false;
    }
    // Either the queue's address or ours is in the middle, see VrGameBeginImage.
    const unsigned char clear[] = {0xC7, 0x05}, zero[] = {0, 0, 0, 0, 0x8B, 0xE5};
    // Where the game's own mouse code adds to the cursor.
    const unsigned char cursor[] = {0xA1, 0xCC, 0x76, 0x0E, 0x01, 0x03, 0x45, 0xF0};
    if (!Matches(base, kQueueClear, clear, sizeof(clear)) || !Matches(base, kQueueClear + 6, zero, sizeof(zero)) ||
        !Matches(base, 0x00441BDA, cursor, sizeof(cursor)) || !InImage(base, kCursorX, 8)) {
        return false;
    }
    // V_RenderView: "if (valid frame && !ATime_IsPaused(1)) build the scene", and later
    // "if (paused) elapsed = 0" just before the scene is drawn.
    const unsigned char build[] = {0x0F, 0x84, 0xAD, 0x03, 0x00, 0x00};
    const unsigned char paused[] = {0x6A, 0x01, 0xFF, 0x15, 0x98, 0x83, 0x45, 0x00};
    const unsigned char elapsed[] = {0xC7, 0x05, 0xE0, 0xE0, 0x00, 0x01, 0, 0, 0, 0};
    const unsigned char* call = (const unsigned char*)kRenderViewCall;
    if (!Matches(base, 0x00433A59, build, sizeof(build)) || !Matches(base, 0x00433A68, paused, sizeof(paused)) ||
        !Matches(base, 0x00433F48, elapsed, sizeof(elapsed)) || !InImage(base, kRenderViewCall, 5) || call[0] != 0xE8) {
        return false;
    }
    uintptr_t target = kRenderViewCall + 5 + *(const int32_t*)(call + 1);
    if (target != kRenderView && target != (uintptr_t)&RenderViewHook) {
        return false;
    }
    const unsigned char* jump = (const unsigned char*)kLoopExit;
    return jump[0] == 0xEB && (jump[1] == 0x05 || jump[1] == 0x00);
}

// Offset to add to a ref_gl address, or false. Looked up each time: a mode change reloads it.
bool RefDelta(uintptr_t& delta) {
    uintptr_t base = (uintptr_t)GetModuleHandleA("ref_gl.dll");
    if (base == 0) return false;
    delta = base - kRefBase;
    unsigned char cull[6] = {0xD9, 0x80};  // fld [eax + frustum.dist], in R_CullBox
    unsigned char begin[6] = {0x83, 0x3D};  // cmp [stereo_enabled], in BeginFrame
    uint32_t dist = (uint32_t)(kRefFrustum + 0x0C + delta), enabled = (uint32_t)(kRefStereoEnabled + delta);
    memcpy(cull + 2, &dist, 4);
    memcpy(begin + 2, &enabled, 4);
    return Matches(base, 0x10013DD2 + delta, cull, sizeof(cull)) &&
           Matches(base, 0x1002E639 + delta, begin, sizeof(begin));
}

}  // namespace

bool VrGameSupported() {
    uintptr_t delta;
    return ExeMatches() && RefDelta(delta) && GfxClocks() != nullptr;
}

void VrGameEnableStereo() {
    uintptr_t delta;
    unsigned char* stereo = *(unsigned char**)kStereoCvar;
    unsigned char* separation = *(unsigned char**)kSeparationCvar;
    if (stereo == nullptr || separation == nullptr || !RefDelta(delta)) {
        return;
    }
    unsigned char* jump = (unsigned char*)kLoopExit;
    if (jump[1] != 0x00) {
        unsigned char* call = (unsigned char*)kRenderViewCall;
        DWORD old, oldCall;
        if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &oldCall)) {
            return;
        }
        if (!VirtualProtect(jump, 2, PAGE_EXECUTE_READWRITE, &old)) {
            VirtualProtect(call, 5, oldCall, &oldCall);
            return;
        }
        // The hook first: once the loop runs twice, the second eye must already go through it.
        *(int32_t*)(call + 1) = (int32_t)((uintptr_t)&RenderViewHook - (kRenderViewCall + 5));
        jump[1] = 0x00;  // fall into "next eye" instead of leaving the loop
        VirtualProtect(jump, 2, old, &old);
        VirtualProtect(call, 5, oldCall, &oldCall);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
        FlushInstructionCache(GetCurrentProcess(), jump, 2);
        printf("[opengl32_enh_cpp] vr: the game now draws each frame once per eye\n");
    }
    // Only its sign matters, telling the renderer which eye it is; the real eye positions come
    // from the headset.
    *(float*)(separation + kCvarValue) = 0.001f;
    *(float*)(stereo + kCvarValue) = 1.0f;
    *(int*)(kRefStereoEnabled + delta) = 1;
}

namespace {
// Changes code between images, on the only thread that runs it.
template <typename T>
void Patch(uintptr_t address, T want, bool& writable) {
    T* code = (T*)address;
    DWORD old;
    if (!writable && !(writable = VirtualProtect(code, sizeof(T), PAGE_EXECUTE_READWRITE, &old) != 0)) {
        return;
    }
    if (*code != want) {
        *code = want;
        FlushInstructionCache(GetCurrentProcess(), code, sizeof(T));
    }
}
}  // namespace

void VrGameBeginImage(VrGameImage image) {
    static int ignored;
    static bool queueWritable = false;
    Patch<uint32_t>(kQueueClear + 2,
                    image == VrGameImage::FirstEye ? (uint32_t)(uintptr_t)&ignored : (uint32_t)kQueueLength,
                    queueWritable);
    g_image = image;  // see RenderViewHook
}

void VrGameMoveCursor(float dx, float dy) {
    static float carry[2] = {};
    const float move[2] = {dx, dy};
    const int size[2] = {640, 480};
    int* cursor = (int*)kCursorX;
    for (int i = 0; i < 2; ++i) {
        carry[i] += move[i];
        int whole = (int)carry[i];
        carry[i] -= (float)whole;
        int at = cursor[i] + whole;
        cursor[i] = at < 0 ? 0 : at >= size[i] ? size[i] - 1 : at;
    }
}

void VrGameDisableCulling() {
    uintptr_t delta;
    if (!RefDelta(delta)) {
        return;
    }
    Plane* planes = (Plane*)(kRefFrustum + delta);
    for (int i = 0; i < 4; ++i) {
        planes[i] = {{0.0f, 0.0f, 0.0f}, -1e30f, 0, 0, {0, 0}};  // everything is on the inside
    }
}
