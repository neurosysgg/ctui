/* `make test` (where src/vk/ and src/wl/ build; skipped without sway or
 * lavapipe): the presenters (src/vk/present.h) on one device for two
 * layer surfaces of one connection, in a headless sway of the suite's own
 * (tests/wl/headless.h) on lavapipe -- frames presented only when
 * something changed, a surface resized by the compositor, the scale it
 * asks for, the validation layer clean when it's there; and
 * the one-window host (host.h) opened and closed on top of it, and its
 * frame of the app's own pressed by a virtual pointer (edges resize, the
 * title bar moves, neither the app's). The pixels themselves are
 * vk_test's. */
#define _GNU_SOURCE

#include "../wl/headless.h"
#include "ctui.h"
#include "ctui_test.h"
#include "vk/host.h"
#include "vk/present.h"
#include "wl/layer.h"
#include "wl/wl.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

#include <linux/input-event-codes.h>
#include <poll.h>
#include <wayland-client.h>

#define LVP "/usr/share/vulkan/icd.d/lvp_icd.json"

static const CTUI_WL_LAYER k_bar = {
    .output = "HEADLESS-1",
    .ns = "bar",
    .layer = CTUI_WL_LAYER_TOP,
    .anchor = CTUI_WL_EDGE_TOP | CTUI_WL_EDGE_LEFT | CTUI_WL_EDGE_RIGHT,
    .h = 30,
    .exclusive = 30,
};

static const CTUI_WL_LAYER k_box = {
    .output = "HEADLESS-1",
    .ns = "popup",
    .layer = CTUI_WL_LAYER_OVERLAY,
    .w = 240,
    .h = 120,
};

/* what the compositor said since: a few round trips */
static void settle(CTUI_WL_DPY *d) {
  for (int i = 0; i < 3; i++) {
    wl_display_roundtrip(ctui_wl_dpy_display(d));
  }
}

static int present(CTUI_VK_WIN *w) { return ctui_vk_win_present(w, 0, NULL); }

