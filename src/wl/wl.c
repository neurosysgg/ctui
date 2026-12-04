#define _POSIX_C_SOURCE 200809L
#include "wl_internal.h"

#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <linux/input-event-codes.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

static unsigned mods_now(const CTUI_WL_DPY *d) {
  if (!d->state) {
    return 0;
  }
  unsigned m = 0;
  if (xkb_state_mod_name_is_active(d->state, XKB_MOD_NAME_SHIFT,
                                   XKB_STATE_MODS_EFFECTIVE) > 0) {
    m |= CTUI_MOD_SHIFT;
  }
  if (xkb_state_mod_name_is_active(d->state, XKB_MOD_NAME_CTRL,
                                   XKB_STATE_MODS_EFFECTIVE) > 0) {
    m |= CTUI_MOD_CTRL;
  }
  if (xkb_state_mod_name_is_active(d->state, XKB_MOD_NAME_ALT,
                                   XKB_STATE_MODS_EFFECTIVE) > 0) {
    m |= CTUI_MOD_ALT;
  }
  if (xkb_state_mod_name_is_active(d->state, XKB_MOD_NAME_LOGO,
                                   XKB_STATE_MODS_EFFECTIVE) > 0) {
    m |= CTUI_MOD_SUPER;
  }
  return m;
}

static void push(CTUI_WL_DPY *d, const CTUI_WL_QEV *q) {
  if (d->count == CTUI_WL_QUEUE) {
    ctui_logf(E_WRN, "[CTUI:WL] - input queue full, an event dropped\n");
    return;
  }
  d->queue[(d->head + d->count++) % CTUI_WL_QUEUE] = *q;
}

int ctui_wl_dpy_next(CTUI_WL_DPY *d, CTUI_EVENT *ev, CTUI_WL **on) {
  while (d->count) {
    d->cur = d->queue[d->head];
    d->head = (d->head + 1) % CTUI_WL_QUEUE;
    d->count--;
    if (!d->cur.on) {
      continue; /* its surface closed while it waited */
    }
    *ev = d->cur.ev;
    ev->event_data = &d->cur.d;
    if (on) {
      *on = d->cur.on;
    }
    return 1;
  }
  return 0;
}

int ctui_wl_next(CTUI_WL *wl, CTUI_EVENT *ev) {
  return ctui_wl_dpy_next(wl->d, ev, NULL);
}

int ctui_wl_queued(const CTUI_WL *wl) { return wl->d->count > 0; }

/* --- keys --- */

static void repeat_arm(CTUI_WL_DPY *d, int on) {
  struct itimerspec it = {0};
  if (on && d->rate > 0) {
    long iv = 1000000000L / d->rate;
    it.it_value.tv_sec = d->delay / 1000;
    it.it_value.tv_nsec = (long)(d->delay % 1000) * 1000000L;
    it.it_interval.tv_nsec = iv % 1000000000L;
    it.it_interval.tv_sec = iv / 1000000000L;
    if (!it.it_value.tv_sec && !it.it_value.tv_nsec) {
      it.it_value.tv_nsec = 1;
    }
  }
  if (!on) {
    d->repeat_key = 0;
  }
  timerfd_settime(d->repeat_fd, 0, &it, NULL);
}

/* the event the legacy bytes for this key would give (core/input.c's
 * resolve_csi_u() does the same for kitty's reports); 0 for a key that
 * makes none (a modifier alone) */
int ctui_wl_key_event(uint32_t sym, uint32_t cp, unsigned mods,
                      CTUI_KEYPRESS_EVENT_DATA *out) {
  CTUI_KEYTYPE type = CTUI_KEY_CHAR;
  uint32_t ch = 0;
  switch (sym) {
  case XKB_KEY_Up:
  case XKB_KEY_KP_Up:
    type = CTUI_KEY_UP;
    break;
  case XKB_KEY_Down:
  case XKB_KEY_KP_Down:
    type = CTUI_KEY_DOWN;
    break;
  case XKB_KEY_Left:
  case XKB_KEY_KP_Left:
    type = CTUI_KEY_LEFT;
    break;
  case XKB_KEY_Right:
  case XKB_KEY_KP_Right:
    type = CTUI_KEY_RIGHT;
    break;
  case XKB_KEY_Return:
  case XKB_KEY_KP_Enter:
    type = CTUI_KEY_ENTER;
    break;
  case XKB_KEY_Escape:
    type = CTUI_KEY_ESC;
    break;
  case XKB_KEY_Tab:
  case XKB_KEY_ISO_Left_Tab:
    if (sym == XKB_KEY_ISO_Left_Tab || (mods & CTUI_MOD_SHIFT)) {
      type = CTUI_KEY_BACKTAB;
      mods &= ~(unsigned)CTUI_MOD_SHIFT;
    } else {
      type = CTUI_KEY_TAB;
    }
    break;
  case XKB_KEY_BackSpace:
    ch = 0x7f;
    break;
  case XKB_KEY_Home:
  case XKB_KEY_KP_Home:
    type = CTUI_KEY_HOME;
    break;
  case XKB_KEY_End:
  case XKB_KEY_KP_End:
    type = CTUI_KEY_END;
    break;
  case XKB_KEY_Prior:
  case XKB_KEY_KP_Prior:
    type = CTUI_KEY_PGUP;
    break;
  case XKB_KEY_Next:
  case XKB_KEY_KP_Next:
    type = CTUI_KEY_PGDN;
    break;
  case XKB_KEY_Insert:
  case XKB_KEY_KP_Insert:
    type = CTUI_KEY_INSERT;
    break;
  case XKB_KEY_Delete:
  case XKB_KEY_KP_Delete:
    type = CTUI_KEY_DELETE;
    break;
  default:
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) {
      type = (CTUI_KEYTYPE)(CTUI_KEY_F1 + (int)(sym - XKB_KEY_F1));
      break;
    }
    if (!cp && (mods & CTUI_MOD_CTRL)) {
      /* xkbcommon's Control made ctrl+@ (shift+2) a NUL and gives it as
       * none: the terminal's byte, as kitty's CSI u decodes it (its
       * control byte, the char saying shift, the byte ctrl); else the
       * key's own char with ctrl (ctrl+space, CSI u's) */
      uint32_t c = xkb_keysym_to_utf32(sym);
      if (c >= '@' && c <= '_') {
        memset(out, 0, sizeof *out);
        out->type = CTUI_KEY_CHAR;
        out->ch = c & 0x1f;
        out->mods = mods & ~(unsigned)(CTUI_MOD_CTRL | CTUI_MOD_SHIFT);
        return 1;
      }
      cp = c;
    }
    if (!cp) {
      return 0;
    }
    ch = cp;
    /* the char says shift already, as a terminal's byte does; a control
     * byte says ctrl (xkbcommon's Control transformation made it) -- but
     * not shift, which stays the only thing telling ctrl+shift+C from
     * ctrl+C (as core/input.c decodes kitty's CSI u) */
    int control = ch < 0x20 || ch == 0x7f;
    if (!control || !(mods & CTUI_MOD_CTRL)) {
      mods &= ~(unsigned)CTUI_MOD_SHIFT;
    }
    if (control) {
      mods &= ~(unsigned)CTUI_MOD_CTRL;
    }
  }
  memset(out, 0, sizeof *out);
  out->type = type;
  out->ch = ch;
  out->mods = mods;
  return 1;
}

