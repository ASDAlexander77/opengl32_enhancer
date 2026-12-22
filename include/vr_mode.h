#pragma once

// VR prototype: plays the game in a SteamVR headset (e.g. a Meta Quest 3 over Steam Link,
// Air Link or Virtual Desktop - the streaming is SteamVR's business, not ours).
//
// What it does, all from the wglSwapBuffers hook, after the effect chain has produced the
// finished frame:
//   - Display: copies the back buffer onto a flat screen fixed in the room (a SteamVR overlay),
//     placed ahead of the viewer when the headset is put on and on a right stick click. Behind
//     it is black. The desktop window keeps getting the frame too.
//   - Head look (vrHeadLook=1, off by default): instead of the screen, the picture is attached to
//     the head at the angular size the game's own glFrustum covers, and head rotation is fed to
//     the game as mouse movement, so its camera, aim and cursor follow without engine changes.
//   - Controllers (SteamVR legacy input): left stick -> W/A/S/D, right stick -> smooth turn
//     and, unless head look is on, look up/down,
//     right trigger -> left click, right grip -> right click, A -> Space, B -> Escape,
//     X -> Enter, Y -> Tab, left trigger -> E, left grip -> Shift.
//
// Gated on config.vr. openvr_api.dll is delay-loaded and only touched once vr=1, so with VR off
// the proxy never needs it. Any initialisation failure is logged once and VR stays off for the
// rest of the session.
void VrPresentFrame(void* hdc);
