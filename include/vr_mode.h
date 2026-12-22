#pragma once

// VR prototype: plays the game in a SteamVR headset (e.g. a Meta Quest 3 over Steam Link,
// Air Link or Virtual Desktop - the streaming is SteamVR's business, not ours).
//
// What it does, all from the wglSwapBuffers hook, after the effect chain has produced the
// finished frame:
//   - Full view (vrFullView, the default, for a game vr_game.h knows): the game itself draws the
//     world once per eye. The hooks below replace its projection with the lens's, put the head's
//     position in front of its camera, and draw the HUD, menus and small 3D views on a panel in
//     the scene that lines up with the game's own idea of its view. Looking around does not turn
//     the game's camera. The effect chain runs per eye.
//   - Screen (otherwise): copies the back buffer onto a flat screen fixed in the room (a SteamVR overlay),
//     placed ahead of the viewer when the headset is put on and on a right stick click. Behind
//     it is black. The desktop window keeps getting the frame too.
//   - Head look (vrFullView=0 and vrHeadLook=1): instead of the screen, the picture is attached to
//     the head at the angular size the game's own glFrustum covers, and head rotation is fed to
//     the game as mouse movement, so its camera, aim and cursor follow without engine changes.
//   - Controllers (SteamVR legacy input): left stick -> W/A/S/D, right stick -> smooth turn
//     and, with the fixed screen only, look up/down,
//     right controller rotation -> cursor, right trigger -> left click, right grip -> right click, A -> Space, B -> Escape,
//     X -> Enter, Y -> Tab, left trigger -> E, left grip -> Shift.
//
// Gated on config.vr. openvr_api.dll is delay-loaded and only touched once vr=1, so with VR off
// the proxy never needs it. Any initialisation failure is logged once and VR stays off for the
// rest of the session.
void VrPresentFrame(void* hdc);

// Full view hooks, called from the generated wrapper. All no-ops unless an image of it is being
// drawn. The Override functions run before the real call and may multiply onto the projection.
void VrNoteDrawBuffer(unsigned int mode);  // before TranslateGameColorBuffer
void VrNoteViewport(int x, int y, int width, int height);  // the game's own, before scaling
void VrOverrideRect(int& x, int& y, int& width, int& height);  // glViewport, glScissor
void VrOverrideFrustum(double& left, double& right, double& bottom, double& top, double zNear);
void VrOverrideOrtho();
void VrAfterLoadIdentity();
void VrBeforeEffects();  // before ApplySelectedEffect, which then also fills the eye's texture
bool VrHoldSwap();       // true: skip the real SwapBuffers, the frame's other eye is to come
void VrBeginFrame();     // once the next image's render target is bound
