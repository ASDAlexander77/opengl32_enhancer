// See vr_bridge.h.
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>

#include "gl_loader.h"
#include "vr_bridge.h"

namespace {

constexpr unsigned int kGlTexture2D = 0x0DE1;
constexpr unsigned int kGlFramebuffer = 0x8D40;
constexpr unsigned int kGlColorAttachment0 = 0x8CE0;
constexpr unsigned int kGlFramebufferComplete = 0x8CD5;
// Not write-discard: the full VR view fills one eye per lock and must keep the other.
constexpr unsigned int kAccessReadWrite = 0x0001;

typedef HANDLE(WINAPI* PfnOpenDevice)(void* dxDevice);
typedef HANDLE(WINAPI* PfnRegisterObject)(HANDLE device, void* dxObject, unsigned int name,
                                          unsigned int type, unsigned int access);
typedef BOOL(WINAPI* PfnLockObjects)(HANDLE device, int count, HANDLE* objects);

struct Interop {
    PfnOpenDevice openDevice = nullptr;
    PfnRegisterObject registerObject = nullptr;
    PfnLockObjects lock = nullptr;
    PfnLockObjects unlock = nullptr;
};

struct Bridge {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11Texture2D* tex[2] = {};
    HANDLE interopDevice = nullptr;
    HANDLE interopTex[2] = {};
    unsigned int glTex[2] = {};
    unsigned int fbo[2] = {};
    int width = 0;
    int height = 0;
    unsigned int generation = 0;
    bool ready = false;
};

Interop g_api;
Bridge g_bridge;
bool g_attempted = false;  // one attempt per GL context: a failure is not retried every frame

bool ResolveInterop() {
    // The system DLL by full path: by plain name this would find the proxy itself.
    char path[MAX_PATH + 16];
    UINT len = GetSystemDirectoryA(path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return false;
    }
    strcat_s(path, "\\opengl32.dll");
    HMODULE real = LoadLibraryA(path);
    typedef PROC(WINAPI * PfnGetProc)(const char*);
    PfnGetProc getProc = real ? (PfnGetProc)GetProcAddress(real, "wglGetProcAddress") : nullptr;
    if (getProc == nullptr) {
        return false;
    }
    g_api.openDevice = (PfnOpenDevice)getProc("wglDXOpenDeviceNV");
    g_api.registerObject = (PfnRegisterObject)getProc("wglDXRegisterObjectNV");
    g_api.lock = (PfnLockObjects)getProc("wglDXLockObjectsNV");
    g_api.unlock = (PfnLockObjects)getProc("wglDXUnlockObjectsNV");
    return g_api.openDevice && g_api.registerObject && g_api.lock && g_api.unlock;
}

IDXGIAdapter* FindAdapter(uint64_t luid) {
    if (luid == 0) {
        return nullptr;
    }
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) {
        return nullptr;
    }
    IDXGIAdapter* found = nullptr;
    IDXGIAdapter* adapter = nullptr;
    for (UINT i = 0; found == nullptr && factory->EnumAdapters(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC desc;
        if (SUCCEEDED(adapter->GetDesc(&desc)) &&
            memcmp(&desc.AdapterLuid, &luid, sizeof(luid)) == 0) {
            found = adapter;
        } else {
            adapter->Release();
        }
    }
    factory->Release();
    return found;
}

// Drops the D3D side only. The GL names and interop handles died with their context, and closing
// them from a different one is undefined.
void DropBridge() {
    for (ID3D11Texture2D* tex : g_bridge.tex) {
        if (tex != nullptr) tex->Release();
    }
    if (g_bridge.context != nullptr) g_bridge.context->Release();
    if (g_bridge.device != nullptr) g_bridge.device->Release();
    g_bridge = Bridge();
}

bool Fail(const char* what, unsigned long code) {
    printf("[opengl32_enh_cpp] vr: bridge: %s failed (0x%lx)\n", what, code);
    return false;
}

bool CreateBridge(const GlComputeApi& gl, uint64_t luid, int width, int height) {
    if (!ResolveInterop()) {
        return Fail("resolving WGL_NV_DX_interop2 (driver without it?)", 0);
    }
    IDXGIAdapter* adapter = FindAdapter(luid);
    HRESULT hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
                                   nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_bridge.device,
                                   nullptr, &g_bridge.context);
    if (adapter != nullptr) adapter->Release();
    if (FAILED(hr)) {
        return Fail("D3D11CreateDevice", (unsigned long)hr);
    }
    g_bridge.interopDevice = g_api.openDevice(g_bridge.device);
    if (g_bridge.interopDevice == nullptr) {
        return Fail("wglDXOpenDeviceNV", GetLastError());
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = (UINT)width;
    desc.Height = (UINT)height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    gl.glGenTextures(2, g_bridge.glTex);
    gl.glGenFramebuffers(2, g_bridge.fbo);
    for (int eye = 0; eye < 2; ++eye) {
        hr = g_bridge.device->CreateTexture2D(&desc, nullptr, &g_bridge.tex[eye]);
        if (FAILED(hr)) {
            return Fail("CreateTexture2D", (unsigned long)hr);
        }
        g_bridge.interopTex[eye] = g_api.registerObject(g_bridge.interopDevice, g_bridge.tex[eye],
                                                        g_bridge.glTex[eye], kGlTexture2D,
                                                        kAccessReadWrite);
        if (g_bridge.interopTex[eye] == nullptr) {
            return Fail("wglDXRegisterObjectNV", GetLastError());
        }
    }
    if (!g_api.lock(g_bridge.interopDevice, 2, g_bridge.interopTex)) {
        return Fail("wglDXLockObjectsNV", GetLastError());
    }
    bool complete = true;
    for (int eye = 0; eye < 2; ++eye) {
        gl.glBindFramebuffer(kGlFramebuffer, g_bridge.fbo[eye]);
        gl.glFramebufferTexture2D(kGlFramebuffer, kGlColorAttachment0, kGlTexture2D,
                                  g_bridge.glTex[eye], 0);
        complete = complete && gl.glCheckFramebufferStatus(kGlFramebuffer) == kGlFramebufferComplete;
    }
    g_api.unlock(g_bridge.interopDevice, 2, g_bridge.interopTex);
    if (!complete) {
        return Fail("eye framebuffer", 0);
    }
    g_bridge.width = width;
    g_bridge.height = height;
    return true;
}

}  // namespace

