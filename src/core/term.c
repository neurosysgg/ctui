/* must precede every #include: struct sigaction/sigaction()/sigemptyset()
 * are POSIX, not C11, and -std=c11 sets __STRICT_ANSI__, which suppresses
 * glibc's usual default of exposing them without an explicit feature-test
 * macro. Has to be set before the first system header (even a transitive
 * one, e.g. via "term.h" -> "log.h" -> <stdio.h>) or it's too late --
 * glibc's <features.h> only evaluates it once. */
#define _POSIX_C_SOURCE 200809L

#include "term.h"

#include "ctui_internal.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
/* Windows: no terminal of ctui's (an app has a window of its own,
 * vk/host.h); what's written for one goes to stdout as it is */
#include <io.h>
#define STDOUT_FILENO 1
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static struct termios orig_termios, raw_termios;
#endif
/* orig_termios holds the terminal's own settings: ctui_init() got that
 * far. Without it (a host app on a window of its own, a test) shutdown
 * has no terminal to give back */
static int g_termios_saved = 0;
/* 0 off, else 1 + the tracking level: clicks 1, drag 2, any motion 3 */
static int g_mouse_enabled = 0;
int ctui_g_mouse_pixels = 0;
static int g_focus_enabled = 0;
static int g_kitty_keys_enabled = 0;

/* the pointer's shape: what the terminal was last told ("" = unknown:
 * told nothing yet, or since a suspend) and, while a mouse event is
 * dispatched, what its handlers claimed */
#define POINTER_NAME 32
static char g_pointer_sent[POINTER_NAME];
static char g_pointer_shown[POINTER_NAME] = "default";
static char g_pointer_claim[POINTER_NAME];
static int g_pointer_claiming = 0;
static CTUI_POINTER_FN g_pointer_fn;
static void *g_pointer_ctx;

volatile sig_atomic_t ctui_g_resize_pending = 0;
int ctui_g_winch_pipe[2] = {-1, -1};
unsigned int ctui_g_gfx_mode = 0;

