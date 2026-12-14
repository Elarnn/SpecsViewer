// fps_etw.h
// Frame rate of any running game, without hooking it.
//
// Like PresentMon / Xbox Game Bar: a real-time ETW session listens to the
// Present events Windows itself emits (DXGI, D3D9 and the kernel graphics
// driver, which also covers OpenGL and Vulkan) and counts them per process.
// Nothing is injected into the game, so anti-cheat systems do not mind.
// Needs administrator rights (full-mode); in user-mode fps_start fails.
#pragma once
#include <windows.h>

/* Start / stop listening (cheap to call again). fps_start returns 1 if the
   session runs. */
int  fps_start(void);
void fps_stop(void);
int  fps_running(void);

/* Frame rate of a process over the last second. Returns 1 and fills *fps
   (frames per second) and *frame_ms (average frame time) if it presented
   frames recently, 0 otherwise. */
int  fps_read(DWORD pid, double *fps, double *frame_ms);
