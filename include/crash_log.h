#pragma once

// Records a crash of the game in opengl32_enhancer.log, and writes opengl32_enhancer_crash.dmp
// beside it.
//
// The log otherwise just stops, which says nothing about why, and the dump Windows keeps of a
// crashed game (%LOCALAPPDATA%\CrashDumps) leaves out the heap - where the data a game crashes on
// lives. This one adds the memory the crashing code was pointing at. Nothing is caught or
// hidden: the crash then proceeds exactly as it would have.
void InstallCrashLog();
