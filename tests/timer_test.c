/* Exercises core/timer.c's real registry -- ctui_timer_register_synchronized()
 * and ctui_timer_register() wired through ctui_timer_tick() exactly like
 * ctui_app_run() calls it, driven by real wall-clock sleeps (ctui_timer_tick()
 * reads CLOCK_MONOTONIC internally, so there's no shortcut around actually
 * waiting). Proves: two widgets sharing a synchronized duration always fire
 * together, and an independent widget on a different duration fires on its
 * own schedule, decoupled from any group. See tools/ctui_test.h's header
 * comment for what this harness can/can't reach. */

/* must precede every #include -- nanosleep() is POSIX, not C11 (see
 * core/term.c's identical comment for why this has to come before the
 * first system header, even a transitive one). */
#define _POSIX_C_SOURCE 200809L

#include "ctui.h"

#include "ctui_test.h"

#include <time.h>

typedef struct {
  int fire_count;
} COUNTER;

static int handle_timer(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)ev;
  COUNTER *c = self->widget_data;
  c->fire_count++;
  return 1;
}

static void noop_render(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp) {
  (void)self;
  (void)comp;
}

static void sleep_ms(int ms) {
  struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000};
  nanosleep(&ts, NULL);
}

static CTUI_TIMER *g_self_cancel;

static int handle_cancel_self(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  handle_timer(self, ev);
  ctui_timer_cancel(g_self_cancel);
  return 1;
}

static void test_cancel(int rows, int cols) {
  COUNTER a = {0}, b = {0}, c = {0};
  CTUI_WIDGET widget_a = ctui_widget_make(0, 0, 1, 1, &a, noop_render, NULL);
  CTUI_WIDGET widget_b = ctui_widget_make(0, 0, 1, 1, &b, noop_render, NULL);
  CTUI_WIDGET widget_c = ctui_widget_make(0, 0, 1, 1, &c, noop_render, NULL);
  CTUI_WIDGET *widgets[] = {&widget_a};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 1, rows, cols);

  CTUI_TIMER *ta = ctui_timer_register_synchronized(40, &widget_a,
                                                    handle_timer);
  CTUI_TIMER *tb = ctui_timer_register_synchronized(40, &widget_b,
                                                    handle_timer);
  g_self_cancel = ctui_timer_register(40, &widget_c, handle_cancel_self);

  ctui_timer_cancel(ta);
  sleep_ms(60);
  ctui_timer_tick();
  CTUI_TEST_ASSERT(a.fire_count == 0 && b.fire_count == 1,
                   "cancelling one synchronized member leaves the rest of "
                   "its group firing");
  CTUI_TEST_ASSERT(c.fire_count == 1,
                   "a timer that cancels itself from its own handler still "
                   "completes that firing");

  sleep_ms(60);
  ctui_timer_tick();
  CTUI_TEST_ASSERT(c.fire_count == 1 && b.fire_count == 2,
                   "...and never fires again");

  ctui_timer_cancel(tb);
  CTUI_TEST_ASSERT(ctui_timer_ms_until_due() == -1,
                   "cancelling a group's last member drops the group, so "
                   "there's no deadline left at all");
  ctui_app_free(&app);
}

/* ctui_timer_frame(): one more frame, asked for from a render */
static void test_frame(void) {
  ctui_timer_reset();
  CTUI_TEST_ASSERT(ctui_timer_ms_until_due() == -1 && !ctui_timer_tick(),
                   "nothing asked: no deadline, no change");
  ctui_timer_frame(50);
  ctui_timer_frame(5); /* the earlier wins */
  long due = ctui_timer_ms_until_due();
  CTUI_TEST_ASSERT(due >= 0 && due <= 5, "a frame in 5 ms: due in %ld", due);
  struct timespec ts = {0, 8000000};
  nanosleep(&ts, NULL);
  CTUI_TEST_ASSERT(ctui_timer_tick() == 1 && ctui_timer_tick() == 0 &&
                       ctui_timer_ms_until_due() == -1,
                   "past it: one tick reports a change, then it's gone");
}

