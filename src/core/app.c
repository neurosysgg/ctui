/* must precede every #include -- clock_gettime() is POSIX, not C11 (the
 * frame cap's clock; timer.c's comment) */
#define _POSIX_C_SOURCE 200809L
#include "app.h"

#include "ctui_internal.h"
#include "gfx.h"
#include "input.h"
#include "io.h"
#include "log.h"
#include "profile.h"
#include "timer.h"

#include <stdlib.h>
#include <time.h>

CTUI_APP *ctui_g_app = NULL;

/* the three tiers every widget supports by default (ctui_widget_make()) --
 * always satisfiable regardless of ctui_g_gfx_mode, since ctui_screen_flush()
 * degrades a cell's own color_mode to whatever ANSI codes fit, independent
 * of what got negotiated (see GFX_DESIGN.md's "Resolved open questions").
 * Masking these out of a widget's declared supported_gfx_modes before
 * checking against ctui_g_gfx_mode is what makes the ctui_app_init() gfx check
 * below a no-op for ordinary text widgets -- it only ever actually fires
 * for a widget that opted into a specific non-degradable protocol (e.g.
 * CTUI_GFX_KITTY) via ctui_widget_set_gfx_renderer(). */
#define CTUI_GFX_TEXT_TIERS \
  (CTUI_GFX_ANSI16 | CTUI_GFX_ANSI256 | CTUI_GFX_TRUECOLOR)

int ctui_app_init(CTUI_APP *app, CTUI_WIDGET **widgets, int count, int rows,
                  int cols) {
  app->widgets = widgets;
  app->count = count;
  app->comp = ctui_compositor_create(rows, cols);
  app->handlers = NULL;
  app->handler_count = 0;
  app->handler_cap = 0;
  app->quit_on_esc = 1;
  app->quit_requested = 0;
  app->render_begin = NULL;
  app->rendered = NULL;
  app->render_end = NULL;
  app->render_arg = NULL;
  app->frames = 0;
  ctui_g_app = app;
  ctui_timer_reset();
  ctui_io_reset();
  ctui_widget_gfx_reset();
  ctui_logf(E_INF,
            "[CTUI:APP] - app initialised @ tick %d (%d widgets, %dx%d "
            "compositor)\n",
            ctui_tick_advance(), count, cols, rows);

  /* only the top-level widgets[] passed in here get validated -- a
   * widget nested inside a CTUI_SPLIT/CTUI_GROUP isn't reachable from
   * this array at all (it lives in the split/group's own children/
   * members, discovered only once ctui_split_render()/
   * ctui_group_render() walk it at render time), so there's no hard-fail
   * check to make for it. That's fine: ctui_widget_dispatch_render()
   * (core/widget.c) -- the single place render-vs-gfx_render actually
   * gets decided, for top-level AND nested widgets alike -- falls back
   * to a mismatched widget's plain render() rather than drawing nothing,
   * so a nested gfx-mode widget degrades gracefully with no validation
   * needed. A *top-level* widget still gets the harder guarantee (a
   * startup failure, not a silent fallback) since it's central to the
   * app working at all, not an optional nested extra. */
  for (int i = 0; i < count; i++) {
    ctui_widget_init(widgets[i], app->comp);

    unsigned int required =
        widgets[i]->supported_gfx_modes & ~CTUI_GFX_TEXT_TIERS;
    if (required && !(required & ctui_g_gfx_mode)) {
      ctui_logf(E_ERR,
                "[CTUI:APP] - widget %p requires gfx mode 0x%x, but 0x%x "
                "was negotiated @ tick %d; no text fallback to degrade to, "
                "aborting init\n",
                (void *)widgets[i], required, ctui_g_gfx_mode,
                ctui_tick_advance());
      ctui_app_free(app);
      ctui_g_app = NULL;
      return -1;
    }
  }
  return 0;
}

void ctui_app_free(CTUI_APP *app) {
  ctui_logf(E_INF, "[CTUI:APP] - freeing app @ tick %d\n",
            ctui_tick_advance());
  free(app->handlers);
  app->handlers = NULL;
  app->handler_count = app->handler_cap = 0;
  ctui_timer_reset();
  ctui_io_reset();
  ctui_widget_gfx_reset();
  if (app->comp) {
    ctui_compositor_free(app->comp);
  }
  app->comp = NULL; /* freed again (after a failed init): nothing to do */
}

