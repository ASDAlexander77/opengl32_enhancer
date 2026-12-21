// See dlss5_ipc.h. Arch-neutral: the 32-bit proxy links the client half, the x64 host and the
// 32-bit test fake host link the server half.

#include "dlss5_ipc.h"

#include <windows.h>
#include <stdio.h>
#include <string.h>

void Dlss5ControlName(uint32_t pid, char* out, int outSize) {
    snprintf(out, outSize, "Local\\opengl32_enh_dlss5_%u_ctl", pid);
}
void Dlss5DataName(uint32_t pid, uint32_t generation, char* out, int outSize) {
    snprintf(out, outSize, "Local\\opengl32_enh_dlss5_%u_data_%u", pid, generation);
}
void Dlss5RequestEventName(uint32_t pid, char* out, int outSize) {
    snprintf(out, outSize, "Local\\opengl32_enh_dlss5_%u_req", pid);
}
void Dlss5DoneEventName(uint32_t pid, char* out, int outSize) {
    snprintf(out, outSize, "Local\\opengl32_enh_dlss5_%u_done", pid);
}

// ---- Client ---------------------------------------------------------------------------------

bool Dlss5Client::Launch(const char* hostExePath) {
    Shutdown();
    pid_ = GetCurrentProcessId();
    char name[128];

    Dlss5ControlName(pid_, name, sizeof(name));
    controlMapping_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                         sizeof(Dlss5Control), name);
    if (!controlMapping_) {
        printf("[opengl32_enh_cpp] dlss5: cannot create %s (error %lu)\n", name, GetLastError());
        Shutdown();
        return false;
    }
    control_ = (Dlss5Control*)MapViewOfFile(controlMapping_, FILE_MAP_ALL_ACCESS, 0, 0,
                                            sizeof(Dlss5Control));
    if (!control_) {
        Shutdown();
        return false;
    }
    memset((void*)control_, 0, sizeof(Dlss5Control));
    control_->magic = kDlss5Magic;
    control_->version = kDlss5Version;
    control_->hostState = kDlss5HostStarting;

    Dlss5RequestEventName(pid_, name, sizeof(name));
    requestEvent_ = CreateEventA(nullptr, FALSE, FALSE, name);
    Dlss5DoneEventName(pid_, name, sizeof(name));
    doneEvent_ = CreateEventA(nullptr, FALSE, FALSE, name);
    if (!requestEvent_ || !doneEvent_) {
        Shutdown();
        return false;
    }

    char commandLine[MAX_PATH + 64];
    snprintf(commandLine, sizeof(commandLine), "\"%s\" --serve %u", hostExePath, pid_);
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    // CREATE_NO_WINDOW: the host is a console program, and a console flashing up over a
    // fullscreen game is the last thing anyone wants. Its output goes to its own log file.
    if (!CreateProcessA(nullptr, commandLine, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        printf("[opengl32_enh_cpp] dlss5: cannot start '%s' (error %lu) - the stage stays off\n",
               hostExePath, GetLastError());
        Shutdown();
        return false;
    }
    CloseHandle(pi.hThread);
    hostProcess_ = pi.hProcess;
    return true;
}

Dlss5HostState Dlss5Client::State() {
    if (!control_) {
        return kDlss5HostFailed;
    }
    Dlss5HostState s = (Dlss5HostState)control_->hostState;
    if (s != kDlss5HostFailed && hostProcess_ &&
        WaitForSingleObject(hostProcess_, 0) == WAIT_OBJECT_0) {
        // Died without saying so (crash, killed). Record it, so later calls agree.
        if (!control_->hostMessage[0]) {
            snprintf(control_->hostMessage, sizeof(control_->hostMessage),
                     "the host process exited");
        }
        control_->hostState = kDlss5HostFailed;
        s = kDlss5HostFailed;
    }
    return s;
}

const char* Dlss5Client::HostMessage() const {
    return control_ ? control_->hostMessage : "not launched";
}