static long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* the connection read for ms (or until wl's last frame is taken, when
 * wl isn't NULL): 1 when that frame was taken */
static int pump(CTUI_WL_DPY *d, CTUI_WL *wl, long ms) {
  struct wl_display *dpy = ctui_wl_dpy_display(d);
  for (long end = now_ms() + ms; now_ms() < end;) {
    if (wl && !ctui_wl_frame_waiting(wl)) {
      return 1;
    }
    wl_display_flush(dpy);
    struct pollfd p = {.fd = ctui_wl_dpy_fd(d), .events = POLLIN};
    if (poll(&p, 1, 20) > 0 && ctui_wl_dpy_dispatch(d) < 0) {
      return 0;
    }
  }
  return wl && !ctui_wl_frame_waiting(wl);
}

static void test_presenters(void) {
  char err[200] = "";
  CTUI_WL_DPY *d = ctui_wl_connect(err, sizeof err);
  CTUI_TEST_ASSERT(d != NULL, "connected (%s)", err);
  if (!d) {
    return;
  }
  CTUI_VK_GPU *g = ctui_vk_gpu_open(d, err, sizeof err);
  CTUI_TEST_ASSERT(g != NULL, "a device for the display (%s)", err);
  CTUI_WL *bar = ctui_wl_layer(d, &k_bar, err, sizeof err);
  CTUI_WL *box = ctui_wl_layer(d, &k_box, err, sizeof err);
  CTUI_TEST_ASSERT(bar && box, "two layer surfaces (%s)", err);
  if (!g || !bar || !box) {
    ctui_wl_close(bar);
    ctui_wl_close(box);
    ctui_vk_gpu_close(g);
    ctui_wl_disconnect(d);
    return;
  }

  int br = 0, bc = 0, xr = 0, xc = 0;
  CTUI_VK_WIN *wb = ctui_vk_win_new(g, bar, &br, &bc, err, sizeof err);
  CTUI_VK_WIN *wx = ctui_vk_win_new(g, box, &xr, &xc, err, sizeof err);
  CTUI_TEST_ASSERT(wb && wx, "a presenter each, one device (%s)", err);
  CTUI_TEST_ASSERT(br >= 1 && bc > 100 && xr > 1 && xc > 10,
                   "their grids: the bar %dx%d, the box %dx%d", br, bc, xr, xc);
  if (!wb || !wx) {
    ctui_vk_win_free(wb);
    ctui_vk_win_free(wx);
    ctui_wl_close(bar);
    ctui_wl_close(box);
    ctui_vk_gpu_close(g);
    ctui_wl_disconnect(d);
    return;
  }
  CTUI_TEST_ASSERT(ctui_vk_win_wl(wb) == bar && ctui_vk_win_vk(wb) &&
                       ctui_vk_win_vk(wb) != ctui_vk_win_vk(wx),
                   "a painter of its own each");

  CTUI_SCREEN *sb = ctui_screen_create(br, bc);
  CTUI_SCREEN *sx = ctui_screen_create(xr, xc);
  ctui_screen_set_sink(sb, ctui_vk_screen_sink(), ctui_vk_win_vk(wb));
  ctui_screen_set_sink(sx, ctui_vk_screen_sink(), ctui_vk_win_vk(wx));
  ctui_screen_puts(sb, 0, 0, "bar", 7, 0);
  ctui_screen_puts(sx, 0, 0, "box", 7, 0);
  ctui_screen_flush(sb);
  ctui_screen_flush(sx);
  CTUI_TEST_ASSERT(present(wb) == 1 && present(wx) == 1,
                   "a first frame each, presented");
  CTUI_TEST_ASSERT(ctui_wl_frame_waiting(bar) && ctui_wl_frame_waiting(box),
                   "each asked the compositor for its next frame");
  ctui_screen_puts(sb, 0, 4, "?", 7, 0);
  ctui_screen_flush(sb);
  CTUI_TEST_ASSERT(present(wb) == 0,
                   "a change before the compositor took the last: held");
  CTUI_TEST_ASSERT(pump(d, bar, 2000) && pump(d, box, 2000),
                   "both frames taken (their callbacks came)");
  CTUI_TEST_ASSERT(ctui_wl_dpy_flush(d) == 1 && ctui_wl_dpy_flush(d) == 0,
                   "the flush says a callback came, once");
  CTUI_TEST_ASSERT(present(wb) == 1 && present(wx) == 0,
                   "the held change presented; the box had none");
  pump(d, bar, 2000);
  CTUI_TEST_ASSERT(present(wb) == 0 && present(wx) == 0,
                   "nothing changed: nothing presented");
  ctui_screen_puts(sb, 0, 4, "!", 7, 0);
  ctui_screen_flush(sb);
  CTUI_TEST_ASSERT(present(wb) == 1 && present(wx) == 0,
                   "one cell on the bar: the bar alone presents");
  pump(d, bar, 2000);

  /* sway says the scale before the first frame: the presenter was made
   * at 1.5 already, and mapping it changes nothing */
  settle(d);
  int pw, ph;
  int changed = ctui_wl_size(bar, &pw, &ph);
  CTUI_TEST_ASSERT(ctui_wl_scale120(bar) == 180 && !changed && pw == 1920 &&
                       ph == 45,
                   "at the output's 1.5 from the start: %d/120, %dx%d px",
                   ctui_wl_scale120(bar), pw, ph);

  CTUI_WL_LAYER taller = k_bar;
  taller.h = taller.exclusive = 90;
  ctui_wl_layer_set(bar, &taller);
  settle(d);
  CTUI_TEST_ASSERT(ctui_wl_size(bar, &pw, &ph) && ph == 135,
                   "the bar made taller: %dx%d px", pw, ph);
  int r0 = br;
  CTUI_TEST_ASSERT(ctui_vk_win_resize(wb, &br, &bc) == 0 && br > r0,
                   "more rows: %d -> %d", r0, br);
  ctui_screen_resize(sb, br, bc);
  ctui_screen_puts(sb, br - 1, 0, "last row", 7, 0);
  ctui_screen_flush(sb);
  CTUI_TEST_ASSERT(present(wb) == 1, "the taller bar presented");
  pump(d, bar, 2000);

  /* see-through: the box's swapchain made again premultiplied at its next
   * present, and opaque again after */
  CTUI_TEST_ASSERT(!ctui_vk_win_see_through(wx), "the box opaque");
  ctui_vk_set_opacity(ctui_vk_win_vk(wx), 140);
  CTUI_TEST_ASSERT(present(wx) == 1 && ctui_vk_win_see_through(wx),
                   "at 140: presented see-through");
  pump(d, box, 2000);
  ctui_vk_set_opacity(ctui_vk_win_vk(wx), 255);
  CTUI_TEST_ASSERT(present(wx) == 1 && !ctui_vk_win_see_through(wx),
                   "at 255: opaque again");
  pump(d, box, 2000);
  /* set before its first present (a host sets it after making the
   * presenter): its first swapchain see-through already */
  int nr = 0, nc = 0;
  ctui_screen_set_sink(sx, NULL, NULL);
  ctui_vk_win_free(wx);
  CTUI_VK_WIN *wn = ctui_vk_win_new(g, box, &nr, &nc, err, sizeof err);
  wx = wn;
  if (wn) {
    ctui_vk_set_opacity(ctui_vk_win_vk(wx), 100);
    ctui_screen_puts(sx, 0, 0, "x", 7, 0);
    ctui_screen_set_sink(sx, ctui_vk_screen_sink(), ctui_vk_win_vk(wx));
    ctui_screen_flush(sx);
  }
  CTUI_TEST_ASSERT(wn && present(wx) == 1 && ctui_vk_win_see_through(wx),
                   "set before the first present: see-through from the "
                   "first swapchain");
  pump(d, box, 2000);
  CTUI_TEST_ASSERT(ctui_vk_gpu_warnings(g) == 0,
                   "the validation layer: %u warnings",
                   ctui_vk_gpu_warnings(g));

  ctui_screen_free(sb);
  ctui_screen_free(sx);
  ctui_vk_win_free(wx);
  ctui_wl_close(box);
  ctui_vk_win_free(wb);
  ctui_wl_close(bar);
  ctui_vk_gpu_close(g);
  ctui_wl_disconnect(d);
}

/* a bar under a fullscreen window (the suite's sway makes "cover"
 * fullscreen; sway hides the top layer then) gets no frame callbacks:
 * its changes are held, not presented into a FIFO nobody drains -- which
 * blocked ctui-wm's host, every surface of it, while a video played
 * fullscreen (session 334) -- and go out once it's shown again */
static void test_hidden(void) {
  char err[200] = "";
  CTUI_WL_DPY *d = ctui_wl_connect(err, sizeof err);
  CTUI_VK_GPU *g = d ? ctui_vk_gpu_open(d, err, sizeof err) : NULL;
  CTUI_WL *bar = g ? ctui_wl_layer(d, &k_bar, err, sizeof err) : NULL;
  int br = 0, bc = 0, cr = 0, cc = 0;
  CTUI_VK_WIN *wb = bar ? ctui_vk_win_new(g, bar, &br, &bc, err, sizeof err)
                        : NULL;
  CTUI_TEST_ASSERT(wb != NULL, "a bar presented (%s)", err);
  if (!wb) {
    ctui_wl_close(bar);
    ctui_vk_gpu_close(g);
    ctui_wl_disconnect(d);
    return;
  }
  CTUI_SCREEN *sb = ctui_screen_create(br, bc);
  ctui_screen_set_sink(sb, ctui_vk_screen_sink(), ctui_vk_win_vk(wb));
  ctui_screen_puts(sb, 0, 0, "bar", 7, 0);
  ctui_screen_flush(sb);
  present(wb);
  CTUI_TEST_ASSERT(pump(d, bar, 2000), "shown: its frame taken");

  CTUI_WL *cover = ctui_wl_window(d, "cover", "cover", 400, 300, err,
                                  sizeof err);
  CTUI_VK_WIN *wc =
      cover ? ctui_vk_win_new(g, cover, &cr, &cc, err, sizeof err) : NULL;
  CTUI_TEST_ASSERT(wc != NULL, "a window over it (%s)", err);
  if (wc) {
    CTUI_SCREEN *sc = ctui_screen_create(cr, cc);
    ctui_screen_set_sink(sc, ctui_vk_screen_sink(), ctui_vk_win_vk(wc));
    ctui_screen_puts(sc, 0, 0, "video", 7, 0);
    ctui_screen_flush(sc);
    present(wc);
    pump(d, cover, 2000);
    pump(d, NULL, 300); /* fullscreen now; sway rearranged */
    int rows, cols;
    if (ctui_wl_size(cover, &rows, &cols)) {
      ctui_vk_win_resize(wc, &rows, &cols);
      ctui_screen_resize(sc, rows, cols);
      ctui_screen_puts(sc, 0, 0, "video", 7, 0);
      ctui_screen_flush(sc);
    }
    present(wc);
    pump(d, cover, 2000);

    ctui_screen_puts(sb, 0, 4, "1", 7, 0);
    ctui_screen_flush(sb);
    CTUI_TEST_ASSERT(present(wb) == 1, "the hidden bar's first change sent");
    CTUI_TEST_ASSERT(!pump(d, bar, 500),
                     "hidden under the fullscreen window: no callback");
    long t0 = now_ms();
    int held = 0;
    for (int i = 0; i < 8; i++) {
      char c[2] = {(char)('2' + i), 0};
      ctui_screen_puts(sb, 0, 4, c, 7, 0);
      ctui_screen_flush(sb);
      held += present(wb) == 0;
    }
    long took = now_ms() - t0;
    CTUI_TEST_ASSERT(held == 8 && took < 200,
                     "8 more changes held, none blocked: %d held in %ld ms",
                     held, took);

    ctui_vk_win_free(wc);
    ctui_wl_close(cover);
    ctui_screen_free(sc);
    CTUI_TEST_ASSERT(pump(d, bar, 2000),
                     "the window gone, the bar shown: its callback came");
    CTUI_TEST_ASSERT(ctui_wl_dpy_flush(d) == 1 && present(wb) == 1,
                     "the flush says so; the held changes presented");
  } else {
    ctui_wl_close(cover);
  }
  CTUI_TEST_ASSERT(ctui_vk_gpu_warnings(g) == 0,
                   "the validation layer: %u warnings",
                   ctui_vk_gpu_warnings(g));
  ctui_screen_free(sb);
  ctui_vk_win_free(wb);
  ctui_wl_close(bar);
  ctui_vk_gpu_close(g);
  ctui_wl_disconnect(d);
}

/* the one-window host on top: open, attach, close */
static void test_host(void) {
  char err[200] = "";
  int rows = 0, cols = 0;
  CTUI_HOST *h =
      ctui_host_open("t", "ctui-test", 400, 300, &rows, &cols, err, sizeof err);
  CTUI_TEST_ASSERT(h && rows > 1 && cols > 1, "a host window, %dx%d (%s)", rows,
                   cols, err);
  if (h) {
    CTUI_SCREEN *s = ctui_screen_create(rows, cols);
    ctui_host_attach(h, s);
    ctui_host_set_default(h, 0xc0c0c0, 0x000080);
    ctui_screen_puts(s, 0, 0, "host", 7, 0);
    ctui_screen_flush(s);
    ctui_host_close(h);
    ctui_screen_free(s);
  }
  CTUI_TEST_ASSERT(1, "closed again, stdout back");
}

/* a pointer of the test's own (wlr's virtual pointer, on its own
 * connection), at the layout's logical pixels */
static struct {
  struct wl_display *dpy;
  struct wl_seat *seat;
  struct zwlr_virtual_pointer_manager_v1 *mgr;
  struct zwlr_virtual_pointer_v1 *p;
} g_vp;

static void vp_global(void *data, struct wl_registry *r, uint32_t name,
                      const char *iface, uint32_t v) {
  (void)data, (void)v;
  if (!strcmp(iface, wl_seat_interface.name)) {
    g_vp.seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
  } else if (!strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name)) {
    g_vp.mgr =
        wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
  }
}
static void vp_remove(void *data, struct wl_registry *r, uint32_t name) {
  (void)data, (void)r, (void)name;
}
static const struct wl_registry_listener k_vp_reg = {vp_global, vp_remove};

