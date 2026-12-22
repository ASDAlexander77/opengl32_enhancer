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
// In V_RenderView, "je" over building the scene when there is no valid frame. As "nop; jmp", with
// the same length and target, it always skips.
constexpr uintptr_t kSceneGate = 0x00433A59;
constexpr uint16_t kSceneBuild = 0x840F, kSceneReuse = 0xE990;
constexpr uintptr_t kSceneFrameTime = 0x0100E0E0;  // the scene's elapsed seconds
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
    const unsigned char valid[] = {0x83, 0x3D, 0x8C, 0xD1, 0x00, 0x01, 0x00}, target[] = {0xAD, 0x03, 0x00, 0x00};
    // "if (paused) elapsed = 0", just before the scene is drawn.
    const unsigned char elapsed[] = {0xC7, 0x05, 0xE0, 0xE0, 0x00, 0x01, 0, 0, 0, 0};
    uint16_t gate = *(const uint16_t*)kSceneGate;
    if (!Matches(base, kSceneGate - 7, valid, sizeof(valid)) || !Matches(base, kSceneGate + 2, target, sizeof(target)) ||
        !Matches(base, 0x00433F48, elapsed, sizeof(elapsed)) || (gate != kSceneBuild && gate != kSceneReuse)) {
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
    return ExeMatches() && RefDelta(delta);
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
        DWORD old;
        if (!VirtualProtect(jump, 2, PAGE_EXECUTE_READWRITE, &old)) {
            return;
        }
        jump[1] = 0x00;  // fall into "next eye" instead of leaving the loop
        VirtualProtect(jump, 2, old, &old);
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
    static bool queueWritable = false, sceneWritable = false;
    Patch<uint32_t>(kQueueClear + 2,
                    image == VrGameImage::FirstEye ? (uint32_t)(uintptr_t)&ignored : (uint32_t)kQueueLength,
                    queueWritable);
    bool second = image == VrGameImage::SecondEye;
    Patch<uint16_t>(kSceneGate, second ? kSceneReuse : kSceneBuild, sceneWritable);
    if (second && sceneWritable) {
        *(float*)kSceneFrameTime = 0.0f;
    }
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