int ctui_term_write(const void *buf, size_t len) {
  static int said;
  const char *p = buf;
  while (len > 0) {
#ifdef _WIN32
    const int n = _write(STDOUT_FILENO, p, len > 1u << 30 ? 1u << 30 : (unsigned)len);
#else
    const ssize_t n = write(STDOUT_FILENO, p, len);
#endif
    if (n > 0) {
      p += n;
      len -= (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
#ifndef _WIN32
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      struct pollfd pfd = {.fd = STDOUT_FILENO, .events = POLLOUT};
      if (poll(&pfd, 1, 1000) > 0) {
        continue;
      }
    }
#endif
    if (!said) {
      said = 1;
      ctui_logf(E_WRN, "[CTUI:TERM] - output: %zu bytes not written (%s)\n",
                len, n < 0 ? strerror(errno) : "nothing taken");
    }
    return 0;
  }
  return 1;
}

#ifndef _WIN32
static void handle_sigwinch(int sig) {
  (void)sig;
  ctui_g_resize_pending = 1;
  if (ctui_g_winch_pipe[1] >= 0) {
    int saved = errno;
    ssize_t r = write(ctui_g_winch_pipe[1], "w", 1); /* full: one's there */
    (void)r;
    errno = saved;
  }
}
#endif

/* highest single CTUI_GFX_MODE tier actually present in caps -- used to
 * negotiate down when the requested tier isn't there. Tiers are
 * cumulative in what ctui_gfx_detect_caps() sets (a KITTY terminal's caps
 * also carries TRUECOLOR/ANSI256's bits), so checking top-down and
 * returning the first hit is enough. */
static CTUI_GFX_MODE gfx_max_supported(unsigned int caps) {
  if (caps & CTUI_GFX_KITTY) {
    return CTUI_GFX_KITTY;
  }
  if (caps & CTUI_GFX_TRUECOLOR) {
    return CTUI_GFX_TRUECOLOR;
  }
  if (caps & CTUI_GFX_ANSI256) {
    return CTUI_GFX_ANSI256;
  }
  return CTUI_GFX_ANSI16;
}

int ctui_init(int verbosity, CTUI_GFX_MODE *mode) {
  ctui_log_init(verbosity);
#ifdef _WIN32
  (void)mode;
  (void)gfx_max_supported;
  ctui_log(E_ERR, "[CTUI:TERM] - no terminal on Windows: a window only\n");
  return -1;
#else

  unsigned int caps = ctui_gfx_detect_caps();
  if (!(caps & CTUI_GFX_ANSI16)) {
    ctui_log(E_ERR,
             "[CTUI:GFX] - ANSI16 floor unsupported by this terminal, "
             "cannot continue\n");
    return -1;
  }
  if (!(caps & (unsigned int)*mode)) {
    CTUI_GFX_MODE negotiated = gfx_max_supported(caps);
    ctui_logf(E_WRN,
              "[CTUI:GFX] - requested mode 0x%x not supported @ tick %d "
              "(caps=0x%x), negotiating down to 0x%x\n",
              (unsigned int)*mode, ctui_tick_advance(), caps,
              (unsigned int)negotiated);
    *mode = negotiated;
  }
  ctui_g_gfx_mode = (unsigned int)*mode;
  ctui_logf(E_INF, "[CTUI:GFX] - negotiated mode 0x%x @ tick %d\n",
            ctui_g_gfx_mode, ctui_tick_advance());

  ctui_tick_advance();
  if (tcgetattr(STDIN_FILENO, &orig_termios) == -1) {
    ctui_log(E_ERR, "[CTUI:TERM] - error retrieving termios struct\n");
    return -1;
  }
  g_termios_saved = 1;
  ctui_tick_advance();

  struct termios raw = orig_termios;
  raw.c_lflag &= ~(unsigned)(ECHO | ICANON | ISIG | IEXTEN);
  raw.c_iflag &= ~(unsigned)(IXON | ICRNL | BRKINT | INPCK | ISTRIP);
  raw.c_oflag &= ~(unsigned)(OPOST);
  raw.c_cflag |= CS8;
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  ctui_tick_advance();

  raw_termios = raw;
  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
    ctui_log(E_ERR, "[CTUI:TERM] - TCSAFLUSH error\n");
    return -1;
  }
  ctui_tick_advance();

  /* no SA_RESTART: we want blocking read() in ctui_input_loop() to return
   * EINTR on SIGWINCH so the event loop can react to the resize promptly
   * instead of waiting for the next keypress */
  if (ctui_g_winch_pipe[0] < 0 && pipe(ctui_g_winch_pipe) == 0) {
    for (int i = 0; i < 2; i++) {
      fcntl(ctui_g_winch_pipe[i], F_SETFL,
            fcntl(ctui_g_winch_pipe[i], F_GETFL) | O_NONBLOCK);
      fcntl(ctui_g_winch_pipe[i], F_SETFD, FD_CLOEXEC);
    }
  }
  struct sigaction sa = {0};
  sa.sa_handler = handle_sigwinch;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGWINCH, &sa, NULL);
  ctui_logf(E_INF, "[CTUI:TERM] - SIGWINCH handler installed @ tick %d\n",
            ctui_tick_advance());

  /* Phase 6: only worth probing t=s support once the negotiated tier is
   * actually CTUI_GFX_KITTY -- for every other tier there's no Kitty
   * transport question to answer at all. Raw mode is already active at
   * this point (byte-level, unbuffered stdin reads, required for the
   * probe's own bounded read of the terminal's APC reply); doing this
   * before the alternate-screen switch just below means a probe that
   * somehow printed anything visible (it shouldn't -- a=q never
   * displays) would land on the normal screen, not linger into the
   * app's own alt-screen frame. */
  if (ctui_g_gfx_mode == CTUI_GFX_KITTY) {
    ctui_gfx_kitty_probe_shm();
  }

  /* alternate screen buffer + hide cursor */
  printf("\x1b[?1049h\x1b[?25l");
  fflush(stdout);
  ctui_logf(E_INF,
            "[CTUI:INIT] - init complete @ tick %d, alternate screen buffer "
            "active\n",
            ctui_tick_advance());
  return 0;
#endif
}

static void mouse_on(int level) {
  printf(level == 3   ? "\x1b[?1000h\x1b[?1003h\x1b[?1006h"
         : level == 2 ? "\x1b[?1000h\x1b[?1002h\x1b[?1006h"
                      : "\x1b[?1000h\x1b[?1006h");
  if (ctui_g_mouse_pixels) {
    printf("\x1b[?1016h");
  }
}

/* every mode ctui turned on, off again (the flags stay: for a resume) */
static void modes_off(void) {
  if (g_mouse_enabled) {
    printf("%s\x1b[?1006l\x1b[?1003l\x1b[?1002l\x1b[?1000l",
           ctui_g_mouse_pixels ? "\x1b[?1016l" : "");
  }
  if (g_focus_enabled) {
    printf("\x1b[?1004l");
  }
  if (g_kitty_keys_enabled) {
    printf("\x1b[<u");
  }
  printf("\x1b[?25h\x1b[?1049l");
}

/* the shape told to the terminal when it differs from what it was last
 * told (only while the mouse is ours: a test or a pipe gets no bytes) */