/* the ease a list's view glides by (core/glide.h), on a fixed clock */
static void test_glide(void) {
  CTUI_GLIDE g = {0};
  uint64_t t = 1000000000ull, ms = 1000000ull;
  int row, dy;
  CTUI_TEST_ASSERT(!ctui_glide_follow_at(&g, 10, 20, 5, t, &row, &dy) &&
                       row == 10 && dy == 0,
                   "the first frame lands where the view is");
  int moving = ctui_glide_follow_at(&g, 13, 20, 5, t + 7 * ms, &row, &dy);
  CTUI_TEST_ASSERT(moving && row == 10 && dy == 0,
                   "3 rows on: it starts from where it was this frame");
  ctui_glide_follow_at(&g, 13, 20, 5, t + 32 * ms, &row, &dy);
  CTUI_TEST_ASSERT(row == 11 && dy == 18 && g.moving,
                   "25 ms (one time constant) on: 63 %% of 60 px, row 11 "
                   "drawn 18 px up (%d, %d)",
                   row, dy);
  int steps = 0;
  for (uint64_t now = t + 39 * ms;
       ctui_glide_follow_at(&g, 13, 20, 5, now, &row, &dy); now += 7 * ms) {
    steps++;
  }
  CTUI_TEST_ASSERT(row == 13 && dy == 0 && steps < 20,
                   "then there, settled (%d steps)", steps);
  ctui_glide_follow_at(&g, 12, 20, 5, t + 400 * ms, &row, &dy);
  ctui_glide_follow_at(&g, 12, 20, 5, t + 407 * ms, &row, &dy);
  CTUI_TEST_ASSERT(row == 12 && dy > 0 && dy < 20,
                   "back up a row: drawn from the row above, the pixels up "
                   "(%d, %d)",
                   row, dy);
  CTUI_TEST_ASSERT(
      !ctui_glide_follow_at(&g, 100, 20, 5, t + 414 * ms, &row, &dy) &&
          row == 100 && dy == 0,
      "past `far` rows: lands at once");
  CTUI_TEST_ASSERT(!ctui_glide_follow_at(&g, 7, 0, 5, t, &row, &dy) &&
                       row == 7 && dy == 0,
                   "no pixel size: the row itself");
  ctui_glide_reset(&g);
  CTUI_TEST_ASSERT(!ctui_glide_follow_at(&g, 3, 20, 5, t, &row, &dy) &&
                       row == 3,
                   "reset: lands again");
}

int main(void) {
  ctui_log_init(E_ALL);

  int rows = 24, cols = 80;
  CTUI_SCREEN *screen = ctui_screen_create(rows, cols);

  COUNTER a = {0}, b = {0}, c = {0};
  CTUI_WIDGET widget_a = ctui_widget_make(0, 0, 1, 1, &a, noop_render, NULL);
  CTUI_WIDGET widget_b = ctui_widget_make(0, 0, 1, 1, &b, noop_render, NULL);
  CTUI_WIDGET widget_c = ctui_widget_make(0, 0, 1, 1, &c, noop_render, NULL);

  CTUI_WIDGET *widgets[] = {&widget_a, &widget_b, &widget_c};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 3, rows, cols);

  /* a and b share an 80ms synchronized group; c is independent at 150ms */
  ctui_timer_register_synchronized(80, &widget_a, handle_timer);
  ctui_timer_register_synchronized(80, &widget_b, handle_timer);
  ctui_timer_register(150, &widget_c, handle_timer);

  CTUI_TEST_ASSERT(a.fire_count == 0 && b.fire_count == 0 && c.fire_count == 0,
                   "nothing fires before any time has passed");

  sleep_ms(110);
  ctui_timer_tick();
  CTUI_TEST_ASSERT(a.fire_count == 1 && b.fire_count == 1,
                   "synchronized group fires both members together once "
                   "past its 80ms deadline");
  CTUI_TEST_ASSERT(c.fire_count == 0,
                   "independent 150ms timer hasn't fired yet at ~110ms");

  sleep_ms(90); /* ~200ms total; group's 2nd deadline is ~110+80=190ms,
                 * rescheduled from its actual (slightly late) first fire
                 * rather than the ideal 160ms mark -- see ctui_timer_tick()'s
                 * "next_fire_ms = now + duration_ms" rescheduling */
  ctui_timer_tick();
  CTUI_TEST_ASSERT(c.fire_count == 1,
                   "independent timer fires on its own 150ms schedule, "
                   "decoupled from the synchronized group");
  CTUI_TEST_ASSERT(a.fire_count == 2 && b.fire_count == 2,
                   "synchronized group has fired a second time in lockstep "
                   "by ~200ms");

  ctui_app_free(&app);
  test_cancel(rows, cols);
  test_frame();
  test_glide();
  ctui_screen_free(screen);
  return ctui_test_summary();
}
