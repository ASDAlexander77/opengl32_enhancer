#pragma once

#include <cstdint>

struct GlComputeApi;

// GL -> Direct3D 11 bridge for vr_mode.cpp: one D3D11 texture per eye that GL can blit into
// (WGL_NV_DX_interop2) and that is handed to SteamVR as a D3D11 texture.
//
// Why not submit GL textures directly? OpenVR accepts them, but does this same interop inside
// vrclient.dll, against the GL context that was current at the first Submit. Quake II engines
// destroy that context on a video mode change - Anachronox does it seconds after startup - and
// vrclient has no way to be told. Owning the bridge means it can be rebuilt when the context
// changes, and also keeps vrclient (whose OPENGL32.dll import resolves to this proxy) out of the
// game's GL entirely.
//
// Render thread only, with the game's GL context current.

// Creates the bridge, or rebuilds it if the GL context changed since. adapterLuid picks the GPU
// the headset is on (IVRSystem::GetOutputDevice); 0 = default adapter. Leaves GL's framebuffer
// and 2D texture bindings changed.
bool VrBridgeEnsure(const GlComputeApi& gl, uint64_t adapterLuid, int width, int height);

// GL may only touch the eye framebuffers between Lock and Unlock; D3D (so Submit) only outside.
bool VrBridgeLock();
bool VrBridgeUnlock();

unsigned int VrBridgeFramebuffer(int eye);
// ID3D11Texture2D*. Row 0 is the TOP of the image, so GL must blit upside down.
void* VrBridgeTexture(int eye);

// Reads one pixel back through D3D, i.e. what SteamVR would see. Stalls the GPU: diagnostics
// and tests only.
bool VrBridgeReadPixel(int eye, int x, int y, unsigned char rgba[4]);
