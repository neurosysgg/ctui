#ifndef CTUI_WIN32_H
#define CTUI_WIN32_H

/* A window of an app's own on Windows (VK_DESIGN.md layer 3's, as src/wl
 * is on Linux): win32.c gives the calls of wl.h that src/vk/host.c and
 * present.c make -- one window alone, its connection's calls standing for
 * it -- over a Win32 window, so those two take either. Input comes as
 * ctui's events as wl.c makes them, a terminal's legacy bytes' way: keys
 * through Windows' own translation (WM_CHAR: the layout, dead keys, AltGr;
 * ctrl+letter its control byte, Backspace 0x7f, shift+Tab BACKTAB, base
 * the US place by scancode), repeats as presses, the pointer as mouse
 * events on the cells under it. Scale per monitor (the process made
 * per-monitor DPI aware at the first open). A frame of the app's own
 * (ctui_wl_decorate()): Windows' frame gone (WM_NCCALCSIZE), its edges
 * resizing (WM_NCHITTEST), a move Windows' own (snapping kept), its
 * shadow and its minimize / maximize animations kept.
 *
 * What wl.c has and this hasn't: several surfaces on one connection,
 * layers, the display's timing, frame callbacks (FIFO paces the present:
 * ctui_wl_frame_waiting() is always 0), the raw keys, drag and drop. While
 * Windows moves or resizes the window (its own loop), the app's loop
 * waits: the frame follows when the pointer's let go. */

#include "wl/wl.h"

#include <stdint.h>

/* the window's HWND and the program's HINSTANCE, for a Vulkan surface */
void *ctui_win32_hwnd(CTUI_WL *wl);
void *ctui_win32_instance(void);

/* a waitable timer (src/vk/host.c's wake: a frame due, a kick), its
 * HANDLE's value as an input source's fd; signalled at due (CLOCK_MONOTONIC
 * ns; the past: at once) until the wait that sees it. 0 disarms it, as a
 * timerfd's does */
intptr_t ctui_win32_timer_new(void);
void ctui_win32_timer_at(intptr_t t, uint64_t due_ns);
void ctui_win32_timer_free(intptr_t t);

#endif
