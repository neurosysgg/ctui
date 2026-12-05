/* Exercises core/compositor.c directly -- create/clear/resize/blit -- since
 * every other test only touches the compositor indirectly through
 * ctui_app_render()/ctui_widget_init(). No app/screen wiring needed for
 * create/clear/resize; blit needs a CTUI_SCREEN as its destination. */
#include "ctui.h"

#include "ctui_test.h"

#include <string.h>

int main(void) {
  ctui_log_init(E_ALL);

  CTUI_COMPOSITOR *comp = ctui_compositor_create(4, 6);
  CTUI_TEST_ASSERT(comp->rows == 4 && comp->cols == 6,
                   "create() sets rows/cols");
  CTUI_TEST_ASSERT(comp->cells[0].ch == ' ' &&
                       comp->cells[4 * 6 - 1].ch == ' ',
                   "create() blanks every cell to a space");

  comp->cells[0].ch = 'X';
  comp->cells[0].fg = CTUI_COLOR_RED;
  comp->cells[0].color_mode = CTUI_COLOR_MODE_256;
  ctui_compositor_clear(comp);
  CTUI_TEST_ASSERT(comp->cells[0].ch == ' ' &&
                       comp->cells[0].fg == CTUI_COLOR_DEFAULT &&
                       comp->cells[0].bg == CTUI_COLOR_DEFAULT,
                   "clear() resets a previously-drawn cell's glyph/colors");
  CTUI_TEST_ASSERT(comp->cells[0].color_mode == CTUI_COLOR_MODE_BASIC,
                   "clear() also resets color_mode back to BASIC, so a "
                   "cell drawn via putc_256/rgb last frame doesn't keep "
                   "that mode if this frame's widget uses plain putc()");

  const CTUI_CELL blank = {.ch = ' '};
  comp->cells[4 * 6 - 1] = (CTUI_CELL){.ch = 'Y',
                                       .color_mode = CTUI_COLOR_MODE_RGB,
                                       .fg_r = 1,
                                       .bg_b = 2,
                                       .kitty_row = 3,
                                       .attr = CTUI_ATTR_BOLD};
  comp->cells[7].fg_g = 9; /* a field BASIC doesn't use */
  ctui_compositor_clear(comp);
  int whole = 1;
  for (int i = 0; i < 4 * 6; i++) {
    whole &= memcmp(&comp->cells[i], &blank, sizeof blank) == 0;
  }
  CTUI_TEST_ASSERT(whole, "clear() blanks every cell whole, the last row's "
                          "too and fields the cell's mode doesn't use "
                          "(flush compares unchanged rows by their bytes)");

  ctui_compositor_resize(comp, 2, 3);
  CTUI_TEST_ASSERT(comp->rows == 2 && comp->cols == 3,
                   "resize() updates rows/cols");
  CTUI_TEST_ASSERT(comp->cells[0].ch == ' ' &&
                       comp->cells[2 * 3 - 1].ch == ' ',
                   "resize() reallocates a freshly-blanked buffer at the "
                   "new size");

  CTUI_SCREEN *screen = ctui_screen_create(2, 3);
  comp->cells[0].ch = 'A';
  comp->cells[1].ch = 'B';
  ctui_compositor_blit(comp, screen);
  CTUI_TEST_ASSERT(screen->cells[0].ch == 'A' && screen->cells[1].ch == 'B',
                   "blit() copies compositor cells onto the screen's frame");

  CTUI_COMPOSITOR *mismatched = ctui_compositor_create(5, 5);
  mismatched->cells[0].ch = 'Z';
  ctui_compositor_blit(mismatched, screen);
  CTUI_TEST_ASSERT(screen->cells[0].ch == 'A',
                   "blit() rejects (no-ops) a size mismatch between "
                   "compositor and screen instead of copying garbage");

  ctui_compositor_free(mismatched);

  /* scroll layers (ctui-wm's notes/mouse.md s5): none where the screen
   * draws none; taken, their spills drawn and handed on by blit */
  ctui_cell_px_set(8, 16);
  ctui_compositor_resize(comp, 4, 6);
  ctui_screen_free(screen);
  screen = ctui_screen_create(4, 6);
  CTUI_TEST_ASSERT(ctui_compositor_layer(comp, 0, 0, 2, 6) == -1,
                   "a screen that draws no layers: no layer");
  comp->layers = 1;
  int a = ctui_compositor_layer(comp, 1, 0, 3, 6),
      b = ctui_compositor_layer(comp, 0, 0, 1, 3);
  CTUI_TEST_ASSERT(a == 0 && b == 1 &&
                       ctui_compositor_layer(comp, 2, 0, 3, 6) == -1,
                   "slots in turn; one off the grid refused");
  ctui_compositor_layer_cell(comp, a, 3, 2)->ch = 'S';
  ctui_compositor_layer_cell(comp, a, 1, 6)->ch = 'R';
  ctui_compositor_layer_offset(comp, a, 0, 40);
  CTUI_TEST_ASSERT(ctui_compositor_layer_cell(comp, a, 0, 0) ==
                           &comp->cells[6] &&
                       ctui_compositor_layer_cell(comp, a, 4, 0) == NULL &&
                       comp->layer[a].dy == 15,
                   "its cells the grid's in the rect, none past the spill; "
                   "the offset held below a cell (%d)",
                   comp->layer[a].dy);
  ctui_compositor_blit(comp, screen);
  CTUI_TEST_ASSERT(screen->layer[0].rows == 3 && screen->layer[0].dy == 15 &&
                       screen->layer[1].rows == 1 &&
                       ctui_screen_layer_cell(screen, 0, 3, 2)->ch == 'S' &&
                       ctui_screen_layer_cell(screen, 0, 1, 6)->ch == 'R',
                   "blit hands the layers and their spills on");
  ctui_compositor_clear(comp);
  ctui_compositor_blit(comp, screen);
  CTUI_TEST_ASSERT(screen->layer[0].rows == 0 && screen->layer[1].rows == 0,
                   "a frame without them: the screen's dropped");

  /* a widget's layer: its spill row a widget of its own, drawn as any --
   * even when the layer ends at the grid's bottom */
  CTUI_WIDGET wd = ctui_widget_make(1, 1, 4, 3, NULL, NULL, NULL);
  ctui_widget_init(&wd, comp);
  CTUI_WIDGET sp;
  int l = ctui_widget_layer(&wd, comp, 0, 3, 4, &sp);
  ctui_widget_puts(&sp, comp, 0, 0, "next", CTUI_COLOR_DEFAULT,
                   CTUI_COLOR_DEFAULT);
  CTUI_TEST_ASSERT(l == 0 && sp.y == 4 && sp.h == 1 && sp.layer_spill &&
                       ctui_compositor_layer_cell(comp, l, 3, 0)->ch == 'n' &&
                       ctui_compositor_layer_cell(comp, l, 3, 3)->ch == 't' &&
                       comp->cells[0].ch == ' ',
                   "the spill widget: one row below the rect (y %d), what's "
                   "drawn on it in the spill",
                   sp.y);
  CTUI_TEST_ASSERT(ctui_widget_layer(&wd, comp, 1, 3, 4, NULL) == -1,
                   "rows past the widget: no layer");
  ctui_cell_px_set(0, 0);

  ctui_compositor_free(comp);
  ctui_screen_free(screen);
  return ctui_test_summary();
}