uint32_t ctui_wl_key_base(struct xkb_keymap *km, uint32_t code, uint32_t ch) {
  const xkb_keysym_t *syms = NULL;
  int n = km ? xkb_keymap_key_get_syms_by_level(km, code, 0, 0, &syms) : 0;
  uint32_t b = n == 1 ? xkb_keysym_to_utf32(syms[0]) : 0;
  return b >= 0x20 && b != 0x7f && b != ch ? b : 0;
}

static int key_event(const CTUI_WL_DPY *d, xkb_keysym_t sym, uint32_t cp,
                     xkb_keycode_t code, CTUI_WL_QEV *q) {
  memset(q, 0, sizeof *q);
  if (!ctui_wl_key_event(sym, cp, mods_now(d), &q->d.key)) {
    return 0;
  }
  q->d.key.base = ctui_wl_key_base(d->keymap, code, q->d.key.ch);
  q->ev.type = CTUI_KEYPRESS_EVENT;
  q->ev.scope = CTUI_EVENT_SCOPE_GLOBAL;
  q->ev.ev_source = "input";
  q->on = d->kb_on;
  return 1;
}

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t format,
                      int32_t fd, uint32_t size) {
  (void)kb;
  CTUI_WL_DPY *d = data;
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }
  char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED) {
    return;
  }
  struct xkb_keymap *km = xkb_keymap_new_from_buffer(
      d->xkb, map, strnlen(map, size), XKB_KEYMAP_FORMAT_TEXT_V1,
      XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map, size);
  if (!km) {
    ctui_logf(E_WRN, "[CTUI:WL] - the compositor's keymap didn't compile\n");
    return;
  }
  xkb_state_unref(d->state);
  xkb_keymap_unref(d->keymap);
  d->keymap = km;
  d->state = xkb_state_new(km);
  ctui_logf(E_INF, "[CTUI:WL] - keymap loaded @ tick %d\n",
            ctui_tick_advance());
}

/* the surface an enter names: ours all (each wl_surface's user data is
 * its CTUI_WL); NULL when it was destroyed before the event came */
static CTUI_WL *surface_of(struct wl_surface *s) {
  return s ? wl_surface_get_user_data(s) : NULL;
}

static void focus_event(CTUI_WL_DPY *d, CTUI_WL *on, int focused) {
  if (!d->focus_events || !on) {
    return;
  }
  CTUI_WL_QEV q;
  memset(&q, 0, sizeof q);
  q.ev.type = CTUI_FOCUS_EVENT;
  q.ev.scope = CTUI_EVENT_SCOPE_GLOBAL;
  q.ev.ev_source = "input";
  q.d.focus.focused = focused;
  q.on = on;
  push(d, &q);
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *s, struct wl_array *keys) {
  (void)kb, (void)serial, (void)keys;
  CTUI_WL_DPY *d = data;
  d->kb_on = surface_of(s);
  focus_event(d, d->kb_on, 1);
}

/* focus gone: nothing stays held */
static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *s) {
  (void)kb, (void)serial, (void)s;
  CTUI_WL_DPY *d = data;
  repeat_arm(d, 0);
  if (d->raw) {
    d->raw(d->raw_ctx, 0, 0);
  }
  focus_event(d, d->kb_on, 0);
  d->kb_on = NULL;
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time, uint32_t key, uint32_t state) {
  (void)kb, (void)serial, (void)time;
  CTUI_WL_DPY *d = data;
  xkb_keycode_t code = key + 8;
  if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
    if (d->repeat_key == code) {
      repeat_arm(d, 0);
    }
    if (d->raw) {
      d->raw(d->raw_ctx, key, 0);
    }
    return;
  }
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED ||
      (d->raw && d->raw(d->raw_ctx, key, 1)) || !d->state) {
    return;
  }
  xkb_keysym_t sym = xkb_state_key_get_one_sym(d->state, code);
  uint32_t cp = xkb_state_key_get_utf32(d->state, code);
  if (d->compose &&
      xkb_compose_state_feed(d->compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
    switch (xkb_compose_state_get_status(d->compose)) {
    case XKB_COMPOSE_COMPOSING:
      return;
    case XKB_COMPOSE_CANCELLED:
      xkb_compose_state_reset(d->compose);
      return;
    case XKB_COMPOSE_COMPOSED: {
      char u[16];
      sym = xkb_compose_state_get_one_sym(d->compose);
      xkb_compose_state_get_utf8(d->compose, u, sizeof u);
      xkb_compose_state_reset(d->compose);
      cp = 0;
      ctui_utf8_decode(u, &cp);
      break;
    }
    case XKB_COMPOSE_NOTHING:
      break;
    }
  }
  CTUI_WL_QEV q;
  if (!key_event(d, sym, cp, code, &q)) {
    return;
  }
  push(d, &q);
  if (xkb_keymap_key_repeats(d->keymap, code)) {
    d->repeat_ev = q;
    repeat_arm(d, 1);
    d->repeat_key = code;
  }
}

static void kb_mods(void *data, struct wl_keyboard *kb, uint32_t serial,
                    uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp) {
  (void)kb, (void)serial;
  CTUI_WL_DPY *d = data;
  if (d->state) {
    xkb_state_update_mask(d->state, dep, lat, lock, 0, 0, grp);
  }
}

static void kb_repeat(void *data, struct wl_keyboard *kb, int32_t rate,
                      int32_t delay) {
  (void)kb;
  CTUI_WL_DPY *d = data;
  d->rate = rate;
  d->delay = delay;
}

static const struct wl_keyboard_listener k_kb = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_mods,
    .repeat_info = kb_repeat,
};

void ctui_wl_dpy_repeat(CTUI_WL_DPY *d) {
  uint64_t n = 0;
  if (read(d->repeat_fd, &n, sizeof n) != (ssize_t)sizeof n || !d->repeat_key) {
    return;
  }
  /* a host that fell behind doesn't get a burst */
  for (uint64_t i = 0; i < n && i < 4; i++) {
    push(d, &d->repeat_ev);
  }
}

void ctui_wl_repeat(CTUI_WL *wl) { ctui_wl_dpy_repeat(wl->d); }

/* --- the pointer --- */

static int scale120(const CTUI_WL *wl) {
  return wl->vp && wl->scale120 ? wl->scale120 : wl->scale_int * 120;
}

