#define _POSIX_C_SOURCE 200809L /* nanosleep() */
/* CTUI_TABLE (widgets/table.h): columns (fixed, shared, right-aligned),
 * the header's sort mark, the cursor and scrolling, marks, mouse, and the
 * value-changed events it emits. */
#include "ctui.h"
#include "widgets/table.h"

#include "ctui_test.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static const char *names[] = {"alpha", "beta",  "gamma", "delta",
                              "eps",   "zeta",  "eta",   "theta",
                              "iota",  "kappa", "lambda"};
#define N (int)(sizeof names / sizeof *names)
static int calls; /* cell() calls: only the visible rows */
static int span_row = -1, span_asked_col1;
static char got[32];
static int got_row;

static const char *cell(void *ctx, int row, int col, char *scratch,
                        size_t cap) {
  (void)ctx;
  calls++;
  if (row == span_row) {
    span_asked_col1 |= col != 0;
    return "the gamma group, wide";
  }
  if (col == 0) {
    return names[row];
  }
  snprintf(scratch, cap, "%d", row * 100);
  return scratch;
}

static unsigned char row_fg(void *ctx, int row) {
  (void)ctx;
  return row == 1 ? CTUI_COLOR_RED : 0;
}

static int row_span(void *ctx, int row) {
  (void)ctx;
  return row == span_row;
}

static int on_value(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  CTUI_VALUE_CHANGED_EVENT_DATA *d = ev->event_data;
  snprintf(got, sizeof got, "%s", d->value);
  got_row = d->enabled;
  return 0;
}

/* a style's control hook: '#' down the bar, what was asked kept */
static CTUI_CONTROL bar_asked;
static int bar_row, bar_col, bar_declines;

static int draw_bar(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp, int row, int col,
                    int cols, const CTUI_CONTROL *c, unsigned char bg,
                    void *arg) {
  (void)cols;
  (void)arg;
  if (bar_declines) {
    return 0;
  }
  bar_asked = *c;
  bar_row = row;
  bar_col = col;
  for (int r = 0; r < c->rows; r++) {
    ctui_widget_putc(self, comp, row + r, col, '#', 0, bg);
  }
  return 1;
}

/* a hook taking the headers and the cursor row (the bar left to the
 * glyphs), each call kept */
static CTUI_CONTROL asked[8];
static int asked_row[8], asked_col[8], asked_cols[8], nasked;

static int draw_chrome(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp, int row,
                       int col, int cols, const CTUI_CONTROL *c,
                       unsigned char bg, void *arg) {
  (void)self, (void)comp, (void)bg, (void)arg;
  if (c->kind == CTUI_CONTROL_SCROLLBAR || nasked == 8) {
    return 0;
  }
  asked[nasked] = *c;
  asked_row[nasked] = row;
  asked_col[nasked] = col;
  asked_cols[nasked++] = cols;
  return 1;
}

/* an icon "@" + a space before column 0's text, on row 3 only */
static int icon(void *ctx, int row, int col, CTUI_WIDGET *self,
                CTUI_COMPOSITOR *comp, int line, int x, int w,
                const CTUI_CELL *pen) {
  (void)ctx, (void)w;
  if (col != 0 || row != 3) {
    return 0;
  }
  ctui_widget_putc_cell(self, comp, line, x, '@', pen);
  return 2;
}

static void click(CTUI_APP *app, CTUI_SCREEN *screen, int row, int col,
                  int button, CTUI_MOUSE_ACTION action) {
  CTUI_MOUSE_EVENT_DATA m = {
      .action = action, .button = button, .row = row, .col = col};
  CTUI_EVENT ev = {.type = CTUI_MOUSE_EVENT,
                   .scope = CTUI_EVENT_SCOPE_GLOBAL,
                   .ev_source = "input",
                   .event_data = &m};
  if (ctui_handle_event(&ev)) {
    ctui_app_render(app, screen);
  }
}

