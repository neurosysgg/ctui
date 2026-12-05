/* Exercises core/event.c's registry semantics directly -- multiple handlers
 * on the same (source, type) all fire, in registration order; a mismatched
 * source or type is skipped; ctui_handle_event()'s return aggregates via
 * OR across every matching handler, not just the last one. menu_status_test
 * already proves a real single-handler wiring works end to end; this covers
 * the registry mechanics that test doesn't exercise. Also covers the
 * enum-to-string helpers and the "no app yet" rejection paths in
 * ctui_event_register()/ctui_handle_event() -- only reachable before any
 * ctui_app_init() call has run in this process, since ctui_g_app has no public
 * way to be unset afterward.
 *
 * test_bubble() covers EVENT_DESIGN.md's CTUI_EVENT_SCOPE_BUBBLE: a
 * handler registered on one CTUI_SPLIT child never fires for its sibling
 * (the two-instance disambiguation problem), a handler registered on the
 * split itself fires when the event bubbles up from an active child, that
 * same ancestor handler is pruned once the child is no longer active
 * (split->count shrinks), the child's OWN handler still fires regardless
 * (bubbling never gates the widget it's currently on, only whether the
 * walk continues past it), and a BUBBLE-scope event with no origin is
 * dropped rather than crashing.
 *
 * test_pointer() covers ctui_pointer_shape(): two widgets sharing the
 * terminal each claim the pointer's shape over their own cells during a
 * mouse event; the claim of the one under the pointer is what's settled,
 * no claim settles the default, and outside a mouse event a claim is
 * taken at once. */
#include "ctui.h"

#include "ctui_test.h"

#include <string.h>

static void test_enum_names(void) {
  for (CTUI_KEYTYPE t = CTUI_KEY_NONE; t <= CTUI_KEY_CHAR; t++) {
    CTUI_TEST_ASSERT(strcmp(ctui_keytype_name(t), "UNKNOWN") != 0,
                     "ctui_keytype_name(%d) has a real name, not the "
                     "UNKNOWN fallback",
                     t);
  }
  for (CTUI_EVENTTYPE t = CTUI_KEYPRESS_EVENT; t <= CTUI_DUMMY_EVENT; t++) {
    CTUI_TEST_ASSERT(strcmp(ctui_eventtype_name(t), "UNKNOWN") != 0,
                     "ctui_eventtype_name(%d) has a real name, not the "
                     "UNKNOWN fallback",
                     t);
  }
}

static void noop_render(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp) {
  (void)self;
  (void)comp;
}

static int should_not_fire_before_init(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  CTUI_TEST_ASSERT(0, "a handler registered before ctui_app_init() must "
                      "never fire -- registration itself should have been "
                      "dropped");
  return 1;
}

static void test_no_app_yet(void) {
  CTUI_WIDGET w = ctui_widget_make(0, 0, 1, 1, NULL, noop_render, NULL);

  /* no ctui_app_init() has run yet in this process -- ctui_g_app is still NULL,
   * so both of these must reject-and-log rather than crash or silently
   * succeed */
  ctui_event_register("src", CTUI_VALUE_CHANGED_EVENT, &w,
                      should_not_fire_before_init);

  CTUI_EVENT ev = {.type = CTUI_VALUE_CHANGED_EVENT,
                   .scope = CTUI_EVENT_SCOPE_GLOBAL,
                   .ev_source = "src",
                   .event_data = NULL};
  int changed = ctui_handle_event(&ev);
  CTUI_TEST_ASSERT(changed == 0,
                   "handle_event() with no app registered yet returns 0 "
                   "and dispatches nothing (the registration above was "
                   "dropped, not queued)");
}

static char fire_order[8];
static int fire_len = 0;

static int handler_a(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  fire_order[fire_len++] = 'a';
  return 0;
}

static int handler_b(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  fire_order[fire_len++] = 'b';
  return 1;
}

static int handler_should_not_fire(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  fire_order[fire_len++] = '!';
  return 1;
}

static int handler_on_a(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  fire_order[fire_len++] = 'A';
  return 0;
}

static int handler_on_b(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  fire_order[fire_len++] = 'B';
  return 0;
}

static int handler_on_split(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  fire_order[fire_len++] = 'S';
  return 1;
}