static void pointer_send(const char *name) {
  snprintf(g_pointer_shown, sizeof g_pointer_shown, "%s",
           name && *name ? name : "default");
  if ((!g_mouse_enabled && !g_pointer_fn) ||
      strcmp(g_pointer_sent, g_pointer_shown) == 0) {
    return;
  }
  snprintf(g_pointer_sent, sizeof g_pointer_sent, "%s", g_pointer_shown);
  if (g_pointer_fn) {
    g_pointer_fn(g_pointer_ctx, g_pointer_sent);
    return;
  }
  printf("\x1b]22;=%s\x1b\\", g_pointer_sent);
  fflush(stdout);
}

/* back to the default arrow before the terminal goes to someone else */
static void pointer_reset(void) {
  if (!g_pointer_fn && g_pointer_sent[0] &&
      strcmp(g_pointer_sent, "default") != 0) {
    printf("\x1b]22;=default\x1b\\");
  }
  g_pointer_sent[0] = '\0';
}

void ctui_pointer_shape(const char *name) {
  if (g_pointer_claiming) {
    snprintf(g_pointer_claim, sizeof g_pointer_claim, "%s",
             name && *name ? name : "default");
    return;
  }
  pointer_send(name);
}

const char *ctui_pointer_current(void) { return g_pointer_shown; }

void ctui_pointer_set_sink(CTUI_POINTER_FN fn, void *ctx) {
  g_pointer_fn = fn;
  g_pointer_ctx = ctx;
  g_pointer_sent[0] = '\0';
}

void ctui_pointer_begin(void) {
  g_pointer_claiming = 1;
  g_pointer_claim[0] = '\0';
}

void ctui_pointer_end(void) {
  g_pointer_claiming = 0;
  pointer_send(g_pointer_claim);
}

void ctui_suspend(void) {
  ctui_logf(E_INF, "[CTUI:TERM] - suspended @ tick %d\n",
            ctui_tick_advance());
  pointer_reset();
  modes_off();
  fflush(stdout);
#ifndef _WIN32
  tcsetattr(STDIN_FILENO, TCSADRAIN, &orig_termios);
#endif
}

void ctui_resume(void) {
#ifndef _WIN32
  tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw_termios);
#endif
  printf("\x1b[?1049h\x1b[?25l");
  if (g_mouse_enabled) {
    mouse_on(g_mouse_enabled);
  }
  if (g_focus_enabled) {
    printf("\x1b[?1004h");
  }
  if (g_kitty_keys_enabled) {
    printf("\x1b[>%du", g_kitty_keys_enabled);
  }
  fflush(stdout);
  ctui_g_resize_pending = 1; /* a full redraw, at whatever size it is now */
  ctui_logf(E_INF, "[CTUI:TERM] - resumed @ tick %d\n", ctui_tick_advance());
}

void ctui_mouse_enable(int track_motion) {
  int level = track_motion == CTUI_MOUSE_TRACK_ANY    ? 3
              : track_motion == CTUI_MOUSE_TRACK_DRAG ? 2
                                                      : 1;
  if (level <= g_mouse_enabled) {
    return; /* already at least that: setting a lower mode would drop it */
  }
  /* 1000 = press/release, 1002 = motion with a button held, 1003 = any
   * motion (each replaces the one before), 1006 = SGR encoding (no
   * 223-column limit, unambiguous release button) */
  mouse_on(level);
  fflush(stdout);
  g_mouse_enabled = level;
  ctui_logf(E_INF, "[CTUI:TERM] - mouse reporting on @ tick %d (motion=%d)\n",
            ctui_tick_advance(), track_motion);
}

void ctui_mouse_pixels_enable(void) {
  if (ctui_g_mouse_pixels) {
    return;
  }
  /* 1016 = SGR-Pixels: the same reports, x/y in pixels of the window;
   * a terminal without it ignores the mode and keeps sending cells,
   * which the replies can't tell apart -- so only ask where the cell
   * size is known (resolve_mouse() needs it for row/col) */
  int cw, ch;
  if (ctui_cell_px(&cw, &ch) != 0) {
    ctui_logf(E_WRN,
              "[CTUI:TERM] - pixel mouse not turned on: the cell size is "
              "unknown @ tick %d\n",
              ctui_tick_advance());
    return;
  }
  ctui_g_mouse_pixels = 1;
  if (g_mouse_enabled) {
    printf("\x1b[?1016h");
    fflush(stdout);
  }
  ctui_logf(E_INF, "[CTUI:TERM] - pixel mouse reports on @ tick %d\n",
            ctui_tick_advance());
}

int ctui_g_scroll_fine = 0;
static void (*g_fine_sink)(void *ctx);
static void *g_fine_ctx;

void ctui_mouse_scroll_fine_set_sink(void (*fn)(void *ctx), void *ctx) {
  g_fine_sink = fn;
  g_fine_ctx = ctx;
}