bool VrBridgeEnsure(const GlComputeApi& gl, uint64_t adapterLuid, int width, int height) {
    unsigned int generation = GetGlContextGeneration();
    if (g_attempted && g_bridge.generation == generation) {
        return g_bridge.ready;
    }
    DropBridge();
    bool ok = CreateBridge(gl, adapterLuid, width, height);
    if (!ok) {
        DropBridge();
    }
    g_attempted = true;
    g_bridge.generation = generation;
    g_bridge.ready = ok;
    if (ok) {
        printf("[opengl32_enh_cpp] vr: bridge: GL -> D3D11 ready, %dx%d per eye (GL context #%u)\n",
               width, height, generation);
    }
    return ok;
}

bool VrBridgeLock() {
    return g_bridge.ready && g_api.lock(g_bridge.interopDevice, 2, g_bridge.interopTex) != FALSE;
}

bool VrBridgeUnlock() {
    return g_bridge.ready && g_api.unlock(g_bridge.interopDevice, 2, g_bridge.interopTex) != FALSE;
}

unsigned int VrBridgeFramebuffer(int eye) { return g_bridge.fbo[eye]; }

void* VrBridgeTexture(int eye) { return g_bridge.tex[eye]; }

bool VrBridgeReadPixel(int eye, int x, int y, unsigned char rgba[4]) {
    if (!g_bridge.ready || x < 0 || y < 0 || x >= g_bridge.width || y >= g_bridge.height) {
        return false;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_bridge.device->CreateTexture2D(&desc, nullptr, &staging))) {
        return false;
    }
    D3D11_BOX box = {(UINT)x, (UINT)y, 0, (UINT)x + 1, (UINT)y + 1, 1};
    g_bridge.context->CopySubresourceRegion(staging, 0, 0, 0, 0, g_bridge.tex[eye], 0, &box);
    D3D11_MAPPED_SUBRESOURCE map = {};
    bool ok = SUCCEEDED(g_bridge.context->Map(staging, 0, D3D11_MAP_READ, 0, &map));
    if (ok) {
        memcpy(rgba, map.pData, 4);
        g_bridge.context->Unmap(staging, 0);
    }
    staging->Release();
    return ok;
}