static void mouse_by(CTUI_WL_DPY *d, CTUI_MOUSE_ACTION action, int button,
                     int sx, int sy) {
  if (!d->ptr_on) {
    return;
  }
  CTUI_WL_QEV q;
  memset(&q, 0, sizeof q);
  q.ev.type = CTUI_MOUSE_EVENT;
  q.ev.scope = CTUI_EVENT_SCOPE_GLOBAL;
  q.ev.ev_source = "input";
  q.d.mouse.action = action;
  q.d.mouse.button = button;
  q.d.mouse.row = d->row;
  q.d.mouse.col = d->col;
  q.d.mouse.px = (int)d->px;
  q.d.mouse.py = (int)d->py;
  q.d.mouse.mods = mods_now(d);
  q.d.mouse.scroll_x = sx;
  q.d.mouse.scroll_y = sy;
  q.on = d->ptr_on;
  push(d, &q);
}

static void mouse(CTUI_WL_DPY *d, CTUI_MOUSE_ACTION action, int button) {
  mouse_by(d, action, button, 0, 0);
}

/* the lowest button held, as a terminal reports a drag; -1 for none */
static int held_button(const CTUI_WL_DPY *d) {
  for (int b = 0; b < 8; b++) {
    if (d->held & (1u << b)) {
      return b;
    }
  }
  return -1;
}

/* where the pointer is on its surface; 1 when that's another cell */
static int moved(CTUI_WL_DPY *d, wl_fixed_t x, wl_fixed_t y) {
  const CTUI_WL *wl = d->ptr_on;
  if (!wl) {
    return 0;
  }
  double s = scale120(wl) / 120.0;
  /* from the cells' origin, as a terminal reports them past its padding;
   * in the inset, the first cell's edge */
  d->sx = wl_fixed_to_double(x);
  d->sy = wl_fixed_to_double(y);
  double fx = wl_fixed_to_double(x) * s - wl->cx0;
  double fy = wl_fixed_to_double(y) * s - wl->cy0;
  d->px = fx > 0 ? fx : 0;
  d->py = fy > 0 ? fy : 0;
  int col = wl->cw > 0 ? (int)d->px / wl->cw : 0;
  int row = wl->ch > 0 ? (int)d->py / wl->ch : 0;
  int changed = col != d->col || row != d->row;
  d->col = col;
  d->row = row;
  return changed;
}

/* cursor-shape-v1's shapes by their CSS names, in its enum's order from
 * DEFAULT (1) */
static const char *const SHAPES[] = {
    "default",    "context-menu", "help",        "pointer",     "progress",
    "wait",       "cell",         "crosshair",   "text",        "vertical-text",
    "alias",      "copy",         "move",        "no-drop",     "not-allowed",
    "grab",       "grabbing",     "e-resize",    "n-resize",    "ne-resize",
    "nw-resize",  "s-resize",     "se-resize",   "sw-resize",   "w-resize",
    "ew-resize",  "ns-resize",    "nesw-resize", "nwse-resize", "col-resize",
    "row-resize", "all-scroll",   "zoom-in",     "zoom-out"};

static uint32_t shape_of(const char *name) {
  for (size_t i = 0; name && i < sizeof SHAPES / sizeof *SHAPES; i++) {
    if (strcmp(name, SHAPES[i]) == 0) {
      return (uint32_t)i + WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
  }
  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
}

/* the edges of wl's frame at (x, y), its logical pixels: within the band
 * of one, or of two near a corner (a corner's reach is 4 bands along
 * each side) -- while the frame's the app's and the window can be resized */
static unsigned edges_at(const CTUI_WL *wl, double x, double y) {
  if (wl->edge_band <= 0 || !ctui_wl_own_frame(wl) ||
      wl->states & (CTUI_WL_MAXIMIZED | CTUI_WL_FULLSCREEN | CTUI_WL_TILED)) {
    return 0;
  }
  double b = wl->edge_band, c = 4.0 * b;
  unsigned v = y < b ? CTUI_WL_EDGE_TOP
               : y >= wl->h - b ? CTUI_WL_EDGE_BOTTOM
                                : 0;
  unsigned h = x < b ? CTUI_WL_EDGE_LEFT
               : x >= wl->w - b ? CTUI_WL_EDGE_RIGHT
                                : 0;
  if (v && !h) {
    h = x < c ? CTUI_WL_EDGE_LEFT : x >= wl->w - c ? CTUI_WL_EDGE_RIGHT : 0;
  } else if (h && !v) {
    v = y < c ? CTUI_WL_EDGE_TOP : y >= wl->h - c ? CTUI_WL_EDGE_BOTTOM : 0;
  }
  return v | h;
}

static const char *edge_shape(unsigned e) {
  static const char *const k[16] = {
      [CTUI_WL_EDGE_TOP] = "n-resize",
      [CTUI_WL_EDGE_BOTTOM] = "s-resize",
      [CTUI_WL_EDGE_LEFT] = "w-resize",
      [CTUI_WL_EDGE_RIGHT] = "e-resize",
      [CTUI_WL_EDGE_TOP | CTUI_WL_EDGE_LEFT] = "nw-resize",
      [CTUI_WL_EDGE_TOP | CTUI_WL_EDGE_RIGHT] = "ne-resize",
      [CTUI_WL_EDGE_BOTTOM | CTUI_WL_EDGE_LEFT] = "sw-resize",
      [CTUI_WL_EDGE_BOTTOM | CTUI_WL_EDGE_RIGHT] = "se-resize",
  };
  return k[e & 15u];
}

/* wl's shape shown, the pointer being on it: an edge's over the app's */
static void shape_show(CTUI_WL_DPY *d, const CTUI_WL *wl) {
  if (d->cursor) {
    uint32_t s = wl->edge_on ? shape_of(edge_shape(wl->edge_on)) : wl->shape;
    wp_cursor_shape_device_v1_set_shape(
        d->cursor, d->ptr_serial,
        s ? s : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
  }
}

/* the pointer moved on d->ptr_on: onto or off an edge, the shape follows */
static void edge_follow(CTUI_WL_DPY *d) {
  CTUI_WL *wl = d->ptr_on;
  unsigned e = wl ? edges_at(wl, d->sx, d->sy) : 0;
  if (wl && e != wl->edge_on) {
    wl->edge_on = e;
    shape_show(d, wl);
  }
}

void ctui_wl_pointer_shape(CTUI_WL *wl, const char *name) {
  uint32_t s = shape_of(name);
  if (s == wl->shape) {
    return;
  }
  wl->shape = s;
  if (wl->d->ptr_on == wl) {
    shape_show(wl->d, wl);
    wl_display_flush(wl->d->dpy);
  }
}

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
  (void)p;
  CTUI_WL_DPY *d = data;
  d->ptr_serial = serial;
  d->ptr_on = surface_of(s);
  if (d->ptr_on) {
    shape_show(d, d->ptr_on);
  } else if (d->cursor) {
    wp_cursor_shape_device_v1_set_shape(
        d->cursor, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
  }
  moved(d, x, y);
  if (d->ptr_on) {
    d->ptr_on->edge_on = 0;
    edge_follow(d);
  }
  mouse(d, CTUI_MOUSE_MOTION, held_button(d));
}

static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s) {
  (void)p, (void)serial, (void)s;
  CTUI_WL_DPY *d = data;
  d->held = 0;
  d->press_serial = 0;
  if (d->ptr_on) {
    d->ptr_on->edge_on = 0;
  }
  d->ptr_on = NULL;
}

static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time,
                       wl_fixed_t x, wl_fixed_t y) {
  (void)p, (void)time;
  CTUI_WL_DPY *d = data;
  int cell = moved(d, x, y);
  edge_follow(d);
  if (cell) {
    mouse(d, CTUI_MOUSE_MOTION, held_button(d));
  }
}