/* CTUI_EVENT_SCOPE_BUBBLE, per EVENT_DESIGN.md: a real CTUI_SPLIT with two
 * children, wired up exactly like an app would (ctui_widget_init() runs
 * ctui_split_layout() via the split widget's own .layout, setting each
 * active child's ->parent and the split's ->is_active_child -- nothing
 * test-only about this wiring). */
static void test_bubble(CTUI_APP *app) {
  CTUI_WIDGET child_a = ctui_widget_make(0, 0, 1, 1, NULL, noop_render, NULL);
  CTUI_WIDGET child_b = ctui_widget_make(0, 0, 1, 1, NULL, noop_render, NULL);
  CTUI_WIDGET *split_children[] = {&child_a, &child_b};
  CTUI_SPLIT split_data = {
      .mode = CTUI_SPLIT_H, .children = split_children, .count = 2};
  CTUI_WIDGET split_widget = ctui_widget_make(
      0, 0, 10, 10, &split_data, ctui_split_render, ctui_split_layout);

  ctui_widget_init(&split_widget, app->comp);
  CTUI_TEST_ASSERT(
      child_a.parent == &split_widget && child_b.parent == &split_widget,
      "ctui_split_layout() sets every active child's parent to the "
      "split's own widget");

  ctui_event_register("src", CTUI_VALUE_CHANGED_EVENT, &child_a,
                      handler_on_a);
  ctui_event_register("src", CTUI_VALUE_CHANGED_EVENT, &child_b,
                      handler_on_b);
  ctui_event_register("src", CTUI_VALUE_CHANGED_EVENT, &split_widget,
                      handler_on_split);

  fire_len = 0;
  CTUI_EVENT ev = {.type = CTUI_VALUE_CHANGED_EVENT,
                   .scope = CTUI_EVENT_SCOPE_BUBBLE,
                   .ev_source = "src",
                   .event_data = NULL,
                   .origin = &child_a};
  int changed = ctui_handle_event(&ev);
  CTUI_TEST_ASSERT(
      fire_len == 2 && fire_order[0] == 'A' && fire_order[1] == 'S',
      "bubbling from child_a fires child_a's own handler then the "
      "ancestor split's, in that order, and never fires sibling "
      "child_b's handler -- the two-instance disambiguation bubbling "
      "exists for");
  CTUI_TEST_ASSERT(changed == 1,
                   "handle_event() aggregates BUBBLE-scope handler "
                   "returns the same way it does for GLOBAL");

  /* child_b (split_children[1]) drops out of the active set; its cached
   * ->parent is left untouched (Design's Phase 3: nothing eagerly clears
   * it, the active check re-evaluates split->count/children live) */
  split_data.count = 1;
  fire_len = 0;
  CTUI_EVENT ev2 = {.type = CTUI_VALUE_CHANGED_EVENT,
                    .scope = CTUI_EVENT_SCOPE_BUBBLE,
                    .ev_source = "src",
                    .event_data = NULL,
                    .origin = &child_b};
  ctui_handle_event(&ev2);
  CTUI_TEST_ASSERT(
      fire_len == 1 && fire_order[0] == 'B',
      "child_b's own handler still fires even though it's no longer an "
      "active split child -- pruning only blocks the walk from reaching "
      "further ancestors, never the origin itself");

  CTUI_EVENT no_origin = {.type = CTUI_VALUE_CHANGED_EVENT,
                          .scope = CTUI_EVENT_SCOPE_BUBBLE,
                          .ev_source = "src",
                          .event_data = NULL,
                          .origin = NULL};
  fire_len = 0;
  changed = ctui_handle_event(&no_origin);
  CTUI_TEST_ASSERT(changed == 0 && fire_len == 0,
                   "a BUBBLE-scope event with no origin is dropped "
                   "(reject-and-log), not dispatched");
}

static CTUI_WIDGET *g_unreg_x, *g_unreg_y;
static int g_x_runs, g_y_runs;

static int handler_unregisters(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)ev;
  g_x_runs++;
  ctui_event_unregister(self);
  ctui_event_unregister(g_unreg_y);
  return 1;
}

static int handler_counts_y(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  g_y_runs++;
  return 1;
}

