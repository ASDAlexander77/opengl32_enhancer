#pragma once

// VR prototype: plays the game in a SteamVR headset (e.g. a Meta Quest 3 over Steam Link,
// Air Link or Virtual Desktop - the streaming is SteamVR's business, not ours).
//
// What it does, all from the wglSwapBuffers hook, after the effect chain has produced the
// finished frame:
//   - Display: copies the back buffer into an eye-sized texture, placed at the angular size the
//     game's own glFrustum covers (so 1 degree in the game is 1 degree in the headset), and
//     submits the SAME image to both eyes. Mono: it reads as a flat view at infinity. The
//     desktop window keeps getting the frame too.
//   - Head look (vrHeadLook, off by default): the headset's yaw/pitch change since the last frame is fed to the game as mouse
//     movement, so the game's own camera, aim and cursor follow the head without touching the
//     engine. Latency is one game frame plus whatever the game's mouse handling adds.
//   - Controllers (SteamVR legacy input): left stick -> W/A/S/D, right stick -> smooth turn
//     and, unless head look is on, look up/down,
//     right trigger -> left click, right grip -> right click, A -> Space, B -> Escape,
//     X -> Enter, Y -> Tab, left trigger -> E, left grip -> Shift.
//
// Gated on config.vr. openvr_api.dll is delay-loaded and only touched once vr=1, so with VR off
// the proxy never needs it. Any initialisation failure is logged once and VR stays off for the
// rest of the session.
void VrPresentFrame(void* hdc);