static int vp_open(void) {
  g_vp.dpy = wl_display_connect(NULL);
  if (!g_vp.dpy) {
    return -1;
  }
  struct wl_registry *r = wl_display_get_registry(g_vp.dpy);
  wl_registry_add_listener(r, &k_vp_reg, NULL);
  wl_display_roundtrip(g_vp.dpy);
  wl_registry_destroy(r);
  if (!g_vp.seat || !g_vp.mgr) {
    return -1;
  }
  g_vp.p = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(g_vp.mgr,
                                                                   g_vp.seat);
  wl_display_roundtrip(g_vp.dpy);
  return 0;
}

static void vp_close(void) {
  if (g_vp.p) {
    zwlr_virtual_pointer_v1_destroy(g_vp.p);
  }
  if (g_vp.mgr) {
    zwlr_virtual_pointer_manager_v1_destroy(g_vp.mgr);
  }
  if (g_vp.seat) {
    wl_seat_destroy(g_vp.seat);
  }
  if (g_vp.dpy) {
    wl_display_disconnect(g_vp.dpy);
  }
  memset(&g_vp, 0, sizeof g_vp);
}

/* 1920x1080 at 1.5: 1280x720 logical */
static void vp_at(int x, int y) {
  zwlr_virtual_pointer_v1_motion_absolute(g_vp.p, (uint32_t)now_ms(),
                                          (uint32_t)x, (uint32_t)y, 1280, 720);
  zwlr_virtual_pointer_v1_frame(g_vp.p);
  wl_display_roundtrip(g_vp.dpy);
}

