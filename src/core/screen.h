#ifndef CTUI_SCREEN_H
#define CTUI_SCREEN_H

#include "cell.h"

#include <stddef.h>
#include <stdint.h>

typedef struct CTUI_SCREEN CTUI_SCREEN;

/* where a screen's frames go instead of the terminal (an OLED, a test, a
 * remote viewer): ctui_screen_flush() calls frame() only when a cell
 * changed, with s->cells the new frame and s->buffer the one this sink
 * last took (all '\0' after a create or resize: redraw everything).
 * Return 0 once taken, -1 to get the same change again next flush. A
 * sink screen never writes the terminal; images go to a graphics sink
 * (ctui_gfx_set_sink(), gfx.h) beside it, or nowhere: without one and
 * without ctui_init(), a gfx widget draws its text fallback. */
typedef struct {
  int (*frame)(void *ctx, const CTUI_SCREEN *s);
  /* optional (NULL: no): 1 while the sink draws scroll layers (below) */
  int (*layers)(void *ctx);
} CTUI_SCREEN_SINK;

/* A scroll layer (ctui-wm's notes/mouse.md, s3): a rect of the screen
 * whose content a sink that paints pixels (src/vk/'s) draws dx, dy pixels
 * up and left, clipped to the rect -- a list gliding by less than a row
 * while what's around it stays put. Its content is the screen's own cells
 * in the rect plus a spill: the row below it (cols + 1 cells, the corner
 * last) and the column right of it (rows cells), which come into view as
 * it's drawn up or left. A terminal shows the rect's cells as they are,
 * the offset and the spill ignored: whole rows, nothing lost. */
#define CTUI_LAYERS 8
typedef struct {
  uint16_t row, col, rows, cols; /* rows 0: unused */
  uint16_t dx, dy; /* pixels, less than a cell's (ctui_cell_px()) */
} CTUI_LAYER;
/* the spill cells a layer slot holds on a rows x cols screen, after the
 * screen's own: slot i's at cells + rows * cols + i * CTUI_SPILL(...) */
#define CTUI_SPILL(rows, cols) ((size_t)(cols) + 1u + (size_t)(rows))

struct CTUI_SCREEN {
  int rows, cols;
  /* rows * cols, then CTUI_LAYERS spills (ctui_screen_ncells() in all) */
  CTUI_CELL *cells;  /* frame being built */
  CTUI_CELL *buffer; /* buffer currently displayed on screen */
  /* the layers being built, and as the sink last took them */
  CTUI_LAYER layer[CTUI_LAYERS], shown[CTUI_LAYERS];
  /* internal -- ctui_screen_flush()'s scratch buffer for the ANSI byte
   * stream, sized once (rows*cols*64 worst case) and reused every frame
   * instead of malloc/free per flush */
  char *out;
  size_t out_cap;
  const CTUI_SCREEN_SINK *sink; /* NULL: the terminal */
  void *sink_ctx;
};

CTUI_SCREEN *ctui_screen_create(int rows, int cols);
void ctui_screen_free(CTUI_SCREEN *s);
/* sends s's frames to sink (NULL: back to the terminal); the next flush
 * redraws everything */
void ctui_screen_set_sink(CTUI_SCREEN *s, const CTUI_SCREEN_SINK *sink,
                          void *ctx);
void ctui_screen_clear(CTUI_SCREEN *s);
void ctui_screen_putc(CTUI_SCREEN *s, int row, int col, uint32_t ch,
                      unsigned char fg, unsigned char bg);
void ctui_screen_puts(CTUI_SCREEN *s, int row, int col, const char *str,
                      unsigned char fg, unsigned char bg);
void ctui_screen_flush(
    CTUI_SCREEN *s); /* diff against prev frame, write only the changes */
/* reallocates s to rows x cols in place (same CTUI_SCREEN*, new backing
 * storage) and forces a full redraw on the next flush. Also clears the
 * real terminal outright, since a shrink could otherwise leave stale
 * content lingering outside the new (smaller) bounds. */
void ctui_screen_resize(CTUI_SCREEN *s, int rows, int cols);
/* how often the real terminal was cleared (a resize): kitty's image
 * placements went with it, so whoever put some (ctui_gfx_kitty_put())
 * puts them again once this has moved on */
unsigned ctui_screen_clears(void);

/* the cells s holds, its spills' included */
size_t ctui_screen_ncells(const CTUI_SCREEN *s);
/* layer i (< CTUI_LAYERS) over rows x cols cells at (row, col), its offset
 * 0 and its spill blank; rows 0 drops it. A resize drops every layer.
 * 0, or -1 (i out of range, the rect off the screen: logged) */
int ctui_screen_layer(CTUI_SCREEN *s, int i, int row, int col, int rows,
                      int cols);
/* layer i's content drawn dx, dy pixels up and left (each below the
 * cell's size, ctui_cell_px(), held at its last pixel past it: a whole
 * row is the content scrolled, not the offset) */
void ctui_screen_layer_offset(CTUI_SCREEN *s, int i, int dx, int dy);
/* 1 when s's frames go to a sink that draws scroll layers (their offsets
 * and spills); a terminal doesn't: a widget then needn't animate */
int ctui_screen_layers_drawn(const CTUI_SCREEN *s);
/* layer i's cell (r, c) of its content, r <= rows and c <= cols: in the
 * rect the screen's, on its last row or column the spill's. NULL out of
 * range or for a dropped layer */
CTUI_CELL *ctui_screen_layer_cell(CTUI_SCREEN *s, int i, int r, int c);

#endif