static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
  (void)p, (void)time;
  CTUI_WL_DPY *d = data;
  int b;
  if (button == BTN_LEFT) {
    d->press_serial = state == WL_POINTER_BUTTON_STATE_PRESSED ? serial : 0;
    /* an edge's press is the compositor's resize, not the app's; a press
     * after it means its release went to the grab */
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
      CTUI_WL *wl = d->ptr_on;
      unsigned e = wl && wl->top && d->seat ? edges_at(wl, d->sx, d->sy) : 0;
      d->edge_grab = e != 0;
      if (e) {
        ctui_logf(E_INF, "[CTUI:WL] - resize from edges %u @ tick %d\n", e,
                  ctui_tick_advance());
        xdg_toplevel_resize(wl->top, d->seat, serial, e);
        d->press_serial = 0;
        return;
      }
    } else if (d->edge_grab) {
      d->edge_grab = 0;
      return;
    }
  }
  switch (button) {
  case BTN_LEFT:
    b = 0;
    break;
  case BTN_MIDDLE:
    b = 1;
    break;
  case BTN_RIGHT:
    b = 2;
    break;
  case BTN_SIDE:
    b = CTUI_MOUSE_BUTTON_BACK;
    break;
  case BTN_EXTRA:
    b = CTUI_MOUSE_BUTTON_FORWARD;
    break;
  default:
    return;
  }
  int down = state == WL_POINTER_BUTTON_STATE_PRESSED;
  d->held = down ? d->held | 1u << b : d->held & ~(1u << b);
  mouse(d, down ? CTUI_MOUSE_PRESS : CTUI_MOUSE_RELEASE, b);
}

/* a wheel's notch is 10 in wl_pointer's axis amounts: so 12 value120s a
 * unit, for what has no value120 (a touchpad, a compositor before 8) */
#define AXIS_PER_CLICK 10.0

static int to120(double axis) {
  double v = axis * CTUI_SCROLL_CLICK / AXIS_PER_CLICK;
  return (int)(v >= 0 ? v + 0.5 : v - 0.5);
}

static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time,
                     uint32_t axis, wl_fixed_t value) {
  (void)p, (void)time;
  CTUI_WL_DPY *d = data;
  if (ctui_mouse_scroll_fine_on()) {
    /* one CTUI_MOUSE_SCROLL at the frame's end */
    *(axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? &d->ay : &d->ax) +=
        wl_fixed_to_double(value);
    return;
  }
  if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) {
    return;
  }
  d->scroll += wl_fixed_to_double(value);
  for (; d->scroll >= 10.0; d->scroll -= 10.0) {
    mouse(d, CTUI_MOUSE_SCROLL_DOWN, -1);
  }
  for (; d->scroll <= -10.0; d->scroll += 10.0) {
    mouse(d, CTUI_MOUSE_SCROLL_UP, -1);
  }
}

/* the frame's scroll as one CTUI_MOUSE_SCROLL: the wheel's value120s
 * where it sent them, else the axis amounts at 12 a unit */
static void ptr_frame(void *data, struct wl_pointer *p) {
  (void)p;
  CTUI_WL_DPY *d = data;
  int sx = d->got120 & 1 ? d->v120x : to120(d->ax);
  int sy = d->got120 & 2 ? d->v120y : to120(d->ay);
  d->ax = d->ay = 0;
  d->v120x = d->v120y = d->got120 = 0;
  if (ctui_mouse_scroll_fine_on() && (sx || sy)) {
    mouse_by(d, CTUI_MOUSE_SCROLL, -1, sx, sy);
  }
}

static void ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis,
                              int32_t v120) {
  (void)p;
  CTUI_WL_DPY *d = data;
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
    d->v120y += v120;
    d->got120 |= 2;
  } else {
    d->v120x += v120;
    d->got120 |= 1;
  }
}
static void ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src) {
  (void)data, (void)p, (void)src;
}
static void ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time,
                          uint32_t axis) {
  (void)p, (void)time;
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
    ((CTUI_WL_DPY *)data)->scroll = 0;
  }
}
static void ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
                              int32_t discrete) {
  (void)data, (void)p, (void)axis, (void)discrete;
}

static const struct wl_pointer_listener k_ptr = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_source,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
    .axis_value120 = ptr_axis_value120,
};

/* --- the display's timing --- */

static void pres_clock(void *data, struct wp_presentation *p, uint32_t clk) {
  (void)p;
  ((CTUI_WL_DPY *)data)->clock_ok = clk == CLOCK_MONOTONIC;
}
static const struct wp_presentation_listener k_pres = {.clock_id = pres_clock};

/* a frame's feedback: its tag, until the compositor says */
typedef struct {
  CTUI_WL *wl;
  uint64_t tag;
} FEEDBACK;

