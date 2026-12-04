#ifndef CTUI_TERM_H
#define CTUI_TERM_H

#include "gfx.h"

/* terminal lifecycle; verbosity is a bitmask of E_DBG/E_WRN/E_INF/E_ERR
 * (see logger.h) controlling which ctui_log/ctui_logf calls actually get
 * written. *mode is in/out: set it to the CTUI_GFX_MODE tier the app wants
 * (CTUI_GFX_ANSI16 to just want the mandatory floor) before calling.
 * ctui_init() detects the terminal's actual capabilities; if the
 * requested tier isn't there, it negotiates down -- overwriting *mode
 * with the highest tier the terminal actually supports -- rather than
 * failing, so the caller can decide how to degrade (e.g. skip a
 * 256-color-only widget if *mode reads back CTUI_GFX_ANSI16). Only the
 * mandatory CTUI_GFX_ANSI16 floor itself is a hard failure (-1, logged) --
 * see GFX_DESIGN.md. */
int ctui_init(int verbosity, CTUI_GFX_MODE *mode);
void ctui_shutdown(void);
void ctui_get_termsize(int *rows, int *cols);

/* ctui_mouse_enable()'s track_motion */
#define CTUI_MOUSE_TRACK_CLICKS 0 /* presses, releases, wheel */
#define CTUI_MOUSE_TRACK_ANY 1    /* + every pointer motion */
#define CTUI_MOUSE_TRACK_DRAG 2   /* + motion while a button is held */

/* opts into SGR mouse reporting (CTUI_MOUSE_EVENT, core/event.h): presses,
 * releases and wheel always; pointer motion too with CTUI_MOUSE_TRACK_ANY
 * (including with no button held -- chatty, only ask for it if something
 * hovers) or, for dragging, only while a button is held with
 * CTUI_MOUSE_TRACK_DRAG. The terminal has one tracking mode, so calls only
 * ever raise it (clicks < drag < any): widgets sharing a terminal can each
 * ask for what they need, in any order. Call after ctui_init(). Turns off
 * the terminal's own click-to-select while active (kitty: hold shift to
 * select anyway); ctui_shutdown() turns it back off. */
void ctui_mouse_enable(int track_motion);

/* asks for the mouse in pixels (SGR-Pixels, mode 1016; kitty, foot,
 * WezTerm, xterm): CTUI_MOUSE_EVENT_DATA's px/py then say the pixel
 * within the window, row/col still the cell under it (px / cell width),
 * so hit tests stay as they are. For whatever needs finer than a cell --
 * a brush on a picture. Before or after ctui_mouse_enable(); a no-op,
 * logged, where the cell size in pixels is unknown (no ws_xpixel). Off
 * again with the mouse at ctui_shutdown(). */
void ctui_mouse_pixels_enable(void);
/* asks for CTUI_MOUSE_SCROLL (core/event.h): scrolls by their amounts in
 * 120ths of a click instead of whole-click SCROLL_UP/DOWN, wherever the
 * source has them -- a window of the app's own (src/wl: a hi-res wheel's
 * eighths, a touchpad's run) and a host's link that offers them (an older
 * host doesn't: whole clicks still). A terminal has no such report, so
 * SCROLL_UP/DOWN keep coming there: handle both. For what can move by
 * less than a click (a line at a time, a pixel offset); one-way, before or
 * after ctui_mouse_enable(). ctui_mouse_scroll_fine_on() says if asked */
void ctui_mouse_scroll_fine(void);
int ctui_mouse_scroll_fine_on(void);
/* who's told when ctui_mouse_scroll_fine() turns it on (a link: it asks
 * its host); NULL: nobody */
void ctui_mouse_scroll_fine_set_sink(void (*fn)(void *ctx), void *ctx);
/* styled and coloured underlines (core/cell.h's CTUI_ATTR_UL(), ul_mode)
 * written as SGR 4:N / 58 (on) or as plain underlines (off). By default
 * on for kitty and the terminals known to draw them (ghostty, WezTerm,
 * foot, alacritty, ctui-term), from the environment; tests set it */