static void test_unregister(void) {
  CTUI_WIDGET x = ctui_widget_make(0, 0, 1, 1, NULL, noop_render, NULL);
  CTUI_WIDGET y = ctui_widget_make(0, 0, 1, 1, NULL, noop_render, NULL);
  g_unreg_x = &x;
  g_unreg_y = &y;
  ctui_event_register("unreg", CTUI_VALUE_CHANGED_EVENT, &x,
                      handler_unregisters);
  ctui_event_register("unreg", CTUI_VALUE_CHANGED_EVENT, &y,
                      handler_counts_y);

  CTUI_EVENT ev = {.type = CTUI_VALUE_CHANGED_EVENT,
                   .scope = CTUI_EVENT_SCOPE_GLOBAL,
                   .ev_source = "unreg"};
  ctui_handle_event(&ev);
  CTUI_TEST_ASSERT(g_x_runs == 1 && g_y_runs == 0,
                   "unregistering mid-dispatch takes effect immediately: y, "
                   "registered after x and removed by x's handler, never "
                   "runs in that same dispatch");

  int changed = ctui_handle_event(&ev);
  CTUI_TEST_ASSERT(changed == 0 && g_x_runs == 1 && g_y_runs == 0,
                   "neither removed widget fires on later dispatches");

  ctui_event_register("unreg", CTUI_VALUE_CHANGED_EVENT, &y,
                      handler_counts_y);
  ctui_handle_event(&ev);
  CTUI_TEST_ASSERT(g_y_runs == 1,
                   "a widget can register again after being unregistered "
                   "(the compacted registry still accepts new entries)");
  ctui_event_unregister(&y);
}

/* two widgets side by side: the left one's cells take a hand, the right
 * one's an I-beam; each claims only where the pointer is over it */
static CTUI_WIDGET *g_left, *g_right;

static int claim_left(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  CTUI_MOUSE_EVENT_DATA *m = ev->event_data;
  if (ctui_widget_contains(self, m->row, m->col)) {
    ctui_pointer_shape("pointer");
  }
  return 0;
}

static int claim_right(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  CTUI_MOUSE_EVENT_DATA *m = ev->event_data;
  if (ctui_widget_contains(self, m->row, m->col)) {
    ctui_pointer_shape("text");
  }
  return 0;
}

static void motion_at(int row, int col) {
  CTUI_MOUSE_EVENT_DATA m = {.action = CTUI_MOUSE_MOTION,
                             .button = -1,
                             .row = row,
                             .col = col,
                             .px = -1,
                             .py = -1};
  CTUI_EVENT ev = {.type = CTUI_MOUSE_EVENT,
                   .scope = CTUI_EVENT_SCOPE_GLOBAL,
                   .ev_source = "input",
                   .event_data = &m};
  ctui_handle_event(&ev);
}

static int g_heard;
static char g_heard_name[32];
static void heard_shape(void *ctx, const char *name) {
  (void)ctx;
  g_heard++;
  snprintf(g_heard_name, sizeof g_heard_name, "%s", name);
}

static void test_pointer(void) {
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "default") == 0,
                   "the pointer starts as the default arrow");
  ctui_event_register("input", CTUI_MOUSE_EVENT, g_left, claim_left);
  ctui_event_register("input", CTUI_MOUSE_EVENT, g_right, claim_right);
  motion_at(0, 1);
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "pointer") == 0,
                   "over the left widget: its hand, though the right "
                   "widget's handler ran after it");
  motion_at(0, 6);
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "text") == 0,
                   "over the right one: its I-beam");
  motion_at(5, 5);
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "default") == 0,
                   "over neither: nobody claims it, the default");
  ctui_pointer_shape("wait");
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "wait") == 0,
                   "outside a mouse event: taken at once");
  ctui_pointer_shape(NULL);
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "default") == 0,
                   "NULL: the default");
  /* a sink instead of the terminal (an app drawn by a host): every
   * settled change, no mouse reporting needed */
  ctui_pointer_set_sink(heard_shape, NULL);
  motion_at(0, 1);
  motion_at(0, 2);
  motion_at(0, 6);
  CTUI_TEST_ASSERT(g_heard == 2 && strcmp(g_heard_name, "text") == 0,
                   "a sink hears each change once (%d, %s)", g_heard,
                   g_heard_name);
  ctui_pointer_set_sink(NULL, NULL);
  motion_at(5, 5);
  CTUI_TEST_ASSERT(g_heard == 2, "unset: it hears no more");
  ctui_event_unregister(g_left);
  ctui_event_unregister(g_right);
}