static void fb_output(void *data, struct wp_presentation_feedback *f,
                      struct wl_output *o) {
  (void)data, (void)f, (void)o;
}
static void fb_presented(void *data, struct wp_presentation_feedback *f,
                         uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec,
                         uint32_t refresh, uint32_t seq_hi, uint32_t seq_lo,
                         uint32_t flags) {
  FEEDBACK *fb = data;
  CTUI_WL_TIMING *t = &fb->wl->timing;
  uint64_t at = (((uint64_t)sec_hi << 32 | sec_lo) * 1000000000ull) + nsec;
  double lat = (double)at - (double)fb->tag;
  t->presented++;
  t->lat_sum += lat;
  t->lat_min = t->presented == 1 || lat < t->lat_min ? lat : t->lat_min;
  t->lat_max = lat > t->lat_max ? lat : t->lat_max;
  t->refresh_ns = refresh;
  t->last_ns = at;
  t->last_seq = (uint64_t)seq_hi << 32 | seq_lo;
  t->vsync += !!(flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
  t->zero_copy += !!(flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY);
  wp_presentation_feedback_destroy(f);
  free(fb);
}
static void fb_discarded(void *data, struct wp_presentation_feedback *f) {
  FEEDBACK *fb = data;
  fb->wl->timing.discarded++;
  wp_presentation_feedback_destroy(f);
  free(fb);
}
static const struct wp_presentation_feedback_listener k_fb = {
    .sync_output = fb_output,
    .presented = fb_presented,
    .discarded = fb_discarded,
};

void ctui_wl_feedback(CTUI_WL *wl, uint64_t tag_ns) {
  FEEDBACK *fb = wl->d->pres ? malloc(sizeof *fb) : NULL;
  if (!fb) {
    return;
  }
  fb->wl = wl;
  fb->tag = tag_ns;
  struct wp_presentation_feedback *f =
      wp_presentation_feedback(wl->d->pres, wl->surf);
  wp_presentation_feedback_add_listener(f, &k_fb, fb);
  wl->timing.clock_ok = wl->d->clock_ok;
  wl->timing.asked++;
}

const CTUI_WL_TIMING *ctui_wl_timing(const CTUI_WL *wl) { return &wl->timing; }

/* the compositor wants the next frame: the surface's callback done */
static void frame_done(void *data, struct wl_callback *cb, uint32_t ms) {
  (void)ms;
  CTUI_WL *wl = data;
  wl_callback_destroy(cb);
  wl->frame = NULL;
  wl->d->frames_done = 1;
}
static const struct wl_callback_listener k_frame = {.done = frame_done};

void ctui_wl_frame(CTUI_WL *wl) {
  if (wl->frame) {
    return;
  }
  wl->frame = wl_surface_frame(wl->surf);
  wl_callback_add_listener(wl->frame, &k_frame, wl);
}

void ctui_wl_frame_cancel(CTUI_WL *wl) {
  if (wl->frame) {
    wl_callback_destroy(wl->frame);
    wl->frame = NULL;
  }
}

int ctui_wl_frame_waiting(const CTUI_WL *wl) { return wl->frame != NULL; }

void ctui_wl_set_raw_key(CTUI_WL *wl, CTUI_WL_RAW_KEY fn, void *ctx) {
  wl->d->raw = fn;
  wl->d->raw_ctx = ctx;
}

/* --- the seat, the outputs, the registry --- */

/* a device's objects let go when the seat loses it (a mouse unplugged,
 * a receiver asleep): the compositor makes them inert, so when it comes
 * back they're asked for again -- kept, the surfaces never heard of the
 * pointer or the keyboard again (session 336 in ctui-wm: hover shapes
 * gone after a virtual pointer came and went). What they held goes as
 * a leave would take it */
static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
  CTUI_WL_DPY *d = data;
  if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && d->kb) {
    kb_leave(d, d->kb, 0, NULL);
    if (wl_keyboard_get_version(d->kb) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
      wl_keyboard_release(d->kb);
    } else {
      wl_keyboard_destroy(d->kb);
    }
    d->kb = NULL;
  }
  if (!(caps & WL_SEAT_CAPABILITY_POINTER) && d->ptr) {
    ptr_leave(d, d->ptr, 0, NULL);
    if (d->cursor) {
      wp_cursor_shape_device_v1_destroy(d->cursor);
      d->cursor = NULL;
    }
    if (wl_pointer_get_version(d->ptr) >= WL_POINTER_RELEASE_SINCE_VERSION) {
      wl_pointer_release(d->ptr);
    } else {
      wl_pointer_destroy(d->ptr);
    }
    d->ptr = NULL;
  }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !d->kb) {
    d->kb = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(d->kb, &k_kb, d);
  }
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !d->ptr) {
    d->ptr = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(d->ptr, &k_ptr, d);
    if (d->csm) {
      d->cursor = wp_cursor_shape_manager_v1_get_pointer(d->csm, d->ptr);
    }
  }
}
static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data, (void)seat, (void)name;
}
static const struct wl_seat_listener k_seat = {.capabilities = seat_caps,
                                               .name = seat_name};

static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t sub, const char *make,
                         const char *model, int32_t transform) {
  (void)data, (void)o, (void)x, (void)y, (void)pw, (void)ph, (void)sub;
  (void)make, (void)model, (void)transform;
}
static void out_mode(void *data, struct wl_output *o, uint32_t flags, int32_t w,
                     int32_t h, int32_t refresh) {
  (void)data, (void)o, (void)flags, (void)w, (void)h, (void)refresh;
}
static void out_done(void *data, struct wl_output *o) { (void)data, (void)o; }
static void out_scale(void *data, struct wl_output *o, int32_t factor) {
  (void)o;
  ((CTUI_WL_OUTPUT *)data)->scale = factor;
}
static void out_name(void *data, struct wl_output *o, const char *name) {
  (void)o;
  CTUI_WL_OUTPUT *out = data;
  snprintf(out->name, sizeof out->name, "%s", name);
}
static void out_desc(void *data, struct wl_output *o, const char *desc) {
  (void)data, (void)o, (void)desc;
}
static const struct wl_output_listener k_out = {
    .geometry = out_geometry,
    .mode = out_mode,
    .done = out_done,
    .scale = out_scale,
    .name = out_name,
    .description = out_desc,
};

static void wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener k_wm = {.ping = wm_ping};

#define MIN(a, b) ((a) < (b) ? (a) : (b))

/* an output is a pointer its listener keeps: the slots never move while
 * bound (outputs[] is fixed, a removed one only marked) */
static CTUI_WL_OUTPUT *output_slot(CTUI_WL_DPY *d) {
  for (int i = 0; i < d->n_outputs; i++) {
    if (!d->outputs[i].o) {
      return &d->outputs[i];
    }
  }
  return d->n_outputs < CTUI_WL_OUTPUTS ? &d->outputs[d->n_outputs++] : NULL;
}

static void global(void *data, struct wl_registry *reg, uint32_t name,
                   const char *iface, uint32_t version) {
  CTUI_WL_DPY *d = data;
  CTUI_WL_OUTPUT *out;
  if (!strcmp(iface, wl_compositor_interface.name)) {
    d->comp =
        wl_registry_bind(reg, name, &wl_compositor_interface, MIN(version, 6u));
  } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
    d->wm =
        wl_registry_bind(reg, name, &xdg_wm_base_interface, MIN(version, 5u));
    xdg_wm_base_add_listener(d->wm, &k_wm, d);
  } else if (!strcmp(iface, wl_seat_interface.name) && !d->seat) {
    /* 5: the pointer's frames and axis stops; 8: a wheel's value120 (fine
     * scroll); not 9 (its relative direction: nothing to listen to) */
    d->seat = wl_registry_bind(reg, name, &wl_seat_interface, MIN(version, 8u));
    wl_seat_add_listener(d->seat, &k_seat, d);
  } else if (!strcmp(iface, wl_output_interface.name) && version >= 4 &&
             (out = output_slot(d))) {
    /* 4: its name, what a layer surface is placed by */
    memset(out, 0, sizeof *out);
    out->global = name;
    out->scale = 1;
    out->o = wl_registry_bind(reg, name, &wl_output_interface, 4);
    wl_output_add_listener(out->o, &k_out, out);
  } else if (!strcmp(iface, wp_viewporter_interface.name)) {
    d->vpr = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
  } else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name)) {
    d->fsm = wl_registry_bind(reg, name,
                              &wp_fractional_scale_manager_v1_interface, 1);
  } else if (!strcmp(iface, wp_presentation_interface.name)) {
    d->pres = wl_registry_bind(reg, name, &wp_presentation_interface,
                               MIN(version, 2u));
    wp_presentation_add_listener(d->pres, &k_pres, d);
  } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
    d->csm =
        wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
  } else if (!strcmp(iface, zxdg_decoration_manager_v1_interface.name)) {
    d->deco =
        wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
  } else if (d->n_extra < CTUI_WL_EXTRA &&
             strlen(iface) < sizeof d->extra[0].iface) {
    CTUI_WL_GLOBAL *g = &d->extra[d->n_extra++];
    g->global = name;
    g->version = version;
    memcpy(g->iface, iface, strlen(iface) + 1);
  }
}

