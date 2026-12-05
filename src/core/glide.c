/* clock_gettime() is POSIX, not C11 */
#define _POSIX_C_SOURCE 200809L

#include "glide.h"

#include "timer.h"

#include <math.h>
#include <time.h>

double ctui_glide_ease(double pos, double to, uint64_t dt_ns) {
  double ms = (double)dt_ns / 1e6;
  pos += (to - pos) * (1.0 - exp(-ms / CTUI_GLIDE_TAU_MS));
  return fabs(to - pos) < 0.5 ? to : pos;
}

uint64_t ctui_glide_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int ctui_glide_follow_at(CTUI_GLIDE *g, int to, int ch, int far,
                         uint64_t now_ns, int *row, int *dy) {
  if (ch <= 0) {
    *row = to;
    *dy = 0;
    g->on = g->moving = 0;
    return 0;
  }
  double target = (double)to * ch;
  if (!g->on) {
    g->pos = target;
    g->on = 1;
  } else if (g->pos != target) {
    if (!g->moving) {
      g->at_ns = now_ns; /* it starts now: this frame as it was */
    }
    if (fabs(target - g->pos) > (double)(far > 0 ? far : 1) * ch) {
      g->pos = target;
    } else {
      g->pos = ctui_glide_ease(g->pos, target,
                               now_ns > g->at_ns ? now_ns - g->at_ns : 0);
    }
  }
  g->at_ns = now_ns;
  g->moving = g->pos != target;
  long p = lround(g->pos);
  long r = p >= 0 ? p / ch : -((-p + ch - 1) / ch);
  *row = (int)r;
  *dy = (int)(p - r * ch);
  return g->moving;
}

int ctui_glide_follow(CTUI_GLIDE *g, int to, int ch, int far, int *row,
                      int *dy) {
  int moving = ctui_glide_follow_at(g, to, ch, far, ctui_glide_now(), row, dy);
  if (moving) {
    ctui_timer_frame(CTUI_GLIDE_STEP_MS);
  }
  return moving;
}

void ctui_glide_reset(CTUI_GLIDE *g) { *g = (CTUI_GLIDE){0}; }