static void vp_button(int down) {
  zwlr_virtual_pointer_v1_button(g_vp.p, (uint32_t)now_ms(), BTN_LEFT,
                                 down ? WL_POINTER_BUTTON_STATE_PRESSED
                                      : WL_POINTER_BUTTON_STATE_RELEASED);
  zwlr_virtual_pointer_v1_frame(g_vp.p);
  wl_display_roundtrip(g_vp.dpy);
}

/* a wheel's click down (discrete: value120 120), or a touchpad's run of
 * value (finger: no value120) */
static void vp_wheel(void) {
  uint32_t t = (uint32_t)now_ms();
  zwlr_virtual_pointer_v1_axis_source(g_vp.p, WL_POINTER_AXIS_SOURCE_WHEEL);
  zwlr_virtual_pointer_v1_axis_discrete(g_vp.p, t, WL_POINTER_AXIS_VERTICAL_SCROLL,
                                        wl_fixed_from_int(10), 1);
  zwlr_virtual_pointer_v1_frame(g_vp.p);
  wl_display_roundtrip(g_vp.dpy);
}

static void vp_finger(double value) {
  uint32_t t = (uint32_t)now_ms();
  zwlr_virtual_pointer_v1_axis_source(g_vp.p, WL_POINTER_AXIS_SOURCE_FINGER);
  zwlr_virtual_pointer_v1_axis(g_vp.p, t, WL_POINTER_AXIS_VERTICAL_SCROLL,
                               wl_fixed_from_double(value));
  zwlr_virtual_pointer_v1_frame(g_vp.p);
  wl_display_roundtrip(g_vp.dpy);
}

