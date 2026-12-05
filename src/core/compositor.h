#ifndef CTUI_COMPOSITOR_H
#define CTUI_COMPOSITOR_H

#include "cell.h"
#include "screen.h"

typedef struct {
  int rows, cols;   /* full screen output dimensions */
  CTUI_CELL *cells; /* backing store for the whole screen output; each
                     * widget's CTUI_WIDGET.buf is a strided slice into this
                     * array, set up by ctui_widget_init(); then the
                     * layers' spills, laid out as a screen's (screen.h) */
  /* this frame's scroll layers (screen.h), handed on by blit; cleared
   * with the cells */
  CTUI_LAYER layer[CTUI_LAYERS];
  /* 1 when the screen blitted to draws layers (ctui_app_render() asks it
   * each frame): without, ctui_compositor_layer() gives none */
  int layers;
} CTUI_COMPOSITOR;

/* compositor: single backing buffer for the whole screen output, sliced up
 * among widgets by ctui_widget_init() */
CTUI_COMPOSITOR *ctui_compositor_create(int rows, int cols);
void ctui_compositor_free(CTUI_COMPOSITOR *comp);
/* resets every cell to blank (space, default fg/bg). Called once per render
 * pass by ctui_app_render(), before any widget draws -- without this, a
 * cell a widget drew to last frame but doesn't draw to this frame (because
 * it moved, shrank, or a widget was hidden) would keep showing whatever was
 * drawn there previously, since nothing else ever touches it again. */
void ctui_compositor_clear(CTUI_COMPOSITOR *comp);
/* copies comp's cells onto screen's frame-being-built; called once per
 * render pass by ctui_app_render(), after every widget has drawn */
void ctui_compositor_blit(CTUI_COMPOSITOR *comp, CTUI_SCREEN *screen);
/* a scroll layer over rows x cols cells at (row, col) for this frame:
 * its slot (its spill blank, its offset 0), or -1 when the screen doesn't
 * draw layers, the rect is off the grid or every slot's taken. The cells
 * in the rect are drawn as ever; the spill's are
 * ctui_compositor_layer_cell()'s */
int ctui_compositor_layer(CTUI_COMPOSITOR *comp, int row, int col, int rows,
                          int cols);
/* layer i's content drawn dx, dy pixels up and left (held below a cell) */
void ctui_compositor_layer_offset(CTUI_COMPOSITOR *comp, int i, int dx, int dy);
/* layer i's cell (r, c), r <= rows and c <= cols: in the rect, or its
 * spill past it (as ctui_screen_layer_cell()); NULL out of range */
CTUI_CELL *ctui_compositor_layer_cell(CTUI_COMPOSITOR *comp, int i, int r,
                                      int c);
/* reallocates comp to rows x cols in place (same CTUI_COMPOSITOR*, new
 * backing storage); every widget's old buf is now dangling until rebound
 * via ctui_widget_init() -- see ctui_app_resize(), which does this for you */
void ctui_compositor_resize(CTUI_COMPOSITOR *comp, int rows, int cols);

#endif