bool Dlss5Client::Prepare(uint32_t width, uint32_t height, unsigned char** color, float** depth,
                          float** motion) {
    if (!control_ || width == 0 || height == 0) {
        return false;
    }
    // A request this side already gave up on (Submit timed out) may still be in the host's
    // hands, and the host writes its result into these very planes when it gets there. Filling
    // them now would race that write, so this frame is declined instead - the caller passes it
    // through - until the host catches up. Never waits.
    MemoryBarrier();
    if (control_->completedSeq != control_->requestSeq) {
        return false;
    }
    if (!data_ || width != dataWidth_ || height != dataHeight_) {
        if (data_) {
            UnmapViewOfFile(data_);
            data_ = nullptr;
        }
        if (dataMapping_) {
            CloseHandle(dataMapping_);
            dataMapping_ = nullptr;
        }
        uint32_t generation = control_->dataGeneration + 1;
        uint64_t bytes = Dlss5DataBytes(width, height);
        char name[128];
        Dlss5DataName(pid_, generation, name, sizeof(name));
        dataMapping_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                          (DWORD)(bytes >> 32), (DWORD)bytes, name);
        if (!dataMapping_) {
            return false;
        }
        data_ = (unsigned char*)MapViewOfFile(dataMapping_, FILE_MAP_ALL_ACCESS, 0, 0,
                                              (SIZE_T)bytes);
        if (!data_) {
            CloseHandle(dataMapping_);
            dataMapping_ = nullptr;
            return false;
        }
        dataWidth_ = width;
        dataHeight_ = height;
        // Published last: the host only reads width/height alongside a request, and it opens
        // the generation it is told about, which now exists.
        control_->dataGeneration = generation;
    }
    *color = data_ + Dlss5ColorOffset(width, height);
    *depth = (float*)(data_ + Dlss5DepthOffset(width, height));
    *motion = (float*)(data_ + Dlss5MotionOffset(width, height));
    return true;
}

bool Dlss5Client::Submit(const Dlss5Control& params, unsigned timeoutMs) {
    if (!control_ || !data_ || State() != kDlss5HostReady) {
        return false;
    }
    control_->width = dataWidth_;
    control_->height = dataHeight_;
    control_->jitterX = params.jitterX;
    control_->jitterY = params.jitterY;
    control_->reset = params.reset;
    control_->intensity = params.intensity;
    control_->toneStrength = params.toneStrength;
    control_->structureStrength = params.structureStrength;
    control_->model = params.model;
    control_->useAutoMask = params.useAutoMask;
    control_->skinStructureStrength = params.skinStructureStrength;
    control_->lastResult = 0;
    uint32_t seq = control_->requestSeq + 1;
    MemoryBarrier();
    control_->requestSeq = seq;
    SetEvent(requestEvent_);

    // A done event for an earlier, abandoned request can still be pending: drain those until
    // this one's answer arrives or the time runs out.
    DWORD start = GetTickCount();
    for (;;) {
        DWORD elapsed = GetTickCount() - start;
        if (elapsed >= timeoutMs) {
            return false;
        }
        HANDLE waits[2] = {doneEvent_, hostProcess_};
        DWORD r = WaitForMultipleObjects(hostProcess_ ? 2 : 1, waits, FALSE, timeoutMs - elapsed);
        if (r != WAIT_OBJECT_0) {
            return false;  // timeout, or the host died - State() reports the latter next call
        }
        MemoryBarrier();
        if (control_->completedSeq == seq) {
            return control_->lastResult != 0;
        }
    }
}