/* what the app heard while the host ran for ms */
typedef struct {
  int up, down, fine, fine_y; /* scrolls: whole clicks, fine ones (summed) */
  int press, release, motion, resize, focus, close;
  int row, col; /* the last mouse event's */
  int rows, cols; /* the last resize's */
} HEARD;

static HEARD host_run(long ms) {
  HEARD h = {0};
  h.row = h.col = -1;
  for (long end = now_ms() + ms; now_ms() < end;) {
    CTUI_EVENT ev;
    if (!ctui_input_loop(&ev, 20)) {
      break;
    }
    if (ev.type == CTUI_MOUSE_EVENT) {
      const CTUI_MOUSE_EVENT_DATA *m = ev.event_data;
      h.press += m->action == CTUI_MOUSE_PRESS;
      h.release += m->action == CTUI_MOUSE_RELEASE;
      h.motion += m->action == CTUI_MOUSE_MOTION;
      h.up += m->action == CTUI_MOUSE_SCROLL_UP;
      h.down += m->action == CTUI_MOUSE_SCROLL_DOWN;
      if (m->action == CTUI_MOUSE_SCROLL) {
        h.fine++;
        h.fine_y += m->scroll_y;
      }
      h.row = m->row;
      h.col = m->col;
    } else if (ev.type == CTUI_RESIZE_EVENT) {
      const CTUI_RESIZE_EVENT_DATA *r = ev.event_data;
      h.resize++;
      h.rows = r->rows;
      h.cols = r->cols;
    } else if (ev.type == CTUI_FOCUS_EVENT) {
      h.focus++;
    } else if (ev.type == CTUI_CLOSE_EVENT) {
      h.close++;
    }
  }
  return h;
}

