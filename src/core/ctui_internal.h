#ifndef CTUI_INTERNAL_H
#define CTUI_INTERNAL_H

/* private state shared between core translation units. Never included by
 * ctui.h -- nothing outside src/core/ should see this. */

#include "app.h"

#include <signal.h>
#include <stddef.h>

/* set (async-signal-safe: just a flag) by handle_sigwinch() in term.c;
 * polled by ctui_input_loop() in input.c */
extern volatile sig_atomic_t ctui_g_resize_pending;
/* the handler's wake-up too: a byte written to [1] (non-blocking), [0] in
 * ctui_input_loop()'s select(). The flag alone isn't enough: a SIGWINCH
 * between the loop's look at it and select() -- or one taken by another
 * thread -- interrupts nothing, and the resize waited for the next wake
 * (seen in ctui-wm's screens once their steps stopped sleeping). -1: none */
extern int ctui_g_winch_pipe[2];

/* the currently running app, set by ctui_app_init() (app.c); read by
 * ctui_event_register()/ctui_handle_event() (event.c) so registrations
 * don't need an app pointer threaded through every call */
extern CTUI_APP *ctui_g_app;

/* 1 once ctui_mouse_pixels_enable() (term.c) asked for SGR-Pixels
 * reports: resolve_mouse() (input.c) then reads pixels, not cells */
extern int ctui_g_mouse_pixels;
/* 1 once ctui_mouse_scroll_fine() (term.c) asked for CTUI_MOUSE_SCROLL */
extern int ctui_g_scroll_fine;

/* a mouse event's dispatch begins / ends (ctui_handle_event(), event.c):
 * the pointer's shape claims are collected between the two and settled
 * at the end (term.c) */
void ctui_pointer_begin(void);
void ctui_pointer_end(void);

/* the graphics mode negotiated by ctui_init() (term.c) -- one CTUI_GFX_MODE
 * value, not a bitmask. Not read by ctui_screen_flush() (per-cell
 * color_mode drives emission there, see GFX_DESIGN.md); reserved for
 * Phase 4's future per-widget support validation. */
extern unsigned int ctui_g_gfx_mode;

/* hand bytes back to ctui_input_loop() (input.c) after some other core
 * TU has already read them off STDIN. Today's only caller is
 * ctui_gfx_kitty_probe_shm() (gfx.c), which must read STDIN directly to
 * catch the terminal's APC reply and would otherwise swallow anything
 * else that arrived in the same window -- notably a keystroke typed
 * during ctui_init(). Bytes are replayed in order, ahead of anything
 * still unread on the fd. */
void ctui_input_pushback(const char *bytes, size_t len);

/* a kitty graphics reply the input loop read ("i=5;ENOENT:..." -- the APC
 * body after its G): logged by gfx.c, an error at E_WRN (repeats of the
 * same one only now and then), OK at E_DBG */
void ctui_gfx_kitty_reply(const char *body);

/* len bytes onto STDOUT whole (term.c): again after a signal (EINTR) or a
 * short write, waiting (up to a second at a time) when the fd is
 * non-blocking and full -- the terminal's stdin and stdout are often one
 * open file, so stdin's O_NONBLOCK is stdout's too. 0 if it gave up (the
 * first time logged), the rest of the bytes dropped; the next frame's
 * diff is against what was meant, so a lost frame isn't repaired */
int ctui_term_write(const void *buf, size_t len);

#endif
