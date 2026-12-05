#ifndef CTUI_WIDGETS_TABLE_H
#define CTUI_WIDGETS_TABLE_H

#include "../ctui.h"
#include "scrollbar.h"
#include "style.h"

/* A table: columns with a header, one row per item, a cursor row, marks.
 * The rows stay the app's: the table asks cell() for the text of the rows
 * on screen only, so a directory of 100 000 files costs a screenful per
 * frame. Sorting is the app's too (it knows a size from a name): the
 * table shows sort_col/sort_desc in the header and reports a header
 * click, the app re-orders its rows.
 *
 * Keys: up/down, pgup/pgdn, home/end move the cursor; Enter activates the
 * cursor row; space or insert toggles its mark and moves down (with
 * marks). Mouse: a click selects a row, a click on the selected row
 * activates it, a right click selects it and asks for its menu, the wheel
 * moves three rows, a header click sorts by that column (again: the
 * other way), a right click on it asks for that column's menu. More rows than
 * fit get a scrollbar in the last column where the style has a control hook
 * (scrollbar.h): scrolling by it takes the cursor along, so it stays on the
 * same line of the view. The hook is asked for the column headers
 * (CTUI_CONTROL_HEADER) and the cursor row (CTUI_CONTROL_SELECTION) too.
 * Hover (with CTUI_MOUSE_TRACK_ANY): the row under the pointer gets the
 * hook's faint bar (CTUI_CONTROL_HOVER; the cursor stays where it is), a
 * header under it is lit and the pointer a hand there. */
typedef struct {
  const char *title;
  int width;       /* > 0: that many columns; 0: an even share of the rest */
  int align_right; /* numbers */
} CTUI_TABLE_COLUMN;

typedef struct {
  const CTUI_TABLE_COLUMN *columns;
  int column_count;
  int count;    /* rows */
  int selected; /* the cursor row */
  int scroll;   /* the first row shown */
  int header;   /* 1: the first line is the column titles */
  int sort_col; /* the column the header marks as sorted, -1 = none */
  int sort_desc;
  unsigned char *marks; /* count flags, the app's; NULL = no marking */
  /* row's text in column col: a string of the app's, or scratch (cap
   * bytes) filled and returned */
  const char *(*cell)(void *ctx, int row, int col, char *scratch,
                      size_t cap);
  /* optional: row's fg, 0 (CTUI_COLOR_DEFAULT) for the style's */
  unsigned char (*row_fg)(void *ctx, int row);
  /* optional: nonzero = row spans the columns (a group's header): its
   * column 0 text is drawn across the whole width in the style's title_fg
   * (row_fg still wins), the other columns aren't asked. It is a row like
   * any other for the cursor, marks and events. */
  int (*row_span)(void *ctx, int row);
  /* optional: something of the app's at the start of row's cell in
   * column col (a file's icon), drawn at line `line` of self from column x
   * in at most w cells, in the row's pen; returns the cells it took, the
   * text following them (0: none) */
  int (*cell_icon)(void *ctx, int row, int col, CTUI_WIDGET *self,
                   CTUI_COMPOSITOR *comp, int line, int x, int w,
                   const CTUI_CELL *pen);
  void *ctx;
  const CTUI_STYLE *style;
  int page; /* rows shown by the last render (pgup/pgdn) */
  int menu_col; /* the column the last header right click was on */
  CTUI_SCROLLBAR bar;
  /* under the pointer: 1 + a row, 1 + a header's column (0: none) */
  int hover, hover_head;
  int scroll_acc; /* a fine scroll's rest, short of a row */
  /* the view drawn gliding to scroll where the screen draws layers
   * (core/glide.h): whatever moves scroll by a page or less glides;
   * glide_count the rows it was drawn with (new rows: no glide) */
  CTUI_GLIDE glide;
  int glide_count;
} CTUI_TABLE;

/* what a key or a click did */
enum {
  CTUI_TABLE_NONE = 0,
  CTUI_TABLE_MOVED,       /* the cursor moved */
  CTUI_TABLE_ACTIVATE,    /* Enter / a click on the cursor row */
  CTUI_TABLE_MARK,        /* a mark toggled (the cursor may have moved too) */
  CTUI_TABLE_SORT,        /* sort_col / sort_desc changed: re-order the rows */
  CTUI_TABLE_MENU,        /* a right click: the cursor row's menu */
  CTUI_TABLE_HEADER_MENU, /* a right click on the header: menu_col's menu */
  CTUI_TABLE_HOVER,       /* only what's under the pointer changed: redraw */
};

/* moves the cursor to row (clamped), scrolling it into view; call after
 * the rows change too */
void ctui_table_select(CTUI_TABLE *t, int row);

int ctui_table_key(CTUI_TABLE *t, const CTUI_KEYPRESS_EVENT_DATA *kp);

/* a mouse report at self's absolute cells (self = the widget it was drawn
 * in, full size) */
int ctui_table_mouse(CTUI_TABLE *t, const CTUI_WIDGET *self,
                     const CTUI_MOUSE_EVENT_DATA *m);

void ctui_table_render(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp);

/* the columns' share of a table drawn w x h: w, less the scrollbar's
 * column when it shows */
int ctui_table_width(const CTUI_TABLE *t, int w, int h);

/* column i's left edge and width in a table whose columns take w (above),
 * as the render lays them out: for an app drawing over a cell (a control
 * of its own where the cell's text is). Row r is at line r - scroll (+ 1
 * with a header) -- once the view's settled: while it glides the rows are
 * drawn on a layer from the eased position. */
void ctui_table_column_span(const CTUI_TABLE *t, int w, int i, int *x,
                            int *width);

/* ("input", CTUI_KEYPRESS_EVENT) and ("input", CTUI_MOUSE_EVENT): each
 * result but NONE and HOVER (a redraw alone) emits a CTUI_VALUE_CHANGED_EVENT (source "table", origin
 * self), value = "moved" | "activate" | "mark" | "sort" | "menu" |
 * "header_menu", enabled = the cursor row (the column for "sort" and
 * "header_menu") */
int ctui_table_handle_keypress(CTUI_WIDGET *self, CTUI_EVENT *ev);
int ctui_table_handle_mouse(CTUI_WIDGET *self, CTUI_EVENT *ev);

#endif