/* a screen that draws layers (the host's, the link's) */
static int sink_frame(void *ctx, const CTUI_SCREEN *s) {
  (void)ctx;
  (void)s;
  return 1;
}
static int sink_layers(void *ctx) { return *(int *)ctx; }

/* the view glides where the screen draws layers (notes/mouse.md s5): a
 * layer under the header while it moves, the row coming in its spill,
 * settled to no layer at all; over a terminal as ever */
static void test_glide(void) {
  int rows = 10, cols = 30, draws = 1;
  span_row = -1;
  CTUI_SCREEN *screen = ctui_screen_create(rows, cols);
  static const CTUI_SCREEN_SINK sink = {sink_frame, sink_layers};
  ctui_screen_set_sink(screen, &sink, &draws);
  ctui_cell_px_set(8, 16);
  CTUI_TABLE_COLUMN columns[] = {{.title = "Name"}};
  CTUI_TABLE t = {.columns = columns,
                  .column_count = 1,
                  .count = N,
                  .header = 1,
                  .sort_col = -1,
                  .cell = cell};
  CTUI_WIDGET w = ctui_widget_make(0, 0, 20, 6, &t, ctui_table_render, NULL);
  CTUI_WIDGET *widgets[] = {&w};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 1, rows, cols);
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(screen->layer[0].rows == 0, "at rest: no layer");
  /* the cursor past the view's bottom: the view a row on */
  ctui_table_select(&t, 5);
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(t.scroll == 1 && screen->layer[0].rows == 5 &&
                       screen->layer[0].row == 1 && screen->layer[0].dy == 0 &&
                       screen->cells[1 * cols].ch == (uint32_t)names[0][0] &&
                       ctui_screen_layer_cell(screen, 0, 5, 0)->ch ==
                           (uint32_t)names[5][0],
                   "a row on: scroll there at once, drawn from the old row "
                   "on a layer under the header, the next row in its spill");
  struct timespec ts = {0, 12000000};
  nanosleep(&ts, NULL);
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(screen->layer[0].rows == 5 && screen->layer[0].dy > 0 &&
                       screen->layer[0].dy < 16,
                   "12 ms on: drawn up by some pixels (%d)",
                   screen->layer[0].dy);
  for (int i = 0; i < 30 && screen->layer[0].rows; i++) {
    nanosleep(&ts, NULL);
    ctui_app_render(&app, screen);
  }
  CTUI_TEST_ASSERT(screen->layer[0].rows == 0 &&
                       screen->cells[1 * cols].ch == (uint32_t)names[1][0],
                   "settled: no layer, the rows where scroll says");
  ctui_table_select(&t, N - 1); /* scroll 1 -> 6: a page, glides */
  for (int i = 0; i < 30 && (i == 0 || screen->layer[0].rows); i++) {
    nanosleep(&ts, NULL);
    ctui_app_render(&app, screen);
  }
  ctui_table_select(&t, 0); /* 6 -> 0: more than a page */
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(t.scroll == 0 && screen->layer[0].rows == 0 &&
                       screen->cells[1 * cols].ch == (uint32_t)names[0][0],
                   "a jump past a page: lands at once");
  draws = 0;
  ctui_table_select(&t, 5);
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(screen->layer[0].rows == 0 &&
                       screen->cells[1 * cols].ch == (uint32_t)names[1][0],
                   "a terminal: no layer, the rows at once");
  ctui_cell_px_set(0, 0);
  ctui_app_free(&app);
  ctui_screen_free(screen);
}