/* an output unplugged: its object goes (layer shell's rule: the
 * compositor closes the surfaces on it) */
static void global_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)reg;
  CTUI_WL_DPY *d = data;
  for (int i = 0; i < d->n_outputs; i++) {
    if (d->outputs[i].o && d->outputs[i].global == name) {
      wl_output_release(d->outputs[i].o);
      memset(&d->outputs[i], 0, sizeof d->outputs[i]);
      return;
    }
  }
}
static const struct wl_registry_listener k_reg = {
    .global = global, .global_remove = global_remove};

struct wl_output *ctui_wl_output_find(CTUI_WL_DPY *d, const char *name) {
  for (int i = 0; i < d->n_outputs; i++) {
    if (d->outputs[i].o && !strcmp(d->outputs[i].name, name)) {
      return d->outputs[i].o;
    }
  }
  return NULL;
}

const CTUI_WL_GLOBAL *ctui_wl_global_find(CTUI_WL_DPY *d, const char *iface) {
  for (int i = 0; i < d->n_extra; i++) {
    if (!strcmp(d->extra[i].iface, iface)) {
      return &d->extra[i];
    }
  }
  return NULL;
}

int ctui_wl_outputs(const CTUI_WL_DPY *d, const char **names, int max) {
  int n = 0;
  for (int i = 0; i < d->n_outputs; i++) {
    if (d->outputs[i].o) {
      if (n < max) {
        names[n] = d->outputs[i].name;
      }
      n++;
    }
  }
  return n;
}

/* --- the connection --- */

CTUI_WL_DPY *ctui_wl_connect(char *err, unsigned n) {
  CTUI_WL_DPY *d = calloc(1, sizeof *d);
  if (!d) {
    snprintf(err, n, "out of memory");
    return NULL;
  }
  d->repeat_fd = -1;
  d->xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  d->repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (!d->xkb || d->repeat_fd < 0) {
    snprintf(err, n, "no xkbcommon context or timerfd");
    ctui_wl_disconnect(d);
    return NULL;
  }
  /* compose and dead keys by the user's locale, as a terminal's are */
  const char *loc = setlocale(LC_CTYPE, NULL);
  const char *env = getenv("LC_ALL");
  env = env && *env ? env : getenv("LC_CTYPE");
  env = env && *env ? env : getenv("LANG");
  struct xkb_compose_table *ct =
      xkb_compose_table_new_from_locale(d->xkb,
                                        env && *env ? env
                                        : loc       ? loc
                                                    : "C",
                                        XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (ct) {
    d->compose = xkb_compose_state_new(ct, XKB_COMPOSE_STATE_NO_FLAGS);
    xkb_compose_table_unref(ct);
  }
  d->dpy = wl_display_connect(NULL);
  if (!d->dpy) {
    snprintf(err, n, "no Wayland compositor (WAYLAND_DISPLAY)");
    ctui_wl_disconnect(d);
    return NULL;
  }
  d->reg = wl_display_get_registry(d->dpy);
  wl_registry_add_listener(d->reg, &k_reg, d);
  wl_display_roundtrip(d->dpy);
  if (!d->comp) {
    snprintf(err, n, "the compositor has no wl_compositor");
    ctui_wl_disconnect(d);
    return NULL;
  }
  /* the seat's devices, the keymap and the outputs' names in their own
   * round trips */
  wl_display_roundtrip(d->dpy);
  wl_display_roundtrip(d->dpy);
  ctui_logf(E_INF,
            "[CTUI:WL] - connected (%d outputs, cursor shapes %s, compose %s, "
            "timing %s) @ tick %d\n",
            ctui_wl_outputs(d, NULL, 0), d->csm ? "on" : "off",
            d->compose ? "on" : "off", d->pres ? "on" : "off",
            ctui_tick_advance());
  return d;
}

void ctui_wl_disconnect(CTUI_WL_DPY *d) {
  if (!d) {
    return;
  }
  if (d->surfaces) {
    ctui_logf(E_WRN, "[CTUI:WL] - disconnected with %d surfaces open\n",
              d->surfaces);
  }
  if (d->layer_shell) {
    d->layer_shell_free(d->layer_shell);
  }
  if (d->dnd) {
    d->dnd_free(d);
  }
  if (d->cursor) {
    wp_cursor_shape_device_v1_destroy(d->cursor);
  }
  if (d->ptr) {
    wl_pointer_destroy(d->ptr);
  }
  if (d->kb) {
    wl_keyboard_destroy(d->kb);
  }
  for (int i = 0; i < d->n_outputs; i++) {
    if (d->outputs[i].o) {
      wl_output_release(d->outputs[i].o);
    }
  }
  if (d->csm) {
    wp_cursor_shape_manager_v1_destroy(d->csm);
  }
  if (d->deco) {
    zxdg_decoration_manager_v1_destroy(d->deco);
  }
  if (d->pres) {
    wp_presentation_destroy(d->pres);
  }
  if (d->fsm) {
    wp_fractional_scale_manager_v1_destroy(d->fsm);
  }
  if (d->vpr) {
    wp_viewporter_destroy(d->vpr);
  }
  if (d->seat) {
    wl_seat_destroy(d->seat);
  }
  if (d->wm) {
    xdg_wm_base_destroy(d->wm);
  }
  if (d->comp) {
    wl_compositor_destroy(d->comp);
  }
  if (d->reg) {
    wl_registry_destroy(d->reg);
  }
  if (d->dpy) {
    wl_display_disconnect(d->dpy);
  }
  xkb_compose_state_unref(d->compose);
  xkb_state_unref(d->state);
  xkb_keymap_unref(d->keymap);
  xkb_context_unref(d->xkb);
  if (d->repeat_fd >= 0) {
    close(d->repeat_fd);
  }
  free(d);
}

void ctui_wl_dpy_focus_events(CTUI_WL_DPY *d, int on) { d->focus_events = on; }

struct wl_display *ctui_wl_dpy_display(CTUI_WL_DPY *d) { return d->dpy; }
int ctui_wl_dpy_fd(CTUI_WL_DPY *d) { return wl_display_get_fd(d->dpy); }
int ctui_wl_dpy_repeat_fd(CTUI_WL_DPY *d) { return d->repeat_fd; }

int ctui_wl_dpy_dispatch(CTUI_WL_DPY *d) {
  if (wl_display_prepare_read(d->dpy) == 0 &&
      wl_display_read_events(d->dpy) < 0) {
    return -1;
  }
  return wl_display_dispatch_pending(d->dpy) < 0 ? -1 : 0;
}

int ctui_wl_dpy_flush(CTUI_WL_DPY *d) {
  wl_display_dispatch_pending(d->dpy);
  wl_display_flush(d->dpy);
  int done = d->frames_done;
  d->frames_done = 0;
  return done;
}

/* --- a surface --- */

static void fs_preferred(void *data, struct wp_fractional_scale_v1 *fs,
                         uint32_t scale) {
  (void)fs;
  ((CTUI_WL *)data)->scale120 = (int)scale;
}
static const struct wp_fractional_scale_v1_listener k_fs = {.preferred_scale =
                                                                fs_preferred};

static void surf_enter(void *data, struct wl_surface *s, struct wl_output *o) {
  (void)data, (void)s, (void)o;
}
static void surf_leave(void *data, struct wl_surface *s, struct wl_output *o) {
  (void)data, (void)s, (void)o;
}
static void surf_scale(void *data, struct wl_surface *s, int32_t scale) {
  (void)s;
  ((CTUI_WL *)data)->scale_int = scale > 0 ? scale : 1;
}
static void surf_transform(void *data, struct wl_surface *s, uint32_t t) {
  (void)data, (void)s, (void)t;
}
static const struct wl_surface_listener k_surf = {
    .enter = surf_enter,
    .leave = surf_leave,
    .preferred_buffer_scale = surf_scale,
    .preferred_buffer_transform = surf_transform,
};

CTUI_WL *ctui_wl_surface_new(CTUI_WL_DPY *d, int w, int h) {
  CTUI_WL *wl = calloc(1, sizeof *wl);
  if (!wl) {
    return NULL;
  }
  wl->d = d;
  wl->w = w;
  wl->h = h;
  wl->scale_int = 1;
  wl->surf = wl_compositor_create_surface(d->comp);
  wl_surface_add_listener(wl->surf, &k_surf, wl);
  if (d->vpr && d->fsm) {
    wl->vp = wp_viewporter_get_viewport(d->vpr, wl->surf);
    wl->fs =
        wp_fractional_scale_manager_v1_get_fractional_scale(d->fsm, wl->surf);
    wp_fractional_scale_v1_add_listener(wl->fs, &k_fs, wl);
  }
  d->surfaces++;
  return wl;
}

int ctui_wl_surface_wait(CTUI_WL *wl) {
  wl_surface_commit(wl->surf);
  while (!wl->configured && !wl->closed) {
    if (wl_display_dispatch(wl->d->dpy) < 0) {
      return -1;
    }
  }
  /* the scale the compositor wants for it, in its own round trip */
  return wl_display_roundtrip(wl->d->dpy) < 0 ? -1 : 0;
}

static void xs_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
  CTUI_WL *wl = data;
  xdg_surface_ack_configure(xs, serial);
  wl->configured = 1;
}
static const struct xdg_surface_listener k_xs = {.configure = xs_configure};