void ctui_app_render(CTUI_APP *app, CTUI_SCREEN *screen) {
  ctui_logf(E_INF, "[CTUI:APP] - render pass @ tick %d (%d widgets)\n",
            ctui_tick_advance(), app->count);
  ctui_compositor_clear(app->comp);
  app->comp->layers = ctui_screen_layers_drawn(screen);
  if (app->render_begin) {
    app->render_begin(app->render_arg);
  }
  for (int i = 0; i < app->count; i++) {
    CTUI_WIDGET *w = app->widgets[i];

    ctui_widget_tick_advance(w);
    ctui_logf(E_DBG,
              "[CTUI:WIDGET] - widget %p (x=%d, y=%d) pre-render @ "
              "widget-tick %d\n",
              (void *)w, w->x, w->y, w->ticks);

    /* routes through the one shared render-vs-gfx_render decision point
     * (core/widget.c) instead of calling w->render() directly -- a
     * gfx-mode match gets queued there for ctui_widget_flush_gfx() to
     * fire after this frame's flush, rather than drawn into the
     * compositor here (see that function's own docs for why the
     * ordering matters) */
    ctui_widget_dispatch_render(w, app->comp);

    ctui_widget_tick_advance(w);
    ctui_logf(E_DBG,
              "[CTUI:WIDGET] - widget %p (x=%d, y=%d) post-render @ "
              "widget-tick %d\n",
              (void *)w, w->x, w->y, w->ticks);
  }
  if (app->render_end) {
    app->render_end(app->comp, app->render_arg);
  }
  ctui_compositor_blit(app->comp, screen);
  app->frames++;
}

void ctui_app_resize(CTUI_APP *app, CTUI_SCREEN *screen, int rows, int cols) {
  ctui_logf(E_INF, "[CTUI:APP] - resize @ tick %d (%dx%d -> %dx%d)\n",
            ctui_tick_advance(), app->comp->cols, app->comp->rows, cols,
            rows);

  ctui_compositor_resize(app->comp, rows, cols);
  ctui_screen_resize(screen, rows, cols);

  /* rebind every widget (and re-run each one's optional layout() first, so
   * dynamic geometry reflows against the new size) before anything else
   * touches app->comp -- widgets with stale buf pointers from the freed
   * compositor would otherwise write into freed memory */
  for (int i = 0; i < app->count; i++) {
    ctui_widget_init(app->widgets[i], app->comp);
  }

  CTUI_RESIZE_EVENT_DATA resize_data = {.rows = rows, .cols = cols};
  CTUI_EVENT ev = {.type = CTUI_RESIZE_EVENT,
                   .scope = CTUI_EVENT_SCOPE_GLOBAL,
                   .ev_source = "terminal",
                   .event_data = &resize_data};
  ctui_handle_event(&ev);
}

/* the one full "a frame happened" unit -- render (diff into the
 * compositor), flush (compositor -> real ANSI/Kitty output), flush_gfx
 * (the deferred Phase 4 gfx_render() pass). ctui_app_run() needed this
 * exact trio at all three of its call sites (initial draw, post-resize,
 * post-event-change) already; factoring it out here also gives it one
 * shared measurement point instead of three separate ones to keep in
 * sync. The "app.frame" profile span is a rough, best-case
 * frames-per-second number once dumped (ctui_profile_dump(), core/
 * profile.h) -- resize the terminal, wait for the next dump, compare
 * across sizes. Best-case because it only covers actual render work, not
 * however long ctui_input_loop() spent idle waiting for the next event
 * in between -- an app that only redraws on change reads far below this
 * in practice, same as any "how fast COULD this run" benchmark number
 * differs from "how fast does this actually run." */
/* the pointer's motion and scrolling drawn at most every CTUI_APP_FRAME_MS
 * (start to start): a hi-res wheel or a touchpad at the mouse's report
 * rate, a stream of motion, is drawn together, the next frame asked for (ctui_timer_frame())
 * instead of drawn for each event -- about a 144 Hz display's rate, no one
 * sees more. Keys, clicks, I/O and timers draw at once, as before (a
 * harness reads their frame as soon as it's answered) */
#define CTUI_APP_FRAME_MS 7
static long g_frame_at;

