#ifndef CTUI_GLIDE_H
#define CTUI_GLIDE_H

#include <stdint.h>

/* A view gliding to its row (ctui-wm's notes/mouse.md, s5): a list keeps
 * its logical first row as ever (a key, the wheel or the scrollbar jump it
 * there) and draws itself from a position easing after it, in pixels, on
 * a scroll layer (compositor.h) -- the row it starts at and the pixels
 * it's drawn up by. The ease is exponential (CTUI_GLIDE_TAU_MS: a three-row
 * step ~95 % there in 75 ms), stepped by frames a render asks for
 * (ctui_timer_frame()); a jump further than `far` rows lands at once
 * (Home, End, another list). Pure but for the clock. */

#define CTUI_GLIDE_TAU_MS 25.0
/* a step: about the display's rate while a view moves */
#define CTUI_GLIDE_STEP_MS 7

typedef struct {
  double pos;     /* the drawn position, pixels from row 0 */
  uint64_t at_ns; /* its last step (CLOCK_MONOTONIC) */
  int on;         /* pos is set (a view's first frame lands at once) */
  int moving;     /* pos short of the target at the last step */
} CTUI_GLIDE;

/* pos eased dt_ns toward to; within half a pixel: there */
double ctui_glide_ease(double pos, double to, uint64_t dt_ns);

/* CLOCK_MONOTONIC in ns */
uint64_t ctui_glide_now(void);

/* the view at row `to`, rows ch pixels high: the row to draw from into
 * *row and the pixels it's drawn up by into *dy (0 <= dy < ch); 1 while
 * it's still on its way (and a frame asked for), 0 settled. ch <= 0 (no
 * pixels): the row itself */
int ctui_glide_follow(CTUI_GLIDE *g, int to, int ch, int far, int *row,
                      int *dy);
/* the same at now_ns, without asking for a frame (the tests) */
int ctui_glide_follow_at(CTUI_GLIDE *g, int to, int ch, int far,
                         uint64_t now_ns, int *row, int *dy);

/* forgets the position: the next follow lands at once (a list refilled,
 * another folder) */
void ctui_glide_reset(CTUI_GLIDE *g);

#endif