void ctui_term_set_ul_styles(int on);

/* the cell size in pixels from the terminal (TIOCGWINSZ): 0, or -1 when
 * it doesn't say */
int ctui_cell_px(int *cw, int *ch);

/* a cell size ctui_cell_px() says instead of asking (0 x 0: ask again) --
 * for a terminal that doesn't report one, and for tests */
void ctui_cell_px_set(int cw, int ch);

/* opts into focus reporting (CTUI_FOCUS_EVENT, core/event.h): the terminal
 * says when its window gains or loses keyboard focus -- e.g. a popup that
 * closes when the user clicks elsewhere. Call after ctui_init();
 * ctui_shutdown() turns it back off. */
void ctui_focus_enable(void);

/* opts into the kitty keyboard protocol's "disambiguate" level: keys the
 * legacy encoding can't tell apart (shift/ctrl+Enter, ctrl+Tab,
 * ctrl/shift+Backspace) arrive with their CTUI_MOD_* bits, and ESC is
 * never confused with the start of a sequence. Everything else decodes to
 * the same events as before (ctrl+letter is still its control byte).
 * Terminals without the protocol ignore it. Call after ctui_init();
 * ctui_shutdown() restores the previous mode. */
void ctui_kitty_keys_enable(void);

/* the same plus kitty's key events: a key let go arrives as a
 * CTUI_KEYRELEASE_EVENT, a held key's repeats as presses with repeat set
 * (core/event.h). Every key is then reported as an escape code (else
 * one that types text has no release) and decodes to the event its
 * legacy bytes give -- shift+a is "A", shift+1 "!" -- except that lone
 * modifiers and keypad keys arrive too, as CTUI_KEY_NONE. For an app
 * playing the keyboard like a piano (ctui-daw); the protocol's other
 * terminals ignore it, and only presses come. */
void ctui_kitty_keys_enable_events(void);

/* the mouse pointer's shape over the window (kitty's OSC 22; CSS cursor
 * names: "pointer", "text", "grab", "grabbing", "ew-resize",
 * "not-allowed", "wait", "crosshair", ...). Claimed by a widget while a
 * CTUI_MOUSE_EVENT is dispatched -- where the pointer is, what it's
 * over -- and settled once that event's handlers are done: the last
 * claim wins, no claim means the default arrow, and the terminal hears
 * only of a change. So widgets sharing a terminal never fight over it:
 * whichever is under the pointer says. Outside a mouse event's dispatch
 * it is set at once (a busy "wait" from a timer). NULL or "" = the
 * default. Written only while mouse reporting is on (ctui_mouse_enable());
 * reset to the default at ctui_suspend() and ctui_shutdown(). Terminals
 * without the protocol ignore it. */
void ctui_pointer_shape(const char *name);
/* where the shapes go instead of the terminal (NULL: back to it): an app
 * with no terminal (src/link/'s, a window's) hands them to whoever draws
 * its surface. fn hears each settled change, mouse reporting or not; the
 * next shape is told to it even if it's the last one the terminal had */
typedef void (*CTUI_POINTER_FN)(void *ctx, const char *name);
void ctui_pointer_set_sink(CTUI_POINTER_FN fn, void *ctx);
/* the shape as last settled ("default" before any) */
const char *ctui_pointer_current(void);

/* hand the terminal to a child for a while (an editor, a pager, a shell):
 * ctui_suspend() leaves the alternate screen, turns the mouse/focus/
 * keyboard modes off and puts the terminal back as ctui_init() found it;
 * run the child, wait for it, then ctui_resume() brings back raw mode, the
 * alternate screen and the modes that were on, and makes the next
 * ctui_input_loop() report a CTUI_RESIZE_EVENT, so ctui_app_run() redraws
 * every cell (the terminal's size may have changed meanwhile, too). */
void ctui_suspend(void);
void ctui_resume(void);

#endif