int main(void) {
  ctui_log_init(E_ALL);
  int rows = 10, cols = 30;
  CTUI_SCREEN *screen = ctui_screen_create(rows, cols);
  CTUI_TABLE_COLUMN columns[] = {{.title = "Name"},
                                 {.title = "Size", .width = 6,
                                  .align_right = 1}};
  unsigned char marks[N] = {0};
  CTUI_TABLE t = {.columns = columns,
                  .column_count = 2,
                  .count = N,
                  .header = 1,
                  .sort_col = 0,
                  .marks = marks,
                  .cell = cell,
                  .row_fg = row_fg};
  /* 20 wide, 6 high at (2, 1): Name gets 20 - 6 - 1 = 13 columns */
  CTUI_WIDGET w = ctui_widget_make(2, 1, 20, 6, &t, ctui_table_render, NULL);
  CTUI_WIDGET *widgets[] = {&w};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 1, rows, cols);
  ctui_event_register("input", CTUI_KEYPRESS_EVENT, &w,
                      ctui_table_handle_keypress);
  ctui_event_register("input", CTUI_MOUSE_EVENT, &w, ctui_table_handle_mouse);
  ctui_event_register("table", CTUI_VALUE_CHANGED_EVENT, &w, on_value);
  int sx[2], sw[2];
  ctui_table_column_span(&t, 20, 0, &sx[0], &sw[0]);
  ctui_table_column_span(&t, 20, 1, &sx[1], &sw[1]);
  CTUI_TEST_ASSERT(sx[0] == 0 && sw[0] == 13 && sx[1] == 14 && sw[1] == 6,
                   "the columns' spans, for an app drawing over a cell "
                   "(%d+%d, %d+%d)", sx[0], sw[0], sx[1], sw[1]);

  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(ctui_test_row_contains(screen, 1, "Name ▴") &&
                       ctui_test_row_contains(screen, 1, "  Size"),
                   "header: titles, the sort mark, a right-aligned title");
  CTUI_TEST_ASSERT(ctui_test_row_contains(screen, 2, "alpha") &&
                       ctui_test_cell(screen, 2, 21) == '0' &&
                       ctui_test_cell(screen, 3, 21) == '0' &&
                       ctui_test_cell(screen, 3, 19) == '1',
                   "rows: numbers right-aligned in their column");
  CTUI_TEST_ASSERT(calls == 5 * 2, "cell() only for the 5 rows shown (%d)",
                   calls);
  CTUI_TEST_ASSERT(screen->cells[2 * cols + 2].bg == CTUI_COLOR_CYAN &&
                       screen->cells[2 * cols + 21].bg == CTUI_COLOR_CYAN,
                   "the cursor row is highlighted across");
  CTUI_TEST_ASSERT(screen->cells[3 * cols + 2].fg == CTUI_COLOR_RED,
                   "row_fg colours a row");

  ctui_test_key(&app, screen, CTUI_KEY_END, 0);
  CTUI_TEST_ASSERT(t.selected == N - 1 && t.scroll == N - 5,
                   "end: the last row, scrolled to it (%d, %d)", t.selected,
                   t.scroll);
  CTUI_TEST_ASSERT(ctui_test_row_contains(screen, 6, "lambda") &&
                       !strcmp(got, "moved") && got_row == N - 1,
                   "shown, and reported as moved");
  ctui_test_key(&app, screen, CTUI_KEY_PGUP, 0);
  CTUI_TEST_ASSERT(t.selected == N - 5, "pgup moves a page less one (%d)",
                   t.selected);
  ctui_test_key(&app, screen, CTUI_KEY_HOME, 0);
  CTUI_TEST_ASSERT(t.selected == 0 && t.scroll == 0, "home: back up");
  CTUI_TEST_ASSERT(!ctui_test_key(&app, screen, CTUI_KEY_UP, 0),
                   "up at the top changes nothing");

  ctui_test_key(&app, screen, CTUI_KEY_CHAR, ' ');
  CTUI_TEST_ASSERT(marks[0] && t.selected == 1 && !strcmp(got, "mark"),
                   "space marks and moves down");
  CTUI_TEST_ASSERT(screen->cells[2 * cols + 2].fg == CTUI_COLOR_YELLOW,
                   "a marked row shows it");
  ctui_test_key(&app, screen, CTUI_KEY_ENTER, 0);
  CTUI_TEST_ASSERT(!strcmp(got, "activate") && got_row == 1,
                   "enter activates the cursor row");

  click(&app, screen, 4, 5, 0, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(t.selected == 2 && !strcmp(got, "moved"),
                   "a click selects a row (%d)", t.selected);
  click(&app, screen, 4, 5, 0, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(!strcmp(got, "activate") && got_row == 2,
                   "a click on the selected row activates it");
  click(&app, screen, 5, 5, 2, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(t.selected == 3 && !strcmp(got, "menu"),
                   "a right click selects and asks for the menu");
  click(&app, screen, 1, 20, 0, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(t.sort_col == 1 && !t.sort_desc && !strcmp(got, "sort") &&
                       got_row == 1,
                   "a header click sorts by that column");
  CTUI_TEST_ASSERT(ctui_test_row_contains(screen, 1, "Size ▴"),
                   "the mark follows");
  click(&app, screen, 1, 20, 0, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(t.sort_desc && ctui_test_row_contains(screen, 1, "Size ▾"),
                   "again: the other way");
  click(&app, screen, 1, 20, 2, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(
      !strcmp(got, "header_menu") && got_row == 1 && t.menu_col == 1 &&
          t.sort_col == 1 && t.sort_desc,
      "a right click on the header asks for that column's menu, the sort kept");
  click(&app, screen, 5, 5, -1, CTUI_MOUSE_SCROLL_DOWN);
  CTUI_TEST_ASSERT(t.selected == 6, "the wheel moves three rows (%d)",
                   t.selected);
  {
    CTUI_MOUSE_EVENT_DATA fm = {.action = CTUI_MOUSE_SCROLL,
                                .button = -1,
                                .row = 5,
                                .col = 5,
                                .scroll_y = -40};
    CTUI_EVENT fev = {.type = CTUI_MOUSE_EVENT,
                      .scope = CTUI_EVENT_SCOPE_GLOBAL,
                      .ev_source = "input",
                      .event_data = &fm};
    ctui_handle_event(&fev);
    CTUI_TEST_ASSERT(t.selected == 5, "a fine scroll up of 40: a row (%d)",
                     t.selected);
  }
  strcpy(got, "none");
  click(&app, screen, 9, 28, 0, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(!strcmp(got, "none"), "a click outside is ignored");

  /* a style with a control hook: a scrollbar in the last column, rows 2-6
   * of column 21; 11 rows, 5 shown: a thumb of 2 */
  CTUI_STYLE hooked = ctui_style_default;
  hooked.control = draw_bar;
  t.style = &hooked;
  ctui_test_key(&app, screen, CTUI_KEY_HOME, 0);
  CTUI_TEST_ASSERT(bar_asked.kind == CTUI_CONTROL_SCROLLBAR &&
                       bar_asked.value == 0 && bar_asked.max == N &&
                       bar_asked.span == 5 && bar_asked.rows == 5 &&
                       bar_row == 1 && bar_col == 19,
                   "the hook is asked for the bar: first 0 of %d, 5 shown, "
                   "5 rows at (1, 19) (%d of %d, %d, %d at (%d, %d))",
                   N, bar_asked.value, bar_asked.max, bar_asked.span,
                   bar_asked.rows, bar_row, bar_col);
  CTUI_TEST_ASSERT(ctui_table_width(&t, 20, 6) == 19 &&
                       ctui_test_cell(screen, 3, 20) == '0' &&
                       ctui_test_cell(screen, 2, 21) == '#' &&
                       ctui_test_cell(screen, 6, 21) == '#' &&
                       ctui_test_cell(screen, 1, 21) != '#',
                   "the columns give it their last one, the header row "
                   "stays");
  click(&app, screen, 5, 21, 0, CTUI_MOUSE_PRESS);
  CTUI_TEST_ASSERT(t.scroll == 4 && t.selected == 4 && !strcmp(got, "moved"),
                   "a click under the thumb: a page less one, the cursor "
                   "along (%d, %d)",
                   t.scroll, t.selected);
  click(&app, screen, 1 + 1 + 2, 21, 0, CTUI_MOUSE_PRESS); /* the thumb */
  CTUI_MOUSE_EVENT_DATA away = {.action = CTUI_MOUSE_MOTION, .row = 0};
  CTUI_TEST_ASSERT(ctui_scrollbar_held(&away),
                   "held: a motion anywhere is the bar's");
  click(&app, screen, 6, 21, 0, CTUI_MOUSE_MOTION);
  CTUI_TEST_ASSERT(t.scroll == N - 5 && t.selected == 6,
                   "dragging the thumb to the bottom: the last page (%d, %d)",
                   t.scroll, t.selected);
  click(&app, screen, 0, 5, 0, CTUI_MOUSE_MOTION);
  CTUI_TEST_ASSERT(t.scroll == 0 && t.selected == 0,
                   "the drag goes on above the table: the top (%d, %d)",
                   t.scroll, t.selected);
  click(&app, screen, 0, 5, 0, CTUI_MOUSE_RELEASE);
  click(&app, screen, 6, 21, 0, CTUI_MOUSE_MOTION);
  CTUI_TEST_ASSERT(t.scroll == 0 && !t.bar.dragging &&
                       !ctui_scrollbar_held(&away),
                   "released: motion no longer scrolls");
  click(&app, screen, 1 + 1, 21, 0, CTUI_MOUSE_PRESS);
  away.action = CTUI_MOUSE_PRESS;
  CTUI_TEST_ASSERT(t.bar.dragging && !ctui_scrollbar_held(&away) &&
                       !t.bar.dragging,
                   "a press elsewhere (its release never seen) lets go");
  bar_declines = 1;
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(ctui_test_cell(screen, 2, 21) == 0x2503 &&
                       ctui_test_cell(screen, 4, 21) == 0x2502,
                   "a hook that declines leaves it to the glyphs");
  bar_declines = 0;
  t.style = NULL;
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(ctui_table_width(&t, 20, 6) == 20 &&
                       ctui_test_cell(screen, 3, 21) == '0',
                   "no hook: no bar, the full width");
  ctui_table_select(&t, 6);

  /* a spanning row (a group's header): row 2, line 4 */
  span_row = 2;
  t.row_span = row_span;
  ctui_table_select(&t, 0);
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(ctui_test_row_contains(screen, 4, "the gamma group, w") &&
                       !span_asked_col1,
                   "a spanning row: column 0's text across the columns, "
                   "the others not asked");
  CTUI_TEST_ASSERT(screen->cells[4 * cols + 2].fg == ctui_style_default.title_fg &&
                       screen->cells[5 * cols + 2].fg == ctui_style_default.fg,
                   "in the title colour, the rows under it as before");
  ctui_test_key(&app, screen, CTUI_KEY_DOWN, 0);
  ctui_test_key(&app, screen, CTUI_KEY_DOWN, 0);
  CTUI_TEST_ASSERT(t.selected == 2 && !strcmp(got, "moved") &&
                       screen->cells[4 * cols + 21].bg == CTUI_COLOR_CYAN,
                   "the cursor stops on it, highlighted across");
  ctui_test_key(&app, screen, CTUI_KEY_ENTER, 0);
  CTUI_TEST_ASSERT(!strcmp(got, "activate") && got_row == 2,
                   "and activates it, as any row");
  t.row_span = NULL;
  span_row = -1;

  /* 24-bit colours in the style: the slots that have one take it */
  CTUI_STYLE tinted = ctui_style_default;
  tinted.rgb[CTUI_STYLE_FG] = CTUI_STYLE_RGB | 0x102030;
  tinted.rgb[CTUI_STYLE_TITLE] = CTUI_STYLE_RGB | 0x405060;
  tinted.rgb[CTUI_STYLE_SEL_BG] = CTUI_STYLE_RGB | 0x000080;
  tinted.rgb[CTUI_STYLE_SEL_FG] = CTUI_STYLE_RGB | 0xffffff;
  t.style = &tinted;
  int was = t.selected;
  marks[0] = 0;
  ctui_test_key(&app, screen, CTUI_KEY_HOME, 0);
  const CTUI_CELL *head = &screen->cells[1 * cols + 2];
  const CTUI_CELL *cur = &screen->cells[2 * cols + 2];
  const CTUI_CELL *own = &screen->cells[3 * cols + 2];
  const CTUI_CELL *plain = &screen->cells[4 * cols + 2];
  CTUI_TEST_ASSERT(head->color_mode == CTUI_COLOR_MODE_RGB_FG && head->fg_b == 0x60 &&
                       head->bg == CTUI_COLOR_DEFAULT,
                   "rgb: the header in the title's, over the terminal's background");
  CTUI_TEST_ASSERT(cur->color_mode == CTUI_COLOR_MODE_RGB && cur->bg_b == 0x80 &&
                       cur->fg_r == 0xff && screen->cells[2 * cols + 21].bg_b == 0x80,
                   "rgb: the cursor row across, in the selection's");
  CTUI_TEST_ASSERT(plain->color_mode == CTUI_COLOR_MODE_RGB_FG && plain->fg_g == 0x20,
                   "rgb: a plain row in the text's");
  CTUI_TEST_ASSERT(own->color_mode == CTUI_COLOR_MODE_BASIC && own->fg == CTUI_COLOR_RED,
                   "rgb: a row's own colour (row_fg) stays basic");
  /* a mark_bg: marked rows filled (a selection), the cursor row still
   * the cursor's */
  marks[2] = marks[3] = 1;
  tinted.rgb[CTUI_STYLE_MARK_BG] = CTUI_STYLE_RGB | 0x808080;
  ctui_app_render(&app, screen);
  const CTUI_CELL *m3 = &screen->cells[4 * cols + 2], *m3end = &screen->cells[4 * cols + 21];
  CTUI_TEST_ASSERT(m3->color_mode == CTUI_COLOR_MODE_RGB && m3->bg_r == 0x80 &&
                       m3end->bg_r == 0x80 && cur->bg_b == 0x80,
                   "mark_bg: a marked row filled across, the cursor row the cursor's");
  marks[2] = marks[3] = 0;
  tinted.rgb[CTUI_STYLE_MARK_BG] = 0;
  tinted.rgb[CTUI_STYLE_SEL_FG] = 0;
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(cur->color_mode == CTUI_COLOR_MODE_RGB && cur->bg_b == 0x80 &&
                       cur->fg_r == 0 && cur->fg_g == 0 && cur->fg_b == 0,
                   "rgb: an rgb background takes a basic fg as rgb (black)");
  t.style = NULL;
  ctui_table_select(&t, was);

  /* the hook asked for the headers and the cursor row; a cell's icon */
  CTUI_STYLE chrome = ctui_style_default;
  chrome.control = draw_chrome;
  t.style = &chrome;
  t.cell_icon = icon;
  t.sort_col = 1;
  t.sort_desc = 1;
  ctui_table_select(&t, 3);
  t.scroll = 2;
  nasked = 0;
  ctui_app_render(&app, screen);
  /* 19 columns (the bar's): Name 0+12, Size 13+6 */
  CTUI_TEST_ASSERT(
      nasked == 3 && asked[0].kind == CTUI_CONTROL_HEADER &&
          asked[0].value == 0 && asked_row[0] == 0 && asked_col[0] == 0 &&
          asked_cols[0] == 13 && asked[1].kind == CTUI_CONTROL_HEADER &&
          asked[1].value == 2 && asked_col[1] == 13 && asked_cols[1] == 7,
      "a header button a column, the gap on its right, the "
      "last to the edge; the sorted one says which way (%d: "
      "%d at %d+%d, %d at %d+%d)",
      nasked, asked[0].value, asked_col[0], asked_cols[0], asked[1].value,
      asked_col[1], asked_cols[1]);
  CTUI_TEST_ASSERT(screen->cells[1 * cols + 2].fg == ctui_style_default.fg &&
                       ctui_test_row_contains(screen, 1, "Size ▾"),
                   "the titles in the plain text over the buttons, the mark "
                   "stays");
  CTUI_TEST_ASSERT(asked[2].kind == CTUI_CONTROL_SELECTION &&
                       asked_row[2] == 2 && asked_col[2] == 0 &&
                       asked_cols[2] == 19,
                   "the cursor row asked across the columns (%d at %d+%d)",
                   asked_row[2], asked_col[2], asked_cols[2]);
  CTUI_TEST_ASSERT(screen->cells[3 * cols + 4].bg == CTUI_COLOR_DEFAULT &&
                       screen->cells[3 * cols + 4].fg == ctui_style_default.fg,
                   "taken: its text plain, not on the selection's colours");
  CTUI_TEST_ASSERT(ctui_test_cell(screen, 3, 2) == '@' &&
                       ctui_test_row_contains(screen, 3, "@ delta") &&
                       ctui_test_row_contains(screen, 4, "eps"),
                   "the icon before the name, its text after it; other rows "
                   "without");

  /* hover: the row under the pointer asked for its faint bar, the cursor
   * where it was; a header lit, the hand over it; the thumb's grab */
  nasked = 0;
  click(&app, screen, 1 + 3, 5, -1, CTUI_MOUSE_MOTION);
  int hovered = -1;
  for (int i = 0; i < nasked; i++) {
    hovered = asked[i].kind == CTUI_CONTROL_HOVER ? asked_row[i] : hovered;
  }
  CTUI_TEST_ASSERT(t.hover == 5 && t.selected == 3 && hovered == 3 &&
                       strcmp(ctui_pointer_current(), "default") == 0,
                   "over a row: its faint bar asked (line %d), the cursor "
                   "kept, the arrow",
                   hovered);
  nasked = 0;
  click(&app, screen, 1, 5, -1, CTUI_MOUSE_MOTION);
  CTUI_TEST_ASSERT(t.hover == 0 && t.hover_head == 1 && nasked >= 2 &&
                       asked[0].hover && !asked[1].hover &&
                       strcmp(ctui_pointer_current(), "pointer") == 0,
                   "over a header: it lit, the hand");
  CTUI_MOUSE_EVENT_DATA still = {
      .action = CTUI_MOUSE_MOTION, .button = -1, .row = 1, .col = 6};
  CTUI_TEST_ASSERT(ctui_table_mouse(&t, &w, &still) == CTUI_TABLE_NONE,
                   "moving within it: nothing to redraw");
  int at, len;
  ctui_scrollbar_thumb(5, N, 5, t.scroll, &at, &len);
  click(&app, screen, 2 + at, 21, -1, CTUI_MOUSE_MOTION);
  CTUI_TEST_ASSERT(strcmp(ctui_pointer_current(), "grab") == 0,
                   "over the scrollbar's thumb: grab (%s)",
                   ctui_pointer_current());
  click(&app, screen, 9, 0, -1, CTUI_MOUSE_MOTION);
  CTUI_TEST_ASSERT(t.hover == 0 && t.hover_head == 0 &&
                       strcmp(ctui_pointer_current(), "default") == 0,
                   "off the table: nothing lit, the arrow");
  t.cell_icon = NULL;
  t.style = NULL;
  t.sort_col = 0;
  t.sort_desc = 0;

  t.count = 2;
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(t.selected == 1 && t.scroll == 0,
                   "fewer rows: the cursor and scroll are clamped");
  t.count = 0;
  ctui_app_render(&app, screen);
  CTUI_TEST_ASSERT(!ctui_test_key(&app, screen, CTUI_KEY_DOWN, 0) &&
                       !ctui_test_key(&app, screen, CTUI_KEY_ENTER, 0),
                   "no rows: keys do nothing");

  ctui_app_free(&app);
  ctui_screen_free(screen);
  test_glide();
  return ctui_test_summary();
}