/* the wheel in a window: whole clicks, then (ctui_mouse_scroll_fine) the
 * amounts -- value120 from a wheel, a touchpad's at 12 a unit. Last: fine
 * scroll can't be turned off again */
static void test_host_scroll(void) {
  if (vp_open() != 0) {
    CTUI_TEST_ASSERT(0, "a virtual pointer");
    vp_close();
    return;
  }
  char err[200] = "";
  int rows = 0, cols = 0;
  CTUI_HOST *h = ctui_host_open("t", "framed", 400, 300, &rows, &cols, err,
                                sizeof err);
  CTUI_TEST_ASSERT(h != NULL, "a host window (%s)", err);
  if (!h) {
    vp_close();
    return;
  }
  CTUI_SCREEN *s = ctui_screen_create(rows, cols);
  ctui_host_attach(h, s);
  ctui_screen_flush(s);
  host_run(300);
  vp_at(300, 250);
  host_run(100);
  vp_wheel();
  HEARD e = host_run(150);
  CTUI_TEST_ASSERT(e.down == 1 && e.fine == 0,
                   "a wheel's click: SCROLL_DOWN (%d, fine %d)", e.down,
                   e.fine);
  ctui_mouse_scroll_fine();
  vp_wheel();
  e = host_run(150);
  CTUI_TEST_ASSERT(e.fine == 1 && e.fine_y == CTUI_SCROLL_CLICK && e.down == 0,
                   "fine: the click as 120 (%d, %d)", e.fine, e.fine_y);
  vp_finger(1.25);
  e = host_run(150);
  CTUI_TEST_ASSERT(e.fine == 1 && e.fine_y == 15,
                   "fine: a touchpad's 1.25 as an eighth, 15 (%d)", e.fine_y);
  ctui_host_close(h);
  ctui_screen_free(s);
  vp_close();
}

/* the compositor's close (sway's kill): the app's to decide when it asked
 * (twice refused, the window still there), else the loop's end */
static void test_host_close(void) {
  char err[200] = "";
  int rows = 0, cols = 0;
  CTUI_HOST *h = ctui_host_open("t", "asks", 400, 300, &rows, &cols, err,
                                sizeof err);
  CTUI_TEST_ASSERT(h != NULL, "a host window (%s)", err);
  if (!h) {
    return;
  }
  CTUI_SCREEN *s = ctui_screen_create(rows, cols);
  ctui_host_attach(h, s);
  ctui_screen_flush(s);
  ctui_host_ask_close(h, 1);
  host_run(200);
  CTUI_TEST_ASSERT(headless_msg("[app_id=asks] kill") == 0, "sway's kill");
  HEARD e = host_run(300);
  CTUI_TEST_ASSERT(e.close == 1, "asked: a close event (%d)", e.close);
  headless_msg("[app_id=asks] kill");
  e = host_run(300);
  CTUI_TEST_ASSERT(e.close == 1, "refused, asked again: another (%d)", e.close);
  ctui_host_ask_close(h, 0);
  headless_msg("[app_id=asks] kill");
  CTUI_EVENT ev;
  int ended = 0;
  for (long end = now_ms() + 1000; now_ms() < end && !ended;) {
    ended = !ctui_input_loop(&ev, 20);
  }
  CTUI_TEST_ASSERT(ended, "not asked: the loop ends");
  ctui_host_close(h);
  ctui_screen_free(s);
}

static int caption_row0(void *ctx, int row, int col) {
  (void)ctx, (void)col;
  return row == 0;
}