static void test_scroll_clicks(void) {
  int acc = 0;
  int a = ctui_scroll_clicks(&acc, 15);
  int b = ctui_scroll_clicks(&acc, 100);
  int c = ctui_scroll_clicks(&acc, 5);
  CTUI_TEST_ASSERT(a == 0 && b == 0 && c == 1 && acc == 0,
                   "scroll clicks: eighths add up to a click");
  a = ctui_scroll_clicks(&acc, 300);
  CTUI_TEST_ASSERT(a == 2 && acc == 60, "two and a half: two, a half kept");
  a = ctui_scroll_clicks(&acc, -100);
  CTUI_TEST_ASSERT(a == 0 && acc == -100,
                   "turned round: the old way's rest dropped");
  a = ctui_scroll_clicks(&acc, -20);
  CTUI_TEST_ASSERT(a == -1 && acc == 0, "a click up");

  CTUI_MOUSE_EVENT_DATA m = {.action = CTUI_MOUSE_SCROLL, .scroll_y = 30};
  a = ctui_scroll_lines(&acc, &m, 3);
  m.scroll_y = 15;
  b = ctui_scroll_lines(&acc, &m, 3);
  m.scroll_y = 120;
  c = ctui_scroll_lines(&acc, &m, 3);
  CTUI_TEST_ASSERT(a == 0 && b == 1 && c == 3 && acc == 15,
                   "scroll lines: one per 40, a click three (%d %d %d)", a, b,
                   c);
  m.action = CTUI_MOUSE_SCROLL_UP;
  a = ctui_scroll_lines(&acc, &m, 3);
  m.action = CTUI_MOUSE_PRESS;
  b = ctui_scroll_lines(&acc, &m, 3);
  CTUI_TEST_ASSERT(a == -3 && b == 0,
                   "a terminal's click up: three; a press: 0");
}

int main(void) {
  ctui_log_init(E_ALL);
  test_scroll_clicks();

  test_enum_names();
  test_no_app_yet();

  int rows = 10, cols = 10;
  CTUI_WIDGET w = ctui_widget_make(0, 0, 1, 1, NULL, noop_render, NULL);
  CTUI_WIDGET *widgets[] = {&w};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 1, rows, cols);

  ctui_event_register("src", CTUI_VALUE_CHANGED_EVENT, &w, handler_a);
  ctui_event_register("src", CTUI_VALUE_CHANGED_EVENT, &w, handler_b);
  ctui_event_register("other-src", CTUI_VALUE_CHANGED_EVENT, &w,
                      handler_should_not_fire);
  ctui_event_register("src", CTUI_TICK_EVENT, &w, handler_should_not_fire);

  CTUI_EVENT ev = {.type = CTUI_VALUE_CHANGED_EVENT,
                   .scope = CTUI_EVENT_SCOPE_GLOBAL,
                   .ev_source = "src",
                   .event_data = NULL};
  int changed = ctui_handle_event(&ev);

  CTUI_TEST_ASSERT(fire_len == 2 && fire_order[0] == 'a' &&
                       fire_order[1] == 'b',
                   "both handlers registered for (\"src\", "
                   "VALUE_CHANGED) fire, in registration order");
  CTUI_TEST_ASSERT(changed == 1,
                   "handle_event() returns 1 if ANY matching handler "
                   "returned 1, even though handler_a (fired first) "
                   "returned 0");

  fire_len = 0;
  CTUI_EVENT mismatched_source = {.type = CTUI_VALUE_CHANGED_EVENT,
                                  .scope = CTUI_EVENT_SCOPE_GLOBAL,
                                  .ev_source = "unregistered",
                                  .event_data = NULL};
  changed = ctui_handle_event(&mismatched_source);
  CTUI_TEST_ASSERT(fire_len == 0 && changed == 0,
                   "no handler fires for a source nothing registered "
                   "under");

  test_bubble(&app);
  test_unregister();

  CTUI_WIDGET left = ctui_widget_make(0, 0, 5, 1, NULL, noop_render, NULL);
  CTUI_WIDGET right = ctui_widget_make(5, 0, 5, 1, NULL, noop_render, NULL);
  g_left = &left;
  g_right = &right;
  test_pointer();

  ctui_app_free(&app);
  return ctui_test_summary();
}
