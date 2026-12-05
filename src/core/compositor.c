#include "compositor.h"

#include "log.h"
#include "term.h" /* ctui_cell_px(): an offset held below a cell */

#include <stdlib.h>
#include <string.h>

static void compositor_alloc(CTUI_COMPOSITOR *comp, int rows, int cols) {
  comp->rows = rows;
  comp->cols = cols;
  size_t n = (size_t)rows * (size_t)cols + CTUI_LAYERS * CTUI_SPILL(rows, cols);
  comp->cells = calloc(n, sizeof(CTUI_CELL));
  memset(comp->layer, 0, sizeof comp->layer);
  for (size_t i = 0; comp->cells && i < n; i++) {
    comp->cells[i].ch = ' ';
  }
}

CTUI_COMPOSITOR *ctui_compositor_create(int rows, int cols) {
  ctui_logf(E_INF, "[CTUI:COMPOSITOR] - creating %dx%d compositor @ tick %d\n",
            cols, rows, ctui_tick_advance());
  CTUI_COMPOSITOR *comp = calloc(1, sizeof(CTUI_COMPOSITOR));
  compositor_alloc(comp, rows, cols);
  return comp;
}

void ctui_compositor_free(CTUI_COMPOSITOR *comp) {
  ctui_logf(E_INF, "[CTUI:COMPOSITOR] - freeing %dx%d compositor @ tick %d\n",
            comp->cols, comp->rows, ctui_tick_advance());
  free(comp->cells);
  free(comp);
}

void ctui_compositor_clear(CTUI_COMPOSITOR *comp) {
  ctui_logf(E_DBG, "[CTUI:COMPOSITOR] - clearing %dx%d compositor @ tick %d\n",
            comp->cols, comp->rows, ctui_tick_advance());
  memset(comp->layer, 0, sizeof comp->layer);
  if (comp->rows <= 0 || comp->cols <= 0) {
    return;
  }
  /* whole blank cells: a cell drawn via ctui_widget_putc_256()/rgb() last
   * frame must not keep that color_mode if this frame's widget draws it
   * via plain putc() instead (see GFX_DESIGN.md's "Resolved open
   * questions"), and the fields a mode doesn't use are zeroed too, so an
   * unchanged cell stays bytewise equal for flush's row compare. One row,
   * then copied down: 2.7x faster than cell by cell (240x60: 6.0 -> 2.2
   * us; ctui-wm's notes/self-improving.md, session 219) */
  const CTUI_CELL blank = {.ch = ' '};
  for (int i = 0; i < comp->cols; i++) {
    comp->cells[i] = blank;
  }
  for (int r = 1; r < comp->rows; r++) {
    memcpy(comp->cells + (size_t)r * (size_t)comp->cols, comp->cells,
           sizeof(CTUI_CELL) * (size_t)comp->cols);
  }
}

void ctui_compositor_resize(CTUI_COMPOSITOR *comp, int rows, int cols) {
  ctui_logf(E_INF,
            "[CTUI:COMPOSITOR] - resizing %dx%d -> %dx%d @ tick %d\n",
            comp->cols, comp->rows, cols, rows, ctui_tick_advance());
  free(comp->cells);
  compositor_alloc(comp, rows, cols);
}

void ctui_compositor_blit(CTUI_COMPOSITOR *comp, CTUI_SCREEN *screen) {
  if (comp->rows != screen->rows || comp->cols != screen->cols) {
    ctui_logf(E_WRN,
              "[CTUI:COMPOSITOR] - blit size mismatch @ tick %d (compositor "
              "%dx%d, screen %dx%d)\n",
              ctui_tick_advance(), comp->cols, comp->rows, screen->cols,
              screen->rows);
    return;
  }
  ctui_logf(E_DBG, "[CTUI:COMPOSITOR] - blit @ tick %d\n",
            ctui_tick_advance());
  /* the grid, the spills and the layers: the same layout */
  memcpy(screen->cells, comp->cells,
         sizeof(CTUI_CELL) * ctui_screen_ncells(screen));
  memcpy(screen->layer, comp->layer, sizeof comp->layer);
}

/* layer i's spill: after the grid, a slot each */
static CTUI_CELL *spill(CTUI_COMPOSITOR *comp, int i) {
  return comp->cells + (size_t)comp->rows * (size_t)comp->cols +
         (size_t)i * CTUI_SPILL(comp->rows, comp->cols);
}

int ctui_compositor_layer(CTUI_COMPOSITOR *comp, int row, int col, int rows,
                          int cols) {
  if (!comp->layers || rows <= 0 || cols <= 0 || row < 0 || col < 0 ||
      row + rows > comp->rows || col + cols > comp->cols) {
    return -1;
  }
  for (int i = 0; i < CTUI_LAYERS; i++) {
    if (comp->layer[i].rows) {
      continue;
    }
    comp->layer[i] = (CTUI_LAYER){
        (uint16_t)row, (uint16_t)col, (uint16_t)rows, (uint16_t)cols, 0, 0};
    CTUI_CELL *sp = spill(comp, i);
    for (size_t k = 0; k < CTUI_SPILL(comp->rows, comp->cols); k++) {
      sp[k] = (CTUI_CELL){.ch = ' '};
    }
    return i;
  }
  return -1;
}

void ctui_compositor_layer_offset(CTUI_COMPOSITOR *comp, int i, int dx,
                                  int dy) {
  if (i < 0 || i >= CTUI_LAYERS || !comp->layer[i].rows) {
    return;
  }
  int cw = 0, ch = 0;
  ctui_cell_px(&cw, &ch);
  dx = dx < 0 ? 0 : cw > 0 && dx >= cw ? cw - 1 : dx;
  dy = dy < 0 ? 0 : ch > 0 && dy >= ch ? ch - 1 : dy;
  comp->layer[i].dx = (uint16_t)(dx > 0xffff ? 0xffff : dx);
  comp->layer[i].dy = (uint16_t)(dy > 0xffff ? 0xffff : dy);
}

CTUI_CELL *ctui_compositor_layer_cell(CTUI_COMPOSITOR *comp, int i, int r,
                                      int c) {
  if (i < 0 || i >= CTUI_LAYERS || !comp->layer[i].rows) {
    return NULL;
  }
  const CTUI_LAYER *l = &comp->layer[i];
  if (r < 0 || c < 0 || r > l->rows || c > l->cols) {
    return NULL;
  }
  if (r == l->rows) {
    return spill(comp, i) + c;
  }
  if (c == l->cols) {
    return spill(comp, i) + l->cols + 1 + r;
  }
  return comp->cells + (size_t)(l->row + r) * (size_t)comp->cols + l->col + c;
}
