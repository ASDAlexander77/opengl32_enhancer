// A stand-in for host/dlss5_host.exe with no GPU and no NGX, so dlss5_ipc_test can exercise the
// whole transport - launch, handshake, every plane in both directions, resize, timeouts, a host
// that fails or dies - on any machine. Built x86 like the proxy; the real host is x64, and the
// contract in dlss5_ipc.h is laid out to be identical in both.
//
// Its "network" is a fixed, checkable function of every input plane and parameter:
//   r = 255 - r                              (color made it across and back)
//   g = depth * 255                          (depth made it across)
//   b = round(motion.x + 2*motion.y + model) (motion and the parameters made it across)
//   a untouched
// The mode comes from DLSS5_FAKE_MODE in the environment the test launches it with:
//   (unset)  answer every request
//   fail     report Failed with a message and exit
//   slow     sleep 300 ms before each answer
//   die      exit on the first request without answering

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "dlss5_ipc.h"

static const char* g_mode = "";

static bool FakeProcess(void*, const Dlss5Control& req, unsigned char* color, const float* depth,
                        const float* motion) {
    if (!strcmp(g_mode, "die")) {
        ExitProcess(3);
    }
    if (!strcmp(g_mode, "slow")) {
        Sleep(300);
    }
    size_t n = (size_t)req.width * req.height;
    for (size_t i = 0; i < n; ++i) {
        color[4 * i + 0] = (unsigned char)(255 - color[4 * i + 0]);
        color[4 * i + 1] = (unsigned char)(depth[i] * 255.0f + 0.5f);
        // Rounded, not truncated: a still camera's motion is zero only to within float error,
        // and truncating -1e-6 would read as a whole pixel's difference.
        float b = motion[2 * i] + 2.0f * motion[2 * i + 1] + (float)req.model;
        color[4 * i + 2] = (unsigned char)(b < 0.0f ? 0.0f : b > 255.0f ? 255.0f : floorf(b + 0.5f));
    }
    return true;
}

int main(int argc, char** argv) {
    const char* env = getenv("DLSS5_FAKE_MODE");
    g_mode = env ? env : "";
    long pid = 0;
    for (int i = 1; i + 1 < argc; ++i) {
        if (!strcmp(argv[i], "--serve")) pid = strtol(argv[i + 1], nullptr, 10);
    }
    if (pid <= 0) {
        return 2;
    }
    bool fail = !strcmp(g_mode, "fail");
    return Dlss5ServeGame((uint32_t)pid, fail ? kDlss5HostFailed : kDlss5HostReady,
                          fail ? "fake host told to fail" : nullptr, FakeProcess, nullptr);
}