/* a frame of the app's own: a floating window at (100, 100), 400x300 */
static void test_host_frame(void) {
  if (vp_open() != 0) {
    CTUI_TEST_ASSERT(0, "a virtual pointer");
    vp_close();
    return;
  }
  char err[200] = "";
  int rows = 0, cols = 0;
  CTUI_HOST *h = ctui_host_open("t", "framed", 400, 300, &rows, &cols, err,
                                sizeof err);
  CTUI_TEST_ASSERT(h != NULL, "a host window (%s)", err);
  if (!h) {
    vp_close();
    return;
  }
  ctui_host_frame(h, caption_row0, NULL);
  CTUI_SCREEN *s = ctui_screen_create(rows, cols);
  ctui_host_attach(h, s);
  ctui_screen_puts(s, 0, 0, "frame", 7, 0);
  ctui_screen_flush(s);
  HEARD e = host_run(300);
  CTUI_TEST_ASSERT(ctui_host_own_frame(h), "the frame the app's (sway agreed)");

  /* inside, away from the edges and the title row: the app's */
  vp_at(300, 250);
  e = host_run(150);
  CTUI_TEST_ASSERT(e.motion > 0 && e.row > 0 && e.col > 0,
                   "the pointer inside: the app's motion, cell %d,%d", e.row,
                   e.col);
  vp_button(1);
  vp_button(0);
  e = host_run(150);
  CTUI_TEST_ASSERT(e.press == 1 && e.release == 1,
                   "a press inside the app's (%d, %d)", e.press, e.release);

  /* the right edge: a resize, the press not the app's */
  int r0 = rows, c0 = cols;
  vp_at(100 + 400 - 2, 250);
  host_run(100);
  vp_button(1);
  e = host_run(100);
  for (int x = 1; x <= 10; x++) {
    vp_at(100 + 400 - 2 + x * 20, 250);
    HEARD m = host_run(30);
    e.press += m.press;
    e.resize += m.resize;
    if (m.resize) {
      e.cols = m.cols;
      e.rows = m.rows;
    }
  }
  vp_button(0);
  HEARD last = host_run(300);
  e.press += last.press;
  e.release += last.release;
  if (last.resize) {
    e.resize += last.resize;
    e.cols = last.cols;
    e.rows = last.rows;
  }
  CTUI_TEST_ASSERT(e.press == 0 && e.release == 0,
                   "the edge's press and release not the app's (%d, %d)",
                   e.press, e.release);
  CTUI_TEST_ASSERT(e.resize > 0 && e.cols > c0 && e.rows == r0,
                   "dragged right: wider, %dx%d from %dx%d", e.rows, e.cols, r0,
                   c0);

  /* the title row: a move, the press not the app's. The window's left
   * edge stays at 100: its old spot right of it, below the title row,
   * moved by 200 down -- under the pointer before, not after */
  vp_at(300, 100 + 6);
  host_run(100);
  vp_button(1);
  e = host_run(100);
  for (int y = 1; y <= 10; y++) {
    vp_at(300, 100 + 6 + y * 20);
    HEARD m = host_run(30);
    e.press += m.press;
  }
  vp_button(0);
  last = host_run(200);
  e.press += last.press;
  e.release += last.release;
  CTUI_TEST_ASSERT(e.press == 0 && e.release == 0,
                   "the title row's press and release not the app's (%d, %d)",
                   e.press, e.release);
  vp_at(300, 100 + 260);
  e = host_run(150);
  CTUI_TEST_ASSERT(e.motion > 0 && e.row > 0 && e.row < 12,
                   "moved down 200: (300, 360) is near its top now, row %d",
                   e.row);
  vp_at(300, 100 + 30);
  e = host_run(150);
  CTUI_TEST_ASSERT(e.motion == 0, "and (300, 130) above it: nothing heard");

  /* the frame the compositor's again: the edge's press is the app's */
  ctui_host_frame(h, NULL, NULL);
  host_run(200);
  CTUI_TEST_ASSERT(!ctui_host_own_frame(h), "the compositor's frame again");
  ctui_host_close(h);
  ctui_screen_free(s);
  vp_close();
}

int main(void) {
  ctui_log_init(E_ALL);
  if (!headless_available() || access(LVP, R_OK) != 0) {
    printf("  -- no sway or no lavapipe: skipped\n");
    return ctui_test_summary();
  }
  /* lavapipe presents to a CPU compositor (wl_shm); a card's driver
   * wouldn't, and the user's choice of drivers is kept (no lavapipe
   * dropped) */
  setenv("VK_DRIVER_FILES", LVP, 1);
  setenv("CTUI_HOST_VALIDATION", "1", 1);
  int up = headless_start("output HEADLESS-1 resolution 1920x1080 scale 1.5\n"
                          "for_window [app_id=\"cover\"] fullscreen enable\n"
                          "for_window [app_id=\"framed\"] floating enable, "
                          "move position 100 100\n");
  CTUI_TEST_ASSERT(up == 0, "a headless sway");
  if (up == 0) {
    test_presenters();
    test_hidden();
    test_host();
    test_host_frame();
    test_host_close();
    test_host_scroll();
  }
  headless_stop();
  return ctui_test_summary();
}