static long frame_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* the pointer's motion and scrolling: what comes at its report rate */
static int streamed(const CTUI_EVENT *ev) {
  if (ev->type != CTUI_MOUSE_EVENT) {
    return 0;
  }
  const CTUI_MOUSE_EVENT_DATA *m = ev->event_data;
  return m->action == CTUI_MOUSE_MOTION || m->action == CTUI_MOUSE_SCROLL ||
         m->action == CTUI_MOUSE_SCROLL_UP ||
         m->action == CTUI_MOUSE_SCROLL_DOWN;
}

static void run_frame(CTUI_APP *app, CTUI_SCREEN *screen) {
  g_frame_at = frame_now_ms();
  CTUI_PROFILE_SPAN frame_span = ctui_profile_begin();
  ctui_app_render(app, screen);
  ctui_screen_flush(screen);
  ctui_widget_flush_gfx(app->comp);
  ctui_profile_end(frame_span, "app.frame");
}

void ctui_app_quit(void) {
  if (!ctui_g_app) {
    ctui_log(E_WRN, "[CTUI:APP] - quit requested with no app registered\n");
    return;
  }
  ctui_logf(E_INF, "[CTUI:APP] - quit requested @ tick %d\n",
            ctui_tick_advance());
  ctui_g_app->quit_requested = 1;
}

/* the run loop's body: events handled and frames drawn until the app
 * quits (ESC with quit_on_esc counts) or *done (NULL: never) is set */
static void loop(CTUI_APP *app, CTUI_SCREEN *screen, int tick_ms,
                 const volatile int *done) {
  CTUI_EVENT ev;
  ev.scope = CTUI_EVENT_SCOPE_GLOBAL;

  while (!app->quit_requested && !(done && *done) &&
         ctui_input_loop(&ev, tick_ms)) {
    if (ev.type == CTUI_RESIZE_EVENT) {
      CTUI_RESIZE_EVENT_DATA *resize_data = ev.event_data;
      ctui_app_resize(app, screen, resize_data->rows, resize_data->cols);
      run_frame(app, screen);
      continue;
    }

    if (ev.type == CTUI_KEYPRESS_EVENT && app->quit_on_esc) {
      CTUI_KEYPRESS_EVENT_DATA *kp_data = ev.event_data;
      if (kp_data->type == CTUI_KEY_ESC) {
        ctui_logf(E_INF,
                  "[CTUI:APP] - ESC received @ tick %d, breaking run loop\n",
                  ctui_tick_advance());
        /* an outer run (around ctui_app_run_until()'s) ends too */
        app->quit_requested = 1;
        break;
      }
    }

    int changed;
    if (ev.type == CTUI_IO_EVENT) {
      changed = ctui_io_dispatch(&ev);
    } else if (ev.type == CTUI_TIMER_EVENT) {
      /* just the loop waking for a deadline -- ctui_timer_tick() below
       * does the actual firing, straight to each timer's own handler */
      changed = 0;
    } else {
      changed = ctui_handle_event(&ev);
    }
    if (ctui_timer_tick()) {
      changed = 1;
    }
    if (changed) {
      const long since = frame_now_ms() - g_frame_at;
      if (streamed(&ev) && since >= 0 && since < CTUI_APP_FRAME_MS) {
        ctui_timer_frame((int)(CTUI_APP_FRAME_MS - since));
      } else {
        run_frame(app, screen);
      }
    }
  }
}

void ctui_app_run(CTUI_APP *app, CTUI_SCREEN *screen, int tick_ms) {
  ctui_logf(E_INF, "[CTUI:APP] - run loop starting @ tick %d (tick_ms=%d)\n",
            ctui_tick_advance(), tick_ms);
  run_frame(app, screen);
  app->quit_requested = 0;
  loop(app, screen, tick_ms, NULL);
  ctui_logf(E_INF, "[CTUI:APP] - run loop exited @ tick %d\n",
            ctui_tick_advance());
}

int ctui_app_run_until(CTUI_APP *app, CTUI_SCREEN *screen, int tick_ms,
                       const volatile int *done) {
  ctui_logf(E_DBG, "[CTUI:APP] - nested run loop @ tick %d\n",
            ctui_tick_advance());
  /* what asked for it (a dialog opened) is shown before waiting */
  run_frame(app, screen);
  loop(app, screen, tick_ms, done);
  return *done != 0;
}
