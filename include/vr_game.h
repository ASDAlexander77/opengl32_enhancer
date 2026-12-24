#pragma once

// Anachronox-specific half of the full VR view (vr_mode.cpp).
//
// Quake II can draw each frame once per eye (cl_stereo) and Anachronox still has that loop, but
// leaves it after the first eye. These switch it on in the running process - never on disk - by
// changing a jump, a call, one address and a few variables, after checking that the code around
// each is the build they were read from (anox.exe 1.02 build 46, its ref_gl.dll and anoxgfx.dll).
//
// With it on, the game ends every eye with its own SwapBuffers, and announces the eye with
// glDrawBuffer(GL_BACK_LEFT / GL_BACK_RIGHT) at its start.

// True if this process is that build.
bool VrGameSupported();
// Call every frame: a video mode change makes the game reset part of it.
void VrGameEnableStereo();
// Which image the game is starting: the first eye's of a frame, the second's, or neither.
enum class VrGameImage { Single, FirstEye, SecondEye };
// Call at the start of every image. Preparing one is not repeatable in this game, so:
//   - its 2D interface queue, emptied when drawn, is kept until the second eye has drawn it too;
//   - the second eye redraws the first one's scene exactly as the game does while paused, with its
//     clock stopped for as long as the world is drawn. Otherwise characters' animation and effects
//     advance twice per frame, and the renderer, stepping particles again over a scene it was
//     not told is a repeat, crashed in anoxgfx.dll (NP_Script_Iterate).
void VrGameBeginImage(VrGameImage image);
// Moves the game's cursor, in its 640x480 screen units, without the mouse movement that would
// also turn the camera.
void VrGameMoveCursor(float dx, float dy);
// The renderer drops what is outside the game's own, much narrower view. Call once per 3D view,
// after the renderer has set that up and before it draws - its glFrustum call is both.
void VrGameDisableCulling();