static void top_configure(void *data, struct xdg_toplevel *top, int32_t w,
                          int32_t h, struct wl_array *states) {
  (void)top;
  CTUI_WL *wl = data;
  unsigned st = 0;
  uint32_t *v;
  wl_array_for_each(v, states) {
    switch (*v) {
    case XDG_TOPLEVEL_STATE_MAXIMIZED:
      st |= CTUI_WL_MAXIMIZED;
      break;
    case XDG_TOPLEVEL_STATE_FULLSCREEN:
      st |= CTUI_WL_FULLSCREEN;
      break;
    case XDG_TOPLEVEL_STATE_ACTIVATED:
      st |= CTUI_WL_ACTIVATED;
      break;
    case XDG_TOPLEVEL_STATE_TILED_LEFT:
    case XDG_TOPLEVEL_STATE_TILED_RIGHT:
    case XDG_TOPLEVEL_STATE_TILED_TOP:
    case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
      st |= CTUI_WL_TILED;
      break;
    }
  }
  wl->states = st;
  if (w > 0 && h > 0) {
    wl->w = w;
    wl->h = h;
  }
}
static void top_close(void *data, struct xdg_toplevel *top) {
  (void)top;
  ((CTUI_WL *)data)->closed = 1;
}
static void top_bounds(void *data, struct xdg_toplevel *top, int32_t w,
                       int32_t h) {
  (void)data, (void)top, (void)w, (void)h;
}
static void top_caps(void *data, struct xdg_toplevel *top,
                     struct wl_array *caps) {
  (void)data, (void)top, (void)caps;
}
static void deco_configure(void *data, struct zxdg_toplevel_decoration_v1 *o,
                           uint32_t mode) {
  (void)o;
  ((CTUI_WL *)data)->deco_mode = (int)mode;
  ctui_logf(E_INF, "[CTUI:WL] - decorations: %s @ tick %d\n",
            mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE ? "server"
                                                                 : "client",
            ctui_tick_advance());
}
static const struct zxdg_toplevel_decoration_v1_listener k_deco = {
    .configure = deco_configure,
};
static const struct xdg_toplevel_listener k_top = {
    .configure = top_configure,
    .close = top_close,
    .configure_bounds = top_bounds,
    .wm_capabilities = top_caps,
};