void Dlss5Client::Shutdown() {
    if (hostProcess_) {
        // The host also exits on its own when this process does; this is for a proxy that is
        // shutting the stage down while the game keeps running.
        TerminateProcess(hostProcess_, 0);
        CloseHandle(hostProcess_);
        hostProcess_ = nullptr;
    }
    if (data_) {
        UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    if (dataMapping_) {
        CloseHandle(dataMapping_);
        dataMapping_ = nullptr;
    }
    if (control_) {
        UnmapViewOfFile((void*)control_);
        control_ = nullptr;
    }
    if (controlMapping_) {
        CloseHandle(controlMapping_);
        controlMapping_ = nullptr;
    }
    if (requestEvent_) {
        CloseHandle(requestEvent_);
        requestEvent_ = nullptr;
    }
    if (doneEvent_) {
        CloseHandle(doneEvent_);
        doneEvent_ = nullptr;
    }
    dataWidth_ = dataHeight_ = 0;
}

// ---- Server -----------------------------------------------------------------------------------

int Dlss5ServeGame(uint32_t gamePid, Dlss5HostState initialState, const char* failMessage,
                   Dlss5ProcessFn process, void* user) {
    char name[128];
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, gamePid);
    if (!game) {
        fprintf(stderr, "dlss5 host: game process %u is not running\n", gamePid);
        return 2;
    }
    Dlss5ControlName(gamePid, name, sizeof(name));
    HANDLE controlMapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
    Dlss5Control* control = controlMapping
        ? (Dlss5Control*)MapViewOfFile(controlMapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Dlss5Control))
        : nullptr;
    if (!control || control->magic != kDlss5Magic || control->version != kDlss5Version) {
        fprintf(stderr, "dlss5 host: no compatible control block %s\n", name);
        return 2;
    }
    Dlss5RequestEventName(gamePid, name, sizeof(name));
    HANDLE requestEvent = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
    Dlss5DoneEventName(gamePid, name, sizeof(name));
    HANDLE doneEvent = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name);
    if (!requestEvent || !doneEvent) {
        fprintf(stderr, "dlss5 host: missing events for game %u\n", gamePid);
        return 2;
    }

    if (initialState != kDlss5HostReady) {
        snprintf(control->hostMessage, sizeof(control->hostMessage), "%s",
                 failMessage ? failMessage : "host failed to initialize");
        MemoryBarrier();
        control->hostState = kDlss5HostFailed;
        return 1;
    }
    control->hostMessage[0] = '\0';
    MemoryBarrier();
    control->hostState = kDlss5HostReady;

    HANDLE dataMapping = nullptr;
    unsigned char* data = nullptr;
    uint32_t openGeneration = 0;
    uint64_t openBytes = 0;
    for (;;) {
        HANDLE waits[2] = {requestEvent, game};
        DWORD r = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (r != WAIT_OBJECT_0) {
            break;  // the game exited
        }
        MemoryBarrier();
        uint32_t seq = control->requestSeq;
        uint32_t w = control->width, h = control->height;
        uint32_t generation = control->dataGeneration;
        bool ok = false;
        if (generation != openGeneration || Dlss5DataBytes(w, h) != openBytes) {
            if (data) {
                UnmapViewOfFile(data);
                data = nullptr;
            }
            if (dataMapping) {
                CloseHandle(dataMapping);
                dataMapping = nullptr;
            }
            Dlss5DataName(gamePid, generation, name, sizeof(name));
            dataMapping = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
            openBytes = Dlss5DataBytes(w, h);
            data = dataMapping ? (unsigned char*)MapViewOfFile(dataMapping, FILE_MAP_ALL_ACCESS, 0,
                                                               0, (SIZE_T)openBytes)
                               : nullptr;
            openGeneration = data ? generation : 0;
        }
        if (data) {
            Dlss5Control snapshot = *control;
            ok = process(user, snapshot, data + Dlss5ColorOffset(w, h),
                         (const float*)(data + Dlss5DepthOffset(w, h)),
                         (const float*)(data + Dlss5MotionOffset(w, h)));
        }
        control->lastResult = ok ? 1 : 0;
        MemoryBarrier();
        control->completedSeq = seq;
        SetEvent(doneEvent);
    }
    if (data) {
        UnmapViewOfFile(data);
    }
    if (dataMapping) {
        CloseHandle(dataMapping);
    }
    return 0;
}
