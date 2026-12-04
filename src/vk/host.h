#ifndef CTUI_HOST_H
#define CTUI_HOST_H

/* A ctui app in a window of its own (VK_DESIGN.md layer 3): a Wayland
 * window (src/wl/wl.h; on Windows a Win32 one, src/win/win32.h, behind
 * the same calls), a device presenting to it and src/vk/ painting the
 * frames (present.h: one CTUI_VK_GPU, one CTUI_VK_WIN). ctui_app_run() runs
 * as on a terminal: the window is its input source (keys, the mouse, resizes,
 * the close button ending the loop, or the app deciding:
 * ctui_host_ask_close()), and each frame drawn is presented once the
 * loop is about to wait -- only when something changed, so an idle app presents
 * nothing.
 *
 * There's no terminal: ctui_init() isn't called (the app sets the tier:
 * CTUI_GFX_KITTY, kitty's image calls going to the GPU through the graphics
 * sink the host sets, ctui_vk_gfx_sink()), and
 * stdout points at /dev/null while the host is open, so nothing an app
 * or ctui writes for a terminal (mouse modes, a window title) reaches the
 * shell it was started from.
 *
 * Promoted from ctui-mus, its first user, when ctui-wm's panel host
 * wanted the same present path for many surfaces (present.h). */

#include "ctui.h"
#include "vk.h" /* CTUI_VK_GLYPH_FN */

#include <stddef.h>
#include <stdint.h>

typedef struct CTUI_HOST CTUI_HOST;

/* the window w x h logical pixels, the device, the painter: *rows / *cols
 * the grid, for ctui_screen_create() and ctui_app_init(). NULL when any
 * of it can't be had (why in err). Logs through ctui's log, which must be
 * open (ctui_log_init()) */
CTUI_HOST *ctui_host_open(const char *title, const char *app_id, int w, int h,
                          int *rows, int *cols, char *err, size_t n);

/* screen's frames to the window and the window's input to
 * ctui_input_loop(), before ctui_app_run() */
void ctui_host_attach(CTUI_HOST *host, CTUI_SCREEN *screen);

/* CTUI_COLOR_DEFAULT's colours (0xRRGGBB), a terminal's own otherwise */
void ctui_host_set_default(CTUI_HOST *host, uint32_t fg, uint32_t bg);

/* the provider of the glyphs the window's font lacks (vk.h's
 * ctui_vk_set_glyph_fn(): a host with a font library of its own; NULL
 * none, a box drawn). Before ctui_host_attach() */
void ctui_host_set_glyph_fn(CTUI_HOST *host, CTUI_VK_GLYPH_FN fn, void *ctx);

/* the 16 colours CTUI_COLOR_* indexes take (0xRRGGBB, as a terminal's
 * palette: ctui_vk_set_palette()), xterm's otherwise */
void ctui_host_set_palette(CTUI_HOST *host, const uint32_t pal[16]);

void ctui_host_title(CTUI_HOST *host, const char *title);

/* ask 1: the window's close is the app's to decide -- a CTUI_CLOSE_EVENT
 * instead of the loop ending (the app quits, or asks first); 0 (the
 * default): the close ends the loop */
void ctui_host_ask_close(CTUI_HOST *host, int ask);

/* --- a frame of the app's own --- */

/* the app draws the window's frame (asked before ctui_host_attach(), so
 * the compositor's never shows). ctui does only what the app can't: the
 * window's edges resize it (CTUI_HOST_EDGE logical px over the app's
 * outermost pixels, their pointer shapes), a left press on a cell
 * caption() says is the title bar's moves it, and a second within 400 ms
 * maximizes or restores it -- none of those reaching the app. Its
 * buttons are the app's: ctui_host_minimize(), _maximize(), its own quit.
 * The app hears CTUI_FOCUS_EVENTs (a frame dims when its window isn't
 * active) and a resize as the window's states change its size. caption
 * NULL: the compositor's frame again */
#define CTUI_HOST_EDGE 4
typedef int (*CTUI_HOST_CAPTION)(void *ctx, int row, int col);
void ctui_host_frame(CTUI_HOST *host, CTUI_HOST_CAPTION caption, void *ctx);
/* 1 while the frame is the app's to draw: asked for, the compositor
 * agreeing (or without a say), and the window not fullscreen */
int ctui_host_own_frame(const CTUI_HOST *host);
/* the window's states as last configured: square corners when maximized
 * or tiled, no frame when fullscreen, dimmed when not activated */
enum {
  CTUI_HOST_MAXIMIZED = 1,
  CTUI_HOST_FULLSCREEN = 2,
  CTUI_HOST_ACTIVATED = 4,
  CTUI_HOST_TILED = 8,
};
unsigned ctui_host_states(const CTUI_HOST *host);
void ctui_host_minimize(CTUI_HOST *host);
void ctui_host_maximize(CTUI_HOST *host, int on);

/* after ctui_app_run(): the input and sinks given back, the device and
 * the window closed, stdout as it was */
void ctui_host_close(CTUI_HOST *host);

#endif