CTUI_WL *ctui_wl_window(CTUI_WL_DPY *d, const char *title, const char *app_id,
                        int w, int h, char *err, unsigned n) {
  if (!d->wm) {
    snprintf(err, n, "the compositor has no xdg_wm_base");
    return NULL;
  }
  CTUI_WL *wl = ctui_wl_surface_new(d, w, h);
  if (!wl) {
    snprintf(err, n, "out of memory");
    return NULL;
  }
  wl->xs = xdg_wm_base_get_xdg_surface(d->wm, wl->surf);
  xdg_surface_add_listener(wl->xs, &k_xs, wl);
  wl->top = xdg_surface_get_toplevel(wl->xs);
  xdg_toplevel_add_listener(wl->top, &k_top, wl);
  xdg_toplevel_set_title(wl->top, title);
  xdg_toplevel_set_app_id(wl->top, app_id);
  /* before the first commit; nothing of ours draws a frame, so a "client
   * side" answer just leaves the window bare */
  if (d->deco) {
    wl->deco =
        zxdg_decoration_manager_v1_get_toplevel_decoration(d->deco, wl->top);
    zxdg_toplevel_decoration_v1_add_listener(wl->deco, &k_deco, wl);
    zxdg_toplevel_decoration_v1_set_mode(
        wl->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  }
  if (ctui_wl_surface_wait(wl) < 0) {
    snprintf(err, n, "the compositor went before the window was configured");
    ctui_wl_close(wl);
    return NULL;
  }
  ctui_logf(E_INF, "[CTUI:WL] - window %dx%d (scale %d/120, %s) @ tick %d\n",
            wl->w, wl->h, scale120(wl), wl->vp ? "fractional" : "whole",
            ctui_tick_advance());
  return wl;
}

CTUI_WL *ctui_wl_open(const char *title, const char *app_id, int w, int h,
                      char *err, unsigned n) {
  CTUI_WL_DPY *d = ctui_wl_connect(err, n);
  if (!d) {
    return NULL;
  }
  CTUI_WL *wl = ctui_wl_window(d, title, app_id, w, h, err, n);
  if (!wl) {
    ctui_wl_disconnect(d);
    return NULL;
  }
  wl->owns_dpy = 1;
  return wl;
}

void ctui_wl_close(CTUI_WL *wl) {
  if (!wl) {
    return;
  }
  CTUI_WL_DPY *d = wl->d;
  if (d->kb_on == wl) {
    repeat_arm(d, 0);
    d->kb_on = NULL;
  }
  if (d->ptr_on == wl) {
    d->ptr_on = NULL;
    d->held = 0;
    d->press_serial = 0;
  }
  if (d->dnd_surface_gone) {
    d->dnd_surface_gone(d, wl);
  }
  for (unsigned i = 0; i < d->count; i++) {
    CTUI_WL_QEV *q = &d->queue[(d->head + i) % CTUI_WL_QUEUE];
    if (q->on == wl) {
      q->on = NULL;
    }
  }
  ctui_wl_frame_cancel(wl);
  if (wl->role_free) {
    wl->role_free(wl);
  }
  if (wl->deco) {
    zxdg_toplevel_decoration_v1_destroy(wl->deco);
  }
  if (wl->top) {
    xdg_toplevel_destroy(wl->top);
  }
  if (wl->xs) {
    xdg_surface_destroy(wl->xs);
  }
  if (wl->fs) {
    wp_fractional_scale_v1_destroy(wl->fs);
  }
  if (wl->vp) {
    wp_viewport_destroy(wl->vp);
  }
  if (wl->surf) {
    wl_surface_destroy(wl->surf);
  }
  d->surfaces--;
  int owns = wl->owns_dpy;
  free(wl);
  if (owns) {
    ctui_wl_disconnect(d);
  } else {
    wl_display_flush(d->dpy);
  }
}

CTUI_WL_DPY *ctui_wl_dpy(CTUI_WL *wl) { return wl->d; }
struct wl_display *ctui_wl_display(CTUI_WL *wl) { return wl->d->dpy; }
struct wl_surface *ctui_wl_surface(CTUI_WL *wl) { return wl->surf; }
int ctui_wl_fd(CTUI_WL *wl) { return ctui_wl_dpy_fd(wl->d); }
int ctui_wl_repeat_fd(CTUI_WL *wl) { return wl->d->repeat_fd; }
int ctui_wl_dispatch(CTUI_WL *wl) { return ctui_wl_dpy_dispatch(wl->d); }
int ctui_wl_flush(CTUI_WL *wl) { return ctui_wl_dpy_flush(wl->d); }

void ctui_wl_set_user(CTUI_WL *wl, void *user) { wl->user = user; }
void *ctui_wl_user(const CTUI_WL *wl) { return wl->user; }

int ctui_wl_size(CTUI_WL *wl, int *pw, int *ph) {
  int s = scale120(wl);
  int w = (wl->w * s + 60) / 120, h = (wl->h * s + 60) / 120;
  int changed = w != wl->pw || h != wl->ph;
  wl->pw = *pw = w;
  wl->ph = *ph = h;
  return changed;
}

void ctui_wl_logical(const CTUI_WL *wl, int *w, int *h) {
  *w = wl->w;
  *h = wl->h;
}

void ctui_wl_viewport(CTUI_WL *wl) {
  if (wl->vp && wl->scale120) {
    wl_surface_set_buffer_scale(wl->surf, 1);
    wp_viewport_set_destination(wl->vp, wl->w, wl->h);
  } else {
    wl_surface_set_buffer_scale(wl->surf, wl->scale_int);
  }
}

int ctui_wl_scale120(CTUI_WL *wl) { return scale120(wl); }

void ctui_wl_cell(CTUI_WL *wl, int cw, int ch) {
  wl->cw = cw;
  wl->ch = ch;
}

void ctui_wl_cell_origin(CTUI_WL *wl, int x, int y) {
  wl->cx0 = x;
  wl->cy0 = y;
}

int ctui_wl_closed(const CTUI_WL *wl) { return wl->closed; }

void ctui_wl_keep(CTUI_WL *wl) { wl->closed = 0; }

void ctui_wl_title(CTUI_WL *wl, const char *title) {
  if (wl->top) {
    xdg_toplevel_set_title(wl->top, title);
  }
}

void ctui_wl_decorate(CTUI_WL *wl, int own) {
  wl->own_frame = own;
  if (wl->deco) {
    zxdg_toplevel_decoration_v1_set_mode(
        wl->deco, own ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                      : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  }
}

int ctui_wl_own_frame(const CTUI_WL *wl) {
  if (!wl->top) {
    return 0;
  }
  if (wl->deco) {
    return wl->deco_mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
  }
  return wl->own_frame;
}

unsigned ctui_wl_states(const CTUI_WL *wl) { return wl->states; }

void ctui_wl_frame_edges(CTUI_WL *wl, int band) {
  wl->edge_band = band > 0 ? band : 0;
  if (!wl->edge_band) {
    wl->edge_on = 0;
  }
}

/* the press the compositor wants to see: on this window, still held */
static int frame_press(CTUI_WL *wl, const char *what) {
  CTUI_WL_DPY *d = wl->d;
  if (!wl->top || !d->seat || d->ptr_on != wl || !d->press_serial) {
    ctui_logf(E_WRN,
              "[CTUI:WL] - %s without a press held on the window @ tick %d\n",
              what, ctui_tick_advance());
    return 0;
  }
  return 1;
}

void ctui_wl_move(CTUI_WL *wl) {
  if (frame_press(wl, "move")) {
    xdg_toplevel_move(wl->top, wl->d->seat, wl->d->press_serial);
  }
}

void ctui_wl_resize(CTUI_WL *wl, unsigned edges) {
  if (edges && frame_press(wl, "resize")) {
    xdg_toplevel_resize(wl->top, wl->d->seat, wl->d->press_serial, edges);
  }
}

void ctui_wl_minimize(CTUI_WL *wl) {
  if (wl->top) {
    xdg_toplevel_set_minimized(wl->top);
  }
}

void ctui_wl_maximize(CTUI_WL *wl, int on) {
  if (wl->top) {
    on ? xdg_toplevel_set_maximized(wl->top)
       : xdg_toplevel_unset_maximized(wl->top);
  }
}
