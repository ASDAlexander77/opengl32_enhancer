// The DLSS 5 transport (dlss5_ipc.h) end to end against dlss5_fake_host.exe: no GPU, no NGX.
// What it pins down is everything the proxy relies on to never hurt the game - a missing,
// failing, slow or dying host must each leave Submit() false (so the frame passes through
// untouched) within the timeout - plus that every plane and parameter really crosses the
// process boundary and the result really comes back.

#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <string>

#include "dlss5_ipc.h"

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static std::string FakeHostPath() {
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string s(path, n);
    return s.substr(0, s.find_last_of("\\/") + 1) + "dlss5_fake_host.exe";
}

static Dlss5HostState WaitForState(Dlss5Client& client, int timeoutMs) {
    DWORD start = GetTickCount();
    Dlss5HostState s;
    while ((s = client.State()) == kDlss5HostStarting && (int)(GetTickCount() - start) < timeoutMs) {
        Sleep(10);
    }
    return s;
}

static Dlss5Control Params(int model) {
    Dlss5Control p = {};
    p.intensity = 1.0f;
    p.model = model;
    return p;
}

// Fills a w x h frame with a per-pixel pattern and checks the fake host's function of it.
static bool RoundTrip(Dlss5Client& client, uint32_t w, uint32_t h, int model, unsigned timeoutMs) {
    unsigned char* color;
    float* depth;
    float* motion;
    if (!client.Prepare(w, h, &color, &depth, &motion)) {
        printf("  Prepare(%u, %u) failed\n", w, h);
        return false;
    }
    for (uint32_t i = 0; i < w * h; ++i) {
        color[4 * i + 0] = (unsigned char)(i * 7);
        color[4 * i + 1] = 0;
        color[4 * i + 2] = 0;
        color[4 * i + 3] = (unsigned char)(200 + (i % 50));
        depth[i] = (float)(i % 10) / 10.0f;
        motion[2 * i] = (float)(i % 5);
        motion[2 * i + 1] = (float)(i % 3);
    }
    if (!client.Submit(Params(model), timeoutMs)) {
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < w * h && ok; ++i) {
        unsigned char r = (unsigned char)(255 - (unsigned char)(i * 7));
        unsigned char g = (unsigned char)((float)(i % 10) / 10.0f * 255.0f + 0.5f);
        unsigned char b = (unsigned char)((i % 5) + 2 * (i % 3) + model);
        unsigned char a = (unsigned char)(200 + (i % 50));
        if (color[4 * i] != r || color[4 * i + 1] != g || color[4 * i + 2] != b ||
            color[4 * i + 3] != a) {
            printf("  pixel %u: got %u,%u,%u,%u want %u,%u,%u,%u\n", i, color[4 * i],
                   color[4 * i + 1], color[4 * i + 2], color[4 * i + 3], r, g, b, a);
            ok = false;
        }
    }
    return ok;
}

static void SetMode(const char* mode) {
    SetEnvironmentVariableA("DLSS5_FAKE_MODE", mode);
}

int main() {
    // A host that is not there: Launch says so, and nothing else works afterwards.
    {
        Dlss5Client client;
        CHECK(!client.Launch("Z:\\definitely\\not\\here\\dlss5_host.exe"));
        CHECK(client.State() == kDlss5HostFailed);
        CHECK(!client.Submit(Params(0), 100));
    }

    // The happy path, then a resize (a new data mapping generation), then back.
    {
        SetMode(nullptr);
        Dlss5Client client;
        CHECK(client.Launch(FakeHostPath().c_str()));
        CHECK(WaitForState(client, 5000) == kDlss5HostReady);
        CHECK(RoundTrip(client, 4, 3, 1, 2000));
        CHECK(RoundTrip(client, 4, 3, 2, 2000));    // twice at one size: same generation reused
        CHECK(RoundTrip(client, 17, 9, 0, 2000));   // resized
        CHECK(RoundTrip(client, 4, 3, 1, 2000));
    }

    // Submitting before the host is up must not block or claim a result.
    {
        SetMode(nullptr);
        Dlss5Client client;
        CHECK(client.Launch(FakeHostPath().c_str()));
        unsigned char* c;
        float* d;
        float* m;
        CHECK(client.Prepare(2, 2, &c, &d, &m));
        if (client.State() == kDlss5HostStarting) {
            DWORD t = GetTickCount();
            CHECK(!client.Submit(Params(0), 1000));
            CHECK(GetTickCount() - t < 100);
        }
        WaitForState(client, 5000);
    }

    // A host that fails init: the reason comes through, and the stage stays off.
    {
        SetMode("fail");
        Dlss5Client client;
        CHECK(client.Launch(FakeHostPath().c_str()));
        CHECK(WaitForState(client, 5000) == kDlss5HostFailed);
        CHECK(strstr(client.HostMessage(), "told to fail") != nullptr);
        CHECK(!RoundTrip(client, 4, 3, 0, 500));
    }

    // A slow host: the proxy gives up at the timeout, and the late answer to that abandoned
    // request must not be mistaken for the answer to the next one.
    {
        SetMode("slow");
        Dlss5Client client;
        CHECK(client.Launch(FakeHostPath().c_str()));
        CHECK(WaitForState(client, 5000) == kDlss5HostReady);
        DWORD t = GetTickCount();
        CHECK(!RoundTrip(client, 4, 3, 0, 50));
        CHECK(GetTickCount() - t < 250);
        // The host is still writing the abandoned request's result into the planes: the next
        // frame must be declined, not filled underneath it.
        unsigned char* c;
        float* d;
        float* m;
        CHECK(!client.Prepare(4, 3, &c, &d, &m));
        Sleep(600);
        CHECK(RoundTrip(client, 4, 3, 1, 2000));
    }

    // A host that dies mid-request: Submit returns at once rather than at the timeout, and the
    // client reports the host gone from then on.
    {
        SetMode("die");
        Dlss5Client client;
        CHECK(client.Launch(FakeHostPath().c_str()));
        CHECK(WaitForState(client, 5000) == kDlss5HostReady);
        DWORD t = GetTickCount();
        CHECK(!RoundTrip(client, 4, 3, 0, 5000));
        CHECK(GetTickCount() - t < 2000);
        CHECK(client.State() == kDlss5HostFailed);
    }

    if (g_failures) {
        printf("dlss5_ipc_test: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    printf("dlss5_ipc_test: all passed\n");
    return 0;
}
