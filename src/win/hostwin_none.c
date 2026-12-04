/* link/hostwin.h where there's no host to draw an app (Windows: ctui-wm's
 * hosts are Linux's): no window, no pane, nothing adopted -- the app
 * takes its own window (vk/host.h) or its terminal. Built in hostwin.c's
 * place. */
#include "../link/hostwin.h"

#include <stdio.h>

static CTUI_HOSTWIN *none(char *err, size_t n) {
  snprintf(err, n, "no ctui host on this platform");
  return NULL;
}

CTUI_HOSTWIN *ctui_hostwin_open(const char *title, const char *app_id, int w,
                                int h, int *rows, int *cols, char *err,
                                size_t n) {
  (void)title, (void)app_id, (void)w, (void)h, (void)rows, (void)cols;
  return none(err, n);
}

CTUI_HOSTWIN *ctui_hostwin_adopt(int fd, int *rows, int *cols, char *err,
                                 size_t n) {
  (void)fd, (void)rows, (void)cols;
  return none(err, n);
}

CTUI_HOSTWIN *ctui_hostwin_term(int *rows, int *cols, char *err, size_t n) {
  (void)rows, (void)cols;
  return none(err, n);
}

int ctui_hostwin_is_term(const CTUI_HOSTWIN *w) {
  (void)w;
  return 0;
}

int ctui_hostwin_osc(CTUI_HOSTWIN *w, const char *bytes, size_t n) {
  (void)w, (void)bytes, (void)n;
  return -1;
}

void ctui_hostwin_aside(CTUI_HOSTWIN *w, int on) { (void)w, (void)on; }
void ctui_hostwin_attach(CTUI_HOSTWIN *w, CTUI_SCREEN *screen) {
  (void)w, (void)screen;
}

struct CTUI_LINK *ctui_hostwin_link(CTUI_HOSTWIN *w) {
  (void)w;
  return NULL;
}

void ctui_hostwin_title(CTUI_HOSTWIN *w, const char *title) {
  (void)w, (void)title;
}
void ctui_hostwin_close(CTUI_HOSTWIN *w) { (void)w; }

int ctui_hostwin_msg(char *out, size_t cap, const char *name, const char *title,
                     const char *app_id, int w, int h) {
  (void)out, (void)cap, (void)name, (void)title, (void)app_id, (void)w, (void)h;
  return -1;
}