void ctui_mouse_scroll_fine(void) {
  if (ctui_g_scroll_fine) {
    return;
  }
  ctui_g_scroll_fine = 1;
  if (g_fine_sink) {
    g_fine_sink(g_fine_ctx);
  }
  ctui_logf(E_INF, "[CTUI:TERM] - fine scrolling asked for @ tick %d\n",
            ctui_tick_advance());
}

int ctui_mouse_scroll_fine_on(void) { return ctui_g_scroll_fine; }

static int g_cell_w = 0, g_cell_h = 0;

void ctui_cell_px_set(int cw, int ch) {
  g_cell_w = cw;
  g_cell_h = ch;
}

int ctui_cell_px(int *cw, int *ch) {
  if (g_cell_w > 0 && g_cell_h > 0) {
    *cw = g_cell_w;
    *ch = g_cell_h;
    return 0;
  }
#ifdef _WIN32
  return -1; /* no terminal to ask */
#else
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0 || !ws.ws_col || !ws.ws_row ||
      !ws.ws_xpixel || !ws.ws_ypixel) {
    return -1;
  }
  *cw = ws.ws_xpixel / ws.ws_col;
  *ch = ws.ws_ypixel / ws.ws_row;
  return *cw > 0 && *ch > 0 ? 0 : -1;
#endif
}

void ctui_focus_enable(void) {
  printf("\x1b[?1004h");
  fflush(stdout);
  g_focus_enabled = 1;
  ctui_logf(E_INF, "[CTUI:TERM] - focus reporting on @ tick %d\n",
            ctui_tick_advance());
}

/* kitty's flags 1 (disambiguate), 2 (event types), 4 (alternate keys:
 * the shifted one) and 8 (every key as an escape code: else a key that
 * types text never reports its release) */
#define KITTY_KEYS_EVENTS 15

void ctui_kitty_keys_enable_events(void) {
  /* pushed like ctui_kitty_keys_enable()'s, or the flags of the entry it
   * pushed raised (one pop at shutdown either way) */
  if (g_kitty_keys_enabled) {
    printf("\x1b[=%d;1u", KITTY_KEYS_EVENTS);
  } else {
    printf("\x1b[>%du", KITTY_KEYS_EVENTS);
  }
  fflush(stdout);
  g_kitty_keys_enabled = KITTY_KEYS_EVENTS;
  ctui_logf(E_INF, "[CTUI:TERM] - kitty key events on @ tick %d\n",
            ctui_tick_advance());
}

void ctui_kitty_keys_enable(void) {
  if (g_kitty_keys_enabled) {
    return; /* on already (one entry pushed, one popped at shutdown) */
  }
  /* push flags 1 (disambiguate) onto the terminal's stack; popped at
   * shutdown, so whatever ran before gets its own flags back */
  printf("\x1b[>1u");
  fflush(stdout);
  g_kitty_keys_enabled = 1;
  ctui_logf(E_INF, "[CTUI:TERM] - kitty keyboard protocol on @ tick %d\n",
            ctui_tick_advance());
}

void ctui_shutdown(void) {
  ctui_logf(E_INF, "[CTUI:INIT] - shutting down @ tick %d\n",
            ctui_tick_advance());
  /* before the log closes, so a failure here is still loggable: unlink
   * any Phase 6 t=s segment the terminal never got around to reading.
   * A no-op on every non-Kitty tier (nothing was ever tracked) -- see
   * ctui_gfx_kitty_shm_reap()'s own doc comment. */
  ctui_gfx_kitty_shm_reap();
  if (!g_termios_saved) {
    ctui_log(E_INF, "[CTUI:INIT] - no terminal was taken: none restored\n");
  }
  ctui_log_shutdown();
  if (g_termios_saved) {
    pointer_reset();
    modes_off();
    fflush(stdout);
#ifndef _WIN32
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
#endif
    g_termios_saved = 0;
  }
  g_mouse_enabled = g_focus_enabled = g_kitty_keys_enabled = 0;
  ctui_g_mouse_pixels = 0;
  ctui_g_scroll_fine = 0;
}

void ctui_get_termsize(/*ref*/ int *rows, /*ref*/ int *cols) {
#ifdef _WIN32
  *rows = 24;
  *cols = 60;
  ctui_logf(E_WRN, "[CTUI:TERM] - no terminal on Windows: %dx%d @ tick %d\n",
            *cols, *rows, ctui_tick_advance());
#else
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1 || ws.ws_col == 0) {
    *rows = 24;
    *cols = 60;
    ctui_logf(E_WRN,
              "[CTUI:TERM] - TIOCGWINSZ failed @ tick %d, falling back to "
              "%dx%d\n",
              ctui_tick_advance(), *cols, *rows);
  } else {
    *rows = ws.ws_row;
    *cols = ws.ws_col;
    ctui_logf(E_INF, "[CTUI:TERM] - terminal size %dx%d @ tick %d\n", *cols,
              *rows, ctui_tick_advance());
  }
#endif
}
