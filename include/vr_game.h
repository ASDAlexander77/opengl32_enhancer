#pragma once

// Anachronox-specific half of the full VR view (vr_mode.cpp).
//
// Quake II can draw each frame once per eye (cl_stereo) and Anachronox still has that loop, but
// leaves it after the first eye. These switch it on in the running process - never on disk - by
// changing one jump, one address and a few variables, after checking that the code around each is the build
// they were read from (anox.exe 1.02 build 46 and its ref_gl.dll).
//
// With it on, the game ends every eye with its own SwapBuffers, and announces the eye with
// glDrawBuffer(GL_BACK_LEFT / GL_BACK_RIGHT) at its start.

// True if this process is that build.
bool VrGameSupported();
// Call every frame: a video mode change makes the game reset part of it.
void VrGameEnableStereo();
// The game queues its 2D interface once per frame and empties the queue when drawing it, which
// would leave the second eye without. Call at the start of each eye's image: true keeps the queue
// after this one is drawn.
void VrGameKeepInterface(bool keep);
// Moves the game's cursor, in its 640x480 screen units, without the mouse movement that would
// also turn the camera.
void VrGameMoveCursor(float dx, float dy);
// The renderer drops what is outside the game's own, much narrower view. Call once per 3D view,
// after the renderer has set that up and before it draws - its glFrustum call is both.
void VrGameDisableCulling();
