/* must precede every #include, same reasoning as term.c's own copy of
 * this comment: shm_open()/poll()/clock_gettime() are POSIX, not C11,
 * and -std=c11 sets __STRICT_ANSI__ which suppresses glibc's exposure of
 * them without this. */
#define _POSIX_C_SOURCE 200809L

#include "gfx.h"

#include "kitty.h"

#include "cell.h"
#include "ctui_internal.h"
#include "deflate.h"
#include "log.h"
#include "profile.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
/* Windows: no terminal's graphics -- a window's go through the sink
 * (vk/host.h), whose calls come before any of the terminal's transports.
 * Those still build: stdout is never a terminal here, so t=s is never
 * probed (g_kitty_shm_supported 0) and its calls below fail as they would
 * without /dev/shm; images are heap buffers (UCRT's aligned ones) */
#include <io.h>
#include <malloc.h>
#include <process.h>
#define STDOUT_FILENO 1
#define POLLIN 1
#define POLLOUT 4
#define MAP_FAILED ((void *)-1)
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
struct pollfd {
  int fd;
  short events, revents;
};
static inline int isatty_(int fd) {
  (void)fd;
  return 0;
}
#define isatty isatty_
static inline int poll(struct pollfd *p, unsigned n, int ms) {
  (void)p, (void)n, (void)ms;
  return -1;
}
static inline int shm_open(const char *name, int flags, int mode) {
  (void)name, (void)flags, (void)mode;
  errno = ENOSYS;
  return -1;
}
static inline int shm_unlink(const char *name) {
  (void)name;
  return -1;
}
static inline void *mmap(void *at, size_t n, int prot, int flags, int fd,
                         long off) {
  (void)at, (void)n, (void)prot, (void)flags, (void)fd, (void)off;
  return MAP_FAILED;
}
static inline int munmap(void *at, size_t n) {
  (void)at, (void)n;
  return -1;
}
static inline int ftruncate(int fd, long n) {
  (void)fd, (void)n;
  return -1;
}
static inline int link(const char *from, const char *to) {
  (void)from, (void)to;
  errno = ENOSYS;
  return -1;
}
#define write(fd, buf, n) _write(fd, buf, (unsigned)(n))
#define close _close
#define unlink _unlink
#define getpid _getpid
#define aligned_alloc(a, n) _aligned_malloc(n, a)
#define heap_free _aligned_free
#else
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#define heap_free free
#endif

unsigned int ctui_gfx_detect_caps(void) {
  unsigned int caps = CTUI_GFX_ANSI16;

  const char *term = getenv("TERM");
  const char *colorterm = getenv("COLORTERM");
  const char *kitty_window = getenv("KITTY_WINDOW_ID");

  if (term && strstr(term, "256color")) {
    caps |= CTUI_GFX_ANSI256;
  }

  if (colorterm &&
      (strcmp(colorterm, "truecolor") == 0 || strcmp(colorterm, "24bit") == 0)) {
    /* a truecolor terminal is a 256-color terminal too */
    caps |= CTUI_GFX_TRUECOLOR | CTUI_GFX_ANSI256;
  }

  /* ctui-wm's ctui-term speaks kitty's graphics protocol too (its
   * libghostty-vt keeps the pictures, its host draws them) */
  const char *program = getenv("TERM_PROGRAM");
  int ctui_term = program && strcmp(program, "ctui-term") == 0;
  if (kitty_window || ctui_term || (term && strcmp(term, "xterm-kitty") == 0)) {
    /* kitty implies both text tiers below it */
    caps |= CTUI_GFX_KITTY | CTUI_GFX_TRUECOLOR | CTUI_GFX_ANSI256;
  }

  ctui_logf(E_INF,
            "[CTUI:GFX] - detected caps 0x%x @ tick %d (TERM=%s, "
            "COLORTERM=%s, KITTY_WINDOW_ID=%s)\n",
            caps, ctui_tick_advance(), term ? term : "(unset)",
            colorterm ? colorterm : "(unset)",
            kitty_window ? kitty_window : "(unset)");
  return caps;
}

/* xterm's standard 16-color palette, normal-intensity half (indices 0-7,
 * matching CTUI_COLOR_BLACK..WHITE) -- see the doc comment on
 * ctui_gfx_ansi16_rgb() in gfx.h for what this table is/isn't claiming. */
static const unsigned char ctui_ansi16_rgb_table[9][3] = {
    [CTUI_COLOR_DEFAULT] = {0, 0, 0},     [CTUI_COLOR_BLACK] = {0, 0, 0},
    [CTUI_COLOR_RED] = {205, 0, 0},       [CTUI_COLOR_GREEN] = {0, 205, 0},
    [CTUI_COLOR_YELLOW] = {205, 205, 0},  [CTUI_COLOR_BLUE] = {0, 0, 238},
    [CTUI_COLOR_MAGENTA] = {205, 0, 205}, [CTUI_COLOR_CYAN] = {0, 205, 205},
    [CTUI_COLOR_WHITE] = {229, 229, 229},
};

void ctui_gfx_ansi16_rgb(unsigned char color, unsigned char *r,
                         unsigned char *g, unsigned char *b) {
  const unsigned char *rgb =
      ctui_ansi16_rgb_table[color <= CTUI_COLOR_WHITE ? color : 0];
  *r = rgb[0];
  *g = rgb[1];
  *b = rgb[2];
}

/* kitty splits the *encoded* payload into chunks, not the raw pixel data
 * -- concatenation happens terminal-side after base64-decoding every
 * chunk in sequence, so any byte offset into the encoded string is a
 * valid split point. 4096 matches the protocol spec's own chunk-size
 * guidance. */
#define CTUI_KITTY_CHUNK 4096

static const CTUI_GFX_SINK *g_sink;
static void *g_sink_ctx;

void ctui_gfx_set_sink(const CTUI_GFX_SINK *sink, void *ctx) {
  g_sink = sink;
  g_sink_ctx = ctx;
  ctui_logf(E_INF, "[CTUI:GFX] - graphics sink %s @ tick %d\n",
            sink ? "set" : "cleared (the terminal)", ctui_tick_advance());
}

int ctui_gfx_sunk(void) { return g_sink != NULL; }

int ctui_gfx_place_rgba(unsigned int image_id, const unsigned char *rgba,
                        int width, int height, int cols, int rows) {
  if (!g_sink) {
    return -1;
  }
  g_sink->place_rgba(g_sink_ctx, image_id, rgba, width, height, cols, rows);
  return 0;
}

int ctui_gfx_display_px(int row, int col, int cell_cols, int cell_rows, int x,
                        int y, int w, int h, const unsigned char *rgba,
                        int width, int height, unsigned int image_id, int z) {
  if (!g_sink) {
    return -1;
  }
  g_sink->display_px(g_sink_ctx, row, col, cell_cols, cell_rows, x, y, w, h,
                     rgba, width, height, image_id, z);
  return 0;
}

int ctui_gfx_wipe(unsigned int image_id, unsigned int left_id,
                  unsigned int marker_id, double x, double px_per_s,
                  double x_end) {
  if (!g_sink) {
    return -1;
  }
  g_sink->wipe(g_sink_ctx, image_id, left_id, marker_id, x, px_per_s, x_end);
  return 0;
}

void ctui_gfx_set_mode(unsigned int mode) {
  ctui_g_gfx_mode = mode;
  ctui_logf(E_INF, "[CTUI:GFX] - tier set to 0x%x @ tick %d\n", mode,
            ctui_tick_advance());
}

/* Phase 5a: every escape fragment ctui_gfx_kitty_display()/
 * ctui_gfx_kitty_delete() used to write() individually (the CUP escape,
 * every chunk's key-list prefix, every chunk's base64 body, every chunk's
 * terminator) now appends here instead -- one real write() per frame,
 * issued by ctui_gfx_kitty_flush(), instead of dozens. Same growable,
 * high-water-mark, never-shrinks shape as core/widget.c's gfx_pending
 * array: capacity only ever grows, len resets to 0 once flushed. */
static char *g_kitty_batch = NULL;
static size_t g_kitty_batch_len = 0, g_kitty_batch_cap = 0;

static void kitty_batch_append(const void *data, size_t len) {
  if (g_kitty_batch_len + len > g_kitty_batch_cap) {
    g_kitty_batch_cap = g_kitty_batch_cap ? g_kitty_batch_cap * 2 : 8192;
    while (g_kitty_batch_len + len > g_kitty_batch_cap) {
      g_kitty_batch_cap *= 2;
    }
    g_kitty_batch = realloc(g_kitty_batch, g_kitty_batch_cap);
  }
  memcpy(g_kitty_batch + g_kitty_batch_len, data, len);
  g_kitty_batch_len += len;
}

void ctui_gfx_kitty_flush(void) {
  if (g_sink) {
    if (g_kitty_batch_len > 0) {
      ctui_logf(E_WRN,
                "[CTUI:GFX] - %zu bytes of terminal-only kitty escapes "
                "dropped (graphics sink) @ tick %d\n",
                g_kitty_batch_len, ctui_tick_advance());
      g_kitty_batch_len = 0;
    }
    g_sink->flush(g_sink_ctx);
    return;
  }
  CTUI_PROFILE_SPAN sp = ctui_profile_begin();
  if (g_kitty_batch_len > 0) {
    ctui_term_write(g_kitty_batch, g_kitty_batch_len);
  }
  ctui_profile_end(sp, "gfx.kitty_batch_flush");
  g_kitty_batch_len = 0;
}

/* Phase 5b: our own encoder's correctness is the actual risk here (no
 * env var signals a real Kitty terminal's o=z support is broken, and o=z
 * is spec-mandated), not terminal compatibility -- so this is a plain
 * runtime toggle, not a CTUI_GFX_MODE bit. Default on. */
static int g_kitty_compression_enabled = 1;

void ctui_gfx_kitty_set_compression(int enabled) {
  g_kitty_compression_enabled = enabled ? 1 : 0;
  ctui_logf(E_INF,
            "[CTUI:GFX] - kitty compression %s @ tick %d\n",
            g_kitty_compression_enabled ? "enabled" : "disabled",
            ctui_tick_advance());
}

/* Phase 6: -1 = not yet probed, 0 = probed and unsupported, 1 = probed
 * and supported. Cached once per process by ctui_gfx_kitty_probe_shm()
 * (called from ctui_init(), term.c) so every later
 * ctui_gfx_kitty_display() call just branches on this instead of
 * re-probing per frame. A value of -1 reaching ctui_gfx_kitty_display()
 * (e.g. a headless caller that never went through ctui_init()) is
 * treated the same as 0 -- fall back to t=d -- by the plain `== 1` check
 * at the call site below, not a separate branch. */
static int g_kitty_shm_supported = -1;

/* monotonic per-process counter: every shm segment this file ever opens
 * (probe or real frame) gets a unique name, never reused across calls.
 * Reusing a name across frames would race a slow-to-shm_unlink() prior
 * transmission (the terminal is responsible for unlinking, on its own
 * schedule -- see GFX_DESIGN.md's Phase 6) against this frame's
 * shm_open(O_EXCL); a fresh name every time sidesteps that entirely
 * instead of trying to detect/recover from the collision. */
static unsigned long g_kitty_shm_seq = 0;

static void kitty_shm_name(char *buf, size_t cap, unsigned long seq) {
  snprintf(buf, cap, "/ctui-k-%d-%lu", (int)getpid(), seq);
}

/* snprintf() returns the length it *would* have written, which is >= cap
 * on truncation -- handing that straight to write()/kitty_batch_append()
 * as a length reads past the buffer. Every control string built below is
 * comfortably inside its buffer today; this is what keeps that true if a
 * future key or a longer shm name ever changes the arithmetic. */
static size_t clamp_snprintf_len(int n, size_t cap) {
  if (n < 0) {
    return 0;
  }
  return (size_t)n >= cap ? cap - 1 : (size_t)n;
}

/* Phase 6 shm reaping. Per the Kitty spec the *terminal* unlinks a t=s
 * segment once it has read it, which is why kitty_display_shm() doesn't
 * -- unlinking from this side would race a terminal that hasn't opened
 * the name yet. But that leaves nothing responsible for a segment the
 * terminal never reads: an image kitty refuses before opening it (the
 * refusal is only logged), a terminal that crashes or detaches, or
 * this process exiting between the write and the terminal's read. Each
 * orphan is a whole frame's payload sitting in /dev/shm, i.e. in RAM, and
 * at 50fps across several widgets that accumulates fast.
 *
 * So: remember the last CTUI_KITTY_SHM_TRACKED names and unlink each one
 * as its slot gets reused, plus everything still outstanding at
 * ctui_shutdown(). By the time a slot comes back around the terminal has
 * long since read and unlinked that segment, so the unlink almost always
 * fails with ENOENT -- which is exactly the intended outcome, and why the
 * return value is ignored. The one case it succeeds is the case this
 * exists for. Bounds the worst case at CTUI_KITTY_SHM_TRACKED orphans
 * rather than one per frame forever. */
#define CTUI_KITTY_SHM_TRACKED 64
static char g_kitty_shm_live[CTUI_KITTY_SHM_TRACKED][64];
static int g_kitty_shm_live_next = 0;

static void kitty_shm_track(const char *name) {
  char *slot = g_kitty_shm_live[g_kitty_shm_live_next];
  if (slot[0] != '\0') {
    shm_unlink(slot); /* ENOENT expected -- see the doc comment above */
  }
  snprintf(slot, sizeof(g_kitty_shm_live[0]), "%s", name);
  g_kitty_shm_live_next = (g_kitty_shm_live_next + 1) % CTUI_KITTY_SHM_TRACKED;
}

static void kitty_images_reap(void);

void ctui_gfx_kitty_shm_reap(void) {
  for (int i = 0; i < CTUI_KITTY_SHM_TRACKED; i++) {
    if (g_kitty_shm_live[i][0] != '\0') {
      shm_unlink(g_kitty_shm_live[i]);
      g_kitty_shm_live[i][0] = '\0';
    }
  }
  kitty_images_reap();
}

/* true if buf (len bytes, a raw APC reply captured off stdin) contains a
 * success reply keyed to image_id, e.g. "\x1b_Gi=1;OK\x1b\\" -- factored
 * out of ctui_gfx_kitty_probe_shm() purely so the parsing itself is
 * unit-testable without a real terminal (tests/kitty_protocol_test.c
 * forward-declares this the same way it already gray-box-declares
 * ctui_g_gfx_mode; not part of the public gfx.h surface, same reasoning).
 * Deliberately loose -- scans for "i=<id>" then requires "OK" right
 * after the next ';', rather than a strict grammar parse, since a real
 * terminal's reply is one short trusted line, not adversarial input. */
int ctui_gfx_kitty_reply_is_ok(const char *buf, size_t len,
                               unsigned int image_id) {
  if (buf == NULL || len == 0) {
    return 0;
  }
  char needle[32];
  int needle_len = snprintf(needle, sizeof needle, "i=%u", image_id);
  for (size_t i = 0; i + (size_t)needle_len <= len; i++) {
    if (memcmp(buf + i, needle, (size_t)needle_len) != 0) {
      continue;
    }
    /* "i=1" must not match the "i=1" prefix of "i=10" -- the id has to
     * end where the needle does. Only reachable today via the probe,
     * which always uses image_id 1, but a reply keyed to a different
     * image is not evidence about this one. */
    size_t after_id = i + (size_t)needle_len;
    if (after_id < len && buf[after_id] >= '0' && buf[after_id] <= '9') {
      continue;
    }
    for (size_t j = after_id; j < len; j++) {
      if (buf[j] != ';') {
        continue;
      }
      return j + 2 < len && buf[j + 1] == 'O' && buf[j + 2] == 'K';
    }
  }
  return 0;
}

/* Locates the Kitty APC reply inside a raw probe read, so everything
 * that *isn't* the reply can be handed back to core/input.c rather than
 * discarded. A Kitty reply is "ESC _ G <payload> ESC \" -- anything
 * before or after that span is not ours: it is real terminal input that
 * happened to arrive during the probe's window, most often a keystroke
 * typed while the app was still starting up.
 *
 * On success writes the span to *start and *end (end is one past the
 * final byte of the terminator) and returns 1. Returns 0 when there is
 * no APC
 * introducer at all -- the common non-Kitty case, where the entire
 * buffer is foreign input.
 *
 * An introducer with no terminator is reported as a span running to the
 * end of the buffer: a truncated reply is still ours, and replaying half
 * an escape sequence as keystrokes would be worse than dropping it.
 *
 * Non-static and absent from gfx.h for the same reason
 * ctui_gfx_kitty_reply_is_ok() above is: not an app-facing call, just
 * factored out so the parsing is unit-testable without a live terminal
 * (tests/kitty_protocol_test.c forward-declares it). */
int ctui_gfx_kitty_apc_span(const char *buf, size_t len, size_t *start,
                            size_t *end) {
  if (buf == NULL || len < 3 || start == NULL || end == NULL) {
    return 0;
  }
  for (size_t i = 0; i + 2 < len; i++) {
    if (buf[i] != '\x1b' || buf[i + 1] != '_' || buf[i + 2] != 'G') {
      continue;
    }
    *start = i;
    for (size_t j = i + 3; j + 1 < len; j++) {
      if (buf[j] == '\x1b' && buf[j + 1] == '\\') {
        *end = j + 2;
        return 1;
      }
    }
    *end = len; /* introducer but no terminator -- see above */
    return 1;
  }
  return 0;
}

/* 1 once buf holds a whole APC reply, introducer to terminator: what
 * ctui_gfx_kitty_probe_shm() stops reading at, instead of sitting out its
 * timeout. Non-static and absent from gfx.h like apc_span() above, for
 * tests/kitty_protocol_test.c. */
int ctui_gfx_kitty_apc_complete(const char *buf, size_t len) {
  size_t start = 0, end = 0;
  return ctui_gfx_kitty_apc_span(buf, len, &start, &end) && end - start >= 5 &&
         buf[end - 2] == '\x1b' && buf[end - 1] == '\\';
}

/* how long ctui_gfx_kitty_probe_shm() waits for a reply before assuming
 * the terminal either doesn't support t=s or isn't a real Kitty terminal
 * at all -- generous enough for a real terminal's near-instant APC reply
 * to arrive over a local pty. Only a terminal that never replies waits it
 * out; a reply ends the wait as soon as it's complete. */
#define CTUI_KITTY_PROBE_TIMEOUT_MS 250

/* Phase 6: one-shot startup probe for Kitty's t=s (shared-memory)
 * transmission medium, called by ctui_init() (term.c) only once
 * CTUI_GFX_KITTY has actually been negotiated. ctui's Kitty path
 * otherwise runs with q=1 (errors only, logged by the input loop) --
 * there's no other signal available for whether t=s specifically works
 * on this terminal, so this temporarily asks for replies (q=0) on one
 * disposable a=q (query -- doesn't display or persist anything) probe
 * image, parses whatever comes back within CTUI_KITTY_PROBE_TIMEOUT_MS,
 * and caches the result in g_kitty_shm_supported for the rest of the
 * session. No-op if already probed (idempotent) or if stdout isn't a
 * real terminal (nothing to probe). Every failure mode -- shm_open()
 * failing locally, no reply at all, a reply that isn't OK -- falls back
 * to g_kitty_shm_supported = 0 (today's t=d path), never blocks
 * ctui_init() from completing. */
void ctui_gfx_kitty_probe_shm(void) {
  if (g_kitty_shm_supported != -1) {
    return;
  }
  if (!isatty(STDOUT_FILENO)) {
    g_kitty_shm_supported = 0;
    return;
  }

  char name[64];
  kitty_shm_name(name, sizeof name, g_kitty_shm_seq++);

  int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (fd < 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty shm probe: shm_open(%s) failed (%s) @ "
              "tick %d, falling back to t=d\n",
              name, strerror(errno), ctui_tick_advance());
    g_kitty_shm_supported = 0;
    return;
  }
  unsigned char pixel[4] = {0, 0, 0, 0};
  void *map = NULL;
  if (ftruncate(fd, (off_t)sizeof pixel) == -1 ||
      (map = mmap(NULL, sizeof pixel, PROT_WRITE, MAP_SHARED, fd, 0)) ==
          MAP_FAILED) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty shm probe: ftruncate/mmap(%s) failed (%s) "
              "@ tick %d, falling back to t=d\n",
              name, strerror(errno), ctui_tick_advance());
    close(fd);
    shm_unlink(name);
    g_kitty_shm_supported = 0;
    return;
  }
  memcpy(map, pixel, sizeof pixel);
  munmap(map, sizeof pixel);
  close(fd);

  /* q=0 (the default): the reply is the point */
  CTUI_KITTY_GFX g = {.a = 'q', .i = 1, .s = 1, .v = 1, .f = 32, .t = 's'};
  char out[160];
  const char *err = NULL;
  size_t n =
      ctui_kitty_gfx_build(&g, name, strlen(name), out, sizeof out, &err);
  if (n == 0) {
    ctui_logf(E_ERR, "[CTUI:GFX] - kitty shm probe not sent: %s\n", err);
  }
  ssize_t written = n ? write(STDOUT_FILENO, out, n) : -1;
  (void)written; /* best-effort: a failed write here just means the probe
                   * times out below and falls back to t=d, same as any
                   * other silent-terminal outcome */

  char reply[256];
  size_t reply_len = 0;
  struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
  struct timespec deadline;
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_nsec += (long)CTUI_KITTY_PROBE_TIMEOUT_MS * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000L;
  }
  for (;;) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    long remaining_ms = (deadline.tv_sec - now.tv_sec) * 1000 +
                        (deadline.tv_nsec - now.tv_nsec) / 1000000;
    if (remaining_ms <= 0 || reply_len >= sizeof reply - 1) {
      break;
    }
    int pr = poll(&pfd, 1, (int)remaining_ms);
    if (pr <= 0) {
      break; /* timeout, or poll() error -- no reply either way */
    }
    ssize_t r = read(STDIN_FILENO, reply + reply_len,
                     sizeof reply - 1 - reply_len);
    if (r <= 0) {
      break;
    }
    reply_len += (size_t)r;
    /* kitty answers at once: done as soon as the reply is in (waiting
     * out the timeout cost every ctui app 250 ms at startup) */
    if (ctui_gfx_kitty_apc_complete(reply, reply_len)) {
      break;
    }
  }

  /* a=q means the terminal was never asked to keep this segment open
   * past replying (unlike a real a=T transmission, which today's
   * kitty_display_shm() leaves for the terminal itself to shm_unlink())
   * -- clean up our own probe segment regardless of outcome, since
   * nothing else ever will if the terminal doesn't understand t=s/a=q at
   * all. */
  shm_unlink(name);

  /* Whatever in this read wasn't the terminal's APC reply is real input
   * -- a keystroke typed during startup, or another query's response --
   * and used to be dropped on the floor here, eating up to
   * CTUI_KITTY_PROBE_TIMEOUT_MS of the user's typing. Hand it back to
   * core/input.c in arrival order instead: the bytes before the reply
   * first, then the bytes after it. On a terminal that never replies
   * (anything that isn't Kitty) there is no span at all and the whole
   * buffer is foreign input. */
  if (reply_len > 0) {
    size_t apc_start = 0, apc_end = 0;
    if (ctui_gfx_kitty_apc_span(reply, reply_len, &apc_start, &apc_end)) {
      ctui_input_pushback(reply, apc_start);
      if (apc_end < reply_len) {
        ctui_input_pushback(reply + apc_end, reply_len - apc_end);
      }
    } else {
      ctui_input_pushback(reply, reply_len);
    }
  }

  g_kitty_shm_supported =
      ctui_gfx_kitty_reply_is_ok(reply, reply_len, 1) ? 1 : 0;
  ctui_logf(E_INF,
            "[CTUI:GFX] - kitty shm probe result: %s (%zu reply bytes) @ "
            "tick %d\n",
            g_kitty_shm_supported ? "supported (t=s)"
                                   : "unsupported, using t=d",
            reply_len, ctui_tick_advance());
}

/* a commit or display of 0 x 0 cells: the pixels sent and held, nothing
 * placed (a=t) -- put() / put_src() show them */
static int held(int cell_cols, int cell_rows) {
  return cell_cols == 0 && cell_rows == 0;
}

/* t=d (direct): base64-encode payload and write it in CTUI_KITTY_CHUNK
 * pieces -- the only transport that existed before Phase 6, unchanged in
 * behavior from before this split, just factored out so
 * kitty_display_shm() below has somewhere to fall back to on any local
 * shm failure without duplicating the chunking loop. */
static void kitty_display_td(int row, int col, int cell_cols, int cell_rows,
                             const unsigned char *payload, size_t payload_len,
                             int width, int height, unsigned int image_id,
                             int z, int use_compression) {
  size_t b64_cap = ctui_util_base64_len(payload_len) + 1;
  char *b64 = malloc(b64_cap);
  if (b64 == NULL) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_display rejected @ tick %d, malloc(%zu) "
              "failed\n",
              ctui_tick_advance(), b64_cap);
    return;
  }
  /* split so a profile run can tell CPU-bound base64 encoding (scales with
   * payload_len) apart from the batch-append loop below (scales with
   * b64_len but also reflects memcpy cost into the batch buffer, not a
   * blocking syscall anymore -- see gfx.kitty_batch_flush for the span
   * that now maps to what gfx.kitty_write used to measure). */
  CTUI_PROFILE_SPAN encode_span = ctui_profile_begin();
  size_t b64_len = ctui_util_base64_encode(payload, payload_len, b64, b64_cap);
  ctui_profile_end(encode_span, "gfx.kitty_encode");

  /* a=T: transmit + display immediately. f=32: raw RGBA pixels (as
   * opposed to f=100, PNG-encoded). o=z: payload is zlib-wrapped DEFLATE
   * instead of raw bytes (only when use_compression actually won the size
   * comparison above) -- orthogonal to f=32, which still describes the
   * pixel format the far end reconstructs after decompressing. s/v: pixel
   * dimensions, required for raw formats since there's no container
   * header to read them from. c/r: scale the image to cover this many
   * character cells. q=1: no OK replies; a refusal comes back as APC input,
   * which ctui_input_loop() hands to ctui_gfx_kitty_reply() (logged). C=1:
   * don't move the cursor after displaying -- the protocol default (C=0) moves
   * it to just past the image, as if it had been printed as text, which
   * for an image tall/low enough to reach the terminal's last row forces
   * the terminal to scroll the whole screen to keep the cursor visible.
   * ctui always repositions the cursor explicitly (the CUP escape right
   * below, and again before every ctui_screen_flush() write) rather than
   * relying on wherever a previous write left it, so a side-effect cursor
   * move here only ever fights that -- this surfaced as the whole screen
   * drifting upward on every redraw once a Kitty image (ctui-mus's footer
   * border) first reached the last row. */
  CTUI_KITTY_GFX g = {.a = held(cell_cols, cell_rows) ? 't' : 'T',
                      .f = 32,
                      .o = use_compression ? 'z' : 0,
                      .s = (uint32_t)width,
                      .v = (uint32_t)height,
                      .c = (uint32_t)cell_cols,
                      .r = (uint32_t)cell_rows,
                      .i = image_id,
                      .z = z,
                      .q = 1,
                      .C = 1};
  const char *err = ctui_kitty_gfx_check(&g, NULL, payload_len);
  if (err) {
    ctui_logf(E_ERR, "[CTUI:GFX] - kitty_display not sent (kitty: %s)\n", err);
    free(b64);
    return;
  }

  char out[160];
  int n = snprintf(out, sizeof out, "\x1b[%d;%dH", row, col);
  kitty_batch_append(out, (size_t)n);

  CTUI_PROFILE_SPAN append_span = ctui_profile_begin();
  size_t sent = 0;
  while (sent < b64_len) {
    size_t chunk = b64_len - sent;
    if (chunk > CTUI_KITTY_CHUNK) {
      chunk = CTUI_KITTY_CHUNK;
    }
    int more = (sent + chunk) < b64_len;
    /* continuation chunks repeat only m -- every other key was already
     * established by the first chunk */
    CTUI_KITTY_GFX cont = {.m = (uint32_t)more};
    g.m = (uint32_t)more;
    n = (int)ctui_kitty_gfx_head(sent == 0 ? &g : &cont, 1, out, sizeof out);
    kitty_batch_append(out, (size_t)n);
    kitty_batch_append(b64 + sent, chunk);
    kitty_batch_append("\x1b\\", 2);
    sent += chunk;
  }
  ctui_profile_end(append_span, "gfx.kitty_batch_append");

  free(b64);
  ctui_logf(E_INF,
            "[CTUI:GFX] - kitty_display (t=d) @ tick %d (%dx%d px @ row=%d, "
            "col=%d, id=%u, z=%d, %zu b64 bytes, payload=%zu, "
            "compressed=%s)\n",
            ctui_tick_advance(), width, height, row, col, image_id, z,
            b64_len, payload_len, use_compression ? "yes" : "no");
}

/* t=s (shared memory): writes payload into a POSIX shm object and sends
 * only its base64-encoded *name* -- no base64 of the pixel payload
 * itself, no CTUI_KITTY_CHUNK chunking loop, since the control string is
 * always small regardless of image size (see GFX_DESIGN.md's Phase 6).
 * Falls back to kitty_display_td() for this one call on any local
 * failure (shm_open/ftruncate/mmap) rather than flipping
 * g_kitty_shm_supported off process-wide -- a transient local resource
 * failure (e.g. /dev/shm momentarily full) isn't evidence the terminal
 * doesn't support t=s, so it shouldn't permanently disable the fast
 * path over one bad frame. */
static void kitty_display_shm(int row, int col, int cell_cols, int cell_rows,
                              const unsigned char *payload, size_t payload_len,
                              int width, int height, unsigned int image_id,
                              int z, int use_compression) {
  char name[64];
  kitty_shm_name(name, sizeof name, g_kitty_shm_seq++);

  int fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (fd < 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty shm_open(%s) failed (%s) @ tick %d, "
              "falling back to t=d for this frame\n",
              name, strerror(errno), ctui_tick_advance());
    kitty_display_td(row, col, cell_cols, cell_rows, payload, payload_len,
                     width, height, image_id, z, use_compression);
    return;
  }
  void *map = NULL;
  if (ftruncate(fd, (off_t)payload_len) == -1 ||
      (map = mmap(NULL, payload_len, PROT_WRITE, MAP_SHARED, fd, 0)) ==
          MAP_FAILED) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty shm ftruncate/mmap(%s, %zu) failed (%s) @ "
              "tick %d, falling back to t=d for this frame\n",
              name, payload_len, strerror(errno), ctui_tick_advance());
    close(fd);
    shm_unlink(name);
    kitty_display_td(row, col, cell_cols, cell_rows, payload, payload_len,
                     width, height, image_id, z, use_compression);
    return;
  }
  memcpy(map, payload, payload_len);
  munmap(map, payload_len);
  close(fd);
  /* no shm_unlink() here -- per spec, the terminal itself unlinks a t=s
   * segment once it's read it (see GFX_DESIGN.md's Phase 6); unlinking
   * from this side too would race whenever the terminal hasn't opened it
   * by name yet. kitty_shm_track() is the backstop for the case where the
   * terminal never reads it at all -- see its own doc comment. */
  kitty_shm_track(name);

  CTUI_KITTY_GFX g = {.a = held(cell_cols, cell_rows) ? 't' : 'T',
                      .f = 32,
                      .o = use_compression ? 'z' : 0,
                      .t = 's',
                      .s = (uint32_t)width,
                      .v = (uint32_t)height,
                      .c = (uint32_t)cell_cols,
                      .r = (uint32_t)cell_rows,
                      .i = image_id,
                      .z = z,
                      .q = 1,
                      .C = 1};
  char out[256];
  int n = snprintf(out, sizeof out, "\x1b[%d;%dH", row, col);
  const char *err = NULL;
  size_t k = ctui_kitty_gfx_build(&g, name, strlen(name), out + n,
                                  sizeof out - (size_t)n, &err);
  if (k == 0) {
    ctui_logf(E_ERR, "[CTUI:GFX] - kitty_display not sent (kitty: %s)\n", err);
    return;
  }
  kitty_batch_append(out, (size_t)n + k);

  ctui_logf(E_INF,
            "[CTUI:GFX] - kitty_display (t=s) @ tick %d (%dx%d px @ row=%d, "
            "col=%d, id=%u, z=%d, shm=%s, payload=%zu, compressed=%s)\n",
            ctui_tick_advance(), width, height, row, col, image_id, z, name,
            payload_len, use_compression ? "yes" : "no");
}

void ctui_gfx_kitty_display(int row, int col, int cell_cols, int cell_rows,
                            const unsigned char *rgba, int width, int height,
                            unsigned int image_id, int z) {
  if (g_sink) {
    g_sink->display(g_sink_ctx, row, col, cell_cols, cell_rows, rgba, width,
                    height, image_id, z);
    return;
  }
  if (!isatty(STDOUT_FILENO)) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_display rejected @ tick %d, stdout isn't "
              "a real terminal\n",
              ctui_tick_advance());
    return;
  }
  if (width <= 0 || height <= 0 || rgba == NULL) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_display rejected @ tick %d, degenerate "
              "image (%dx%d, rgba=%p)\n",
              ctui_tick_advance(), width, height, (const void *)rgba);
    return;
  }

  size_t raw_len = (size_t)width * (size_t)height * 4;

  /* Phase 5b: always attempt compression and compare -- never worse than
   * today, since a losing attempt (compressed_len >= raw_len, plausible
   * for small images like loudness_meter.c's baked-in text row given
   * DEFLATE's own block overhead) just falls through to the raw path
   * below unchanged. Phase 6: this same payload/use_compression choice
   * feeds either transport below -- o=z is a legal, orthogonal key on a
   * t=s control string too (see GFX_DESIGN.md's Phase 6), so there's no
   * separate compression decision to make per transport. */
  unsigned char *compressed = NULL;
  const unsigned char *payload = rgba;
  size_t payload_len = raw_len;
  int use_compression = 0;
  if (g_kitty_compression_enabled) {
    CTUI_PROFILE_SPAN compress_span = ctui_profile_begin();
    size_t compressed_len = 0;
    compressed = ctui_deflate_compress(rgba, raw_len, &compressed_len);
    ctui_profile_end(compress_span, "gfx.kitty_compress");
    if (compressed != NULL && compressed_len < raw_len) {
      payload = compressed;
      payload_len = compressed_len;
      use_compression = 1;
    }
  }

  if (g_kitty_shm_supported == 1) {
    kitty_display_shm(row, col, cell_cols, cell_rows, payload, payload_len,
                      width, height, image_id, z, use_compression);
  } else {
    kitty_display_td(row, col, cell_cols, cell_rows, payload, payload_len,
                     width, height, image_id, z, use_compression);
  }
  free(compressed);
}

/* --- CTUI_GFX_KITTY_IMAGE: painted in place, sent by link(2) --- */

/* where shm_open() keeps its objects (glibc and musl alike): a frame name
 * is a hard link made here, since shm_open() can't name an object twice */
#define CTUI_KITTY_SHM_DIR "/dev/shm"

typedef struct {
  unsigned char *px;
  size_t cap; /* bytes mapped (or allocated) */
  int w, h;
  int fd;          /* the shm object, -1 for a heap buffer */
  char base[64];   /* its shm name, kept while the buffer lives */
  char frame[64];  /* the name the last commit linked, "" once read */
  struct timespec sent;
} KITTY_BUF;

struct CTUI_GFX_KITTY_IMAGE {
  unsigned int id;
  int sink; /* made under a graphics sink: every call forwards */
  int shm; /* buffers are shm objects sent by link(2), else heap + copy */
  KITTY_BUF bufs[CTUI_GFX_KITTY_IMAGE_BUFS];
  int open; /* what begin() returned, -1 */
  int last; /* what commit() sent last, -1 */
  CTUI_GFX_KITTY_IMAGE *next;
};

/* every live image, for ctui_gfx_kitty_shm_reap() */
static CTUI_GFX_KITTY_IMAGE *g_kitty_images = NULL;

static int g_kitty_image_stale_ms = CTUI_GFX_KITTY_IMAGE_STALE_MS;

/* gray-box hooks for tests/kitty_protocol_test.c (no terminal to probe,
 * no two seconds to wait); not in gfx.h */
void ctui_gfx_kitty_shm_set_supported(int on) { g_kitty_shm_supported = on; }
void ctui_gfx_kitty_image_set_stale_ms(int ms) { g_kitty_image_stale_ms = ms; }

static void kitty_shm_path(char *buf, size_t cap, const char *name) {
  snprintf(buf, cap, CTUI_KITTY_SHM_DIR "%s", name);
}

static long kitty_ms_since(const struct timespec *t) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return (long)(now.tv_sec - t->tv_sec) * 1000 +
         (now.tv_nsec - t->tv_nsec) / 1000000;
}

/* may this buffer be painted: never sent, or the terminal unlinked its
 * frame name (read in full, see gfx.h), or it's stale and taken back */
static int kitty_buf_free(KITTY_BUF *b) {
  if (b->frame[0] == '\0') {
    return 1;
  }
  struct stat st;
  if (fstat(b->fd, &st) == 0 && st.st_nlink <= 1) {
    b->frame[0] = '\0';
    return 1;
  }
  if (kitty_ms_since(&b->sent) >= g_kitty_image_stale_ms) {
    char path[80];
    kitty_shm_path(path, sizeof path, b->frame);
    unlink(path); /* ENOENT if the terminal got there meanwhile */
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty image buffer %s unread for %d ms, taken "
              "back @ tick %d\n",
              b->frame, g_kitty_image_stale_ms, ctui_tick_advance());
    b->frame[0] = '\0';
    return 1;
  }
  return 0;
}

static void kitty_buf_release(KITTY_BUF *b) {
  if (b->fd >= 0) {
    if (b->px) {
      munmap(b->px, b->cap);
    }
    close(b->fd);
    shm_unlink(b->base);
    if (b->frame[0] != '\0') {
      char path[80];
      kitty_shm_path(path, sizeof path, b->frame);
      unlink(path);
    }
  } else {
    heap_free(b->px);
  }
  *b = (KITTY_BUF){.fd = -1};
}

/* room for len bytes: a heap buffer, or the shm object grown and mapped
 * again (only ever on a free buffer: the terminal isn't reading it) */
static int kitty_buf_reserve(CTUI_GFX_KITTY_IMAGE *img, KITTY_BUF *b,
                             size_t len) {
  if (len <= b->cap) {
    return 1;
  }
  if (!img->shm) {
    if (b->fd >= 0) {
      kitty_buf_release(b); /* an shm buffer from before the switch */
    }
    size_t cap = (len + 63) & ~(size_t)63;
    unsigned char *px = aligned_alloc(64, cap);
    if (px == NULL) {
      return 0;
    }
    heap_free(b->px);
    b->px = px;
    b->cap = cap;
    return 1;
  }
  if (b->fd < 0) {
    kitty_shm_name(b->base, sizeof b->base, g_kitty_shm_seq++);
    b->fd = shm_open(b->base, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (b->fd < 0) {
      ctui_logf(E_WRN,
                "[CTUI:GFX] - kitty image shm_open(%s) failed (%s) @ tick "
                "%d\n",
                b->base, strerror(errno), ctui_tick_advance());
      b->base[0] = '\0';
      return 0;
    }
  }
  if (b->px) {
    munmap(b->px, b->cap);
    b->px = NULL;
    b->cap = 0;
  }
  void *map = MAP_FAILED;
  if (ftruncate(b->fd, (off_t)len) == 0) {
    map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, 0);
  }
  if (map == MAP_FAILED) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty image ftruncate/mmap(%s, %zu) failed (%s) "
              "@ tick %d\n",
              b->base, len, strerror(errno), ctui_tick_advance());
    return 0;
  }
  b->px = map;
  b->cap = len;
  return 1;
}

/* the names of every live image's buffers (the mappings stay: an app
 * may still paint after ctui_shutdown(), its commits then copy) */
static void kitty_images_reap(void) {
  for (CTUI_GFX_KITTY_IMAGE *img = g_kitty_images; img; img = img->next) {
    for (int i = 0; i < CTUI_GFX_KITTY_IMAGE_BUFS; i++) {
      KITTY_BUF *b = &img->bufs[i];
      if (b->fd < 0) {
        continue;
      }
      shm_unlink(b->base);
      if (b->frame[0] != '\0') {
        char path[80];
        kitty_shm_path(path, sizeof path, b->frame);
        unlink(path);
        b->frame[0] = '\0';
      }
    }
  }
}

CTUI_GFX_KITTY_IMAGE *ctui_gfx_kitty_image_new(unsigned int image_id) {
  CTUI_GFX_KITTY_IMAGE *img = calloc(1, sizeof *img);
  if (img == NULL) {
    return NULL;
  }
  img->id = image_id;
  img->sink = g_sink != NULL;
  img->shm = !img->sink && g_kitty_shm_supported == 1;
  img->open = img->last = -1;
  for (int i = 0; i < CTUI_GFX_KITTY_IMAGE_BUFS; i++) {
    img->bufs[i].fd = -1;
  }
  img->next = g_kitty_images;
  g_kitty_images = img;
  return img;
}

unsigned char *ctui_gfx_kitty_image_begin(CTUI_GFX_KITTY_IMAGE *img, int width,
                                          int height, int keep) {
  if (img == NULL || width <= 0 || height <= 0) {
    return NULL;
  }
  if (img->sink) {
    if (!g_sink) {
      return NULL; /* its sink was cleared: the image has nowhere to go */
    }
    unsigned char *px =
        g_sink->image_begin(g_sink_ctx, img->id, width, height, keep);
    img->open = px ? 0 : -1;
    return px;
  }
  size_t len = (size_t)width * (size_t)height * 4;
  /* heap buffers are never busy: one does */
  int nbufs = img->shm ? CTUI_GFX_KITTY_IMAGE_BUFS : 1;
  KITTY_BUF *last = img->last >= 0 ? &img->bufs[img->last] : NULL;
  int same = last && last->w == width && last->h == height;
  int pick = -1;
  /* the last frame's own buffer when it's free: kept for nothing, and
   * warm in the cache */
  if (last && kitty_buf_free(last)) {
    pick = img->last;
  } else {
    for (int i = 0; i < nbufs; i++) {
      if (i != img->last && kitty_buf_free(&img->bufs[i])) {
        pick = i;
        break;
      }
    }
  }
  if (pick < 0) {
    return NULL;
  }
  KITTY_BUF *b = &img->bufs[pick];
  if (!kitty_buf_reserve(img, b, len)) {
    return NULL;
  }
  if (keep && same && pick != img->last) {
    memcpy(b->px, last->px, len);
  }
  b->w = width;
  b->h = height;
  img->open = pick;
  return b->px;
}

/* the t=s escape for the open buffer, its frame name linked, the buffer
 * now the last one sent; the length, or 0 if the link failed (the caller
 * copies instead, the buffer still open), or (size_t)-1 when kitty would
 * refuse the command (logged; the frame is dropped). Non-static only
 * for tests/kitty_protocol_test.c, like
 * ctui_gfx_kitty_place_file_escape(); not in gfx.h. */
size_t ctui_gfx_kitty_image_commit_escape(CTUI_GFX_KITTY_IMAGE *img, int row,
                                          int col, int cell_cols,
                                          int cell_rows, int z, char *out,
                                          size_t cap) {
  KITTY_BUF *b = &img->bufs[img->open];
  char name[64], from[80], to[80];
  kitty_shm_name(name, sizeof name, g_kitty_shm_seq++);
  kitty_shm_path(from, sizeof from, b->base);
  kitty_shm_path(to, sizeof to, name);
  if (link(from, to) != 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty image link(%s, %s) failed (%s) @ tick %d, "
              "copying from now on\n",
              from, to, strerror(errno), ctui_tick_advance());
    return 0;
  }
  snprintf(b->frame, sizeof b->frame, "%s", name);
  clock_gettime(CLOCK_MONOTONIC, &b->sent);
  img->last = img->open;
  img->open = -1;

  CTUI_KITTY_GFX g = {.a = held(cell_cols, cell_rows) ? 't' : 'T',
                      .f = 32,
                      .t = 's',
                      .s = (uint32_t)b->w,
                      .v = (uint32_t)b->h,
                      .S = (uint32_t)b->w * (uint32_t)b->h * 4,
                      .c = (uint32_t)cell_cols,
                      .r = (uint32_t)cell_rows,
                      .i = img->id,
                      .z = z,
                      .q = 1,
                      .C = 1};
  int n = snprintf(out, cap, "\x1b[%d;%dH", row, col);
  size_t pos = clamp_snprintf_len(n, cap);
  const char *err = NULL;
  size_t k =
      ctui_kitty_gfx_build(&g, name, strlen(name), out + pos, cap - pos, &err);
  if (k == 0) {
    /* the frame is linked and counts as sent: kitty never unlinks it, the
     * stale sweep takes it back */
    ctui_logf(E_ERR, "[CTUI:GFX] - kitty image frame not sent (kitty: %s)\n",
              err);
    return (size_t)-1;
  }
  return pos + k;
}

void ctui_gfx_kitty_image_commit(CTUI_GFX_KITTY_IMAGE *img, int row, int col,
                                 int cell_cols, int cell_rows, int z) {
  if (img == NULL || img->open < 0) {
    return;
  }
  if (img->sink) {
    if (g_sink) {
      g_sink->image_commit(g_sink_ctx, img->id, row, col, cell_cols,
                           cell_rows, z);
    }
    img->open = -1;
    return;
  }
  KITTY_BUF *b = &img->bufs[img->open];
  if (img->shm) {
    if (!isatty(STDOUT_FILENO)) {
      ctui_logf(E_WRN,
                "[CTUI:GFX] - kitty_image_commit rejected @ tick %d, stdout "
                "isn't a real terminal\n",
                ctui_tick_advance());
      img->open = -1;
      return;
    }
    char out[256];
    size_t n = ctui_gfx_kitty_image_commit_escape(img, row, col, cell_cols,
                                                  cell_rows, z, out,
                                                  sizeof out);
    if (n == (size_t)-1) {
      return;
    }
    if (n > 0) {
      kitty_batch_append(out, n);
      return;
    }
    /* no linking here: the buffers stay (they're memory like any other),
     * frames go the copying way */
    img->shm = 0;
  }
  ctui_gfx_kitty_display(row, col, cell_cols, cell_rows, b->px, b->w, b->h,
                         img->id, z);
  img->last = img->open;
  img->open = -1;
}

void ctui_gfx_kitty_image_free(CTUI_GFX_KITTY_IMAGE *img) {
  if (img == NULL) {
    return;
  }
  if (img->sink && g_sink) {
    g_sink->image_free(g_sink_ctx, img->id);
  }
  for (CTUI_GFX_KITTY_IMAGE **p = &g_kitty_images; *p; p = &(*p)->next) {
    if (*p == img) {
      *p = img->next;
      break;
    }
  }
  for (int i = 0; i < CTUI_GFX_KITTY_IMAGE_BUFS; i++) {
    kitty_buf_release(&img->bufs[i]);
  }
  free(img);
}

void ctui_gfx_kitty_reply(const char *body) {
  const char *msg = strchr(body, ';');
  msg = msg ? msg + 1 : body;
  if (strcmp(msg, "OK") == 0) {
    ctui_logf(E_DBG, "[CTUI:GFX] - kitty: %s\n", body);
    return;
  }
  /* the same refusal every frame would fill the log: the first, then
   * each time the count doubles */
  static char last[128];
  static unsigned long repeats;
  if (strncmp(last, body, sizeof last - 1) == 0) {
    repeats++;
    if (repeats & (repeats - 1)) {
      return;
    }
  } else {
    snprintf(last, sizeof last, "%s", body);
    repeats = 0;
  }
  ctui_logf(E_WRN, "[CTUI:GFX] - kitty refused a command: %s (%lu before)\n",
            body, repeats);
}

void ctui_gfx_kitty_delete(unsigned int image_id) {
  if (g_sink) {
    g_sink->delete(g_sink_ctx, image_id);
    return;
  }
  if (!isatty(STDOUT_FILENO)) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_delete rejected @ tick %d, stdout isn't a "
              "real terminal\n",
              ctui_tick_advance());
    return;
  }

  CTUI_KITTY_GFX g = {.a = 'd', .d = 'I', .i = image_id, .q = 1};
  char out[48];
  const char *err = NULL;
  size_t n = ctui_kitty_gfx_build(&g, NULL, 0, out, sizeof out, &err);
  if (n == 0) {
    ctui_logf(E_ERR, "[CTUI:GFX] - kitty_delete not sent (kitty: %s)\n", err);
    return;
  }
  kitty_batch_append(out, n);

  ctui_logf(E_INF, "[CTUI:GFX] - kitty_delete @ tick %d (id=%u)\n",
            ctui_tick_advance(), image_id);
}

/* the first CTUI_GFX_KITTY_MAX_ROWS entries of kitty's
 * rowcolumn-diacritics.txt */
static const uint32_t g_kitty_diacritics[CTUI_GFX_KITTY_MAX_ROWS] = {
    0x0305, 0x030D, 0x030E, 0x0310, 0x0312, 0x033D, 0x033E, 0x033F,
    0x0346, 0x034A, 0x034B, 0x034C, 0x0350, 0x0351, 0x0352, 0x0357,
    0x035B, 0x0363, 0x0364, 0x0365, 0x0366, 0x0367, 0x0368, 0x0369,
    0x036A, 0x036B, 0x036C, 0x036D, 0x036E, 0x036F, 0x0483, 0x0484,
    0x0485, 0x0486, 0x0487, 0x0592, 0x0593, 0x0594, 0x0595, 0x0597,
    0x0598, 0x0599, 0x059C, 0x059D, 0x059E, 0x059F, 0x05A0, 0x05A1,
    0x05A8, 0x05A9, 0x05AB, 0x05AC, 0x05AF, 0x05C4, 0x0610, 0x0611,
    0x0612, 0x0613, 0x0614, 0x0615, 0x0616, 0x0617, 0x0657, 0x0658,
    0x0659, 0x065A, 0x065B, 0x065D, 0x065E, 0x06D6, 0x06D7, 0x06D8,
    0x06D9, 0x06DA, 0x06DB, 0x06DC, 0x06DF, 0x06E0, 0x06E1, 0x06E2,
    0x06E4, 0x06E7, 0x06E8, 0x06EB, 0x06EC, 0x0730, 0x0732, 0x0733,
    0x0735, 0x0736, 0x073A, 0x073D, 0x073F, 0x0740, 0x0741, 0x0743,
    0x0745, 0x0747, 0x0749, 0x074A, 0x07EB, 0x07EC, 0x07ED, 0x07EE,
    0x07EF, 0x07F0, 0x07F1, 0x07F3, 0x0816, 0x0817, 0x0818, 0x0819,
    0x081B, 0x081C, 0x081D, 0x081E, 0x081F, 0x0820, 0x0821, 0x0822,
    0x0823, 0x0825, 0x0826, 0x0827, 0x0829, 0x082A, 0x082B, 0x082C,
    0x082D, 0x0951, 0x0953, 0x0954, 0x0F82, 0x0F83, 0x0F86, 0x0F87,
    0x135D, 0x135E, 0x135F, 0x17DD, 0x193A, 0x1A17, 0x1A75, 0x1A76,
    0x1A77, 0x1A78, 0x1A79, 0x1A7A, 0x1A7B, 0x1A7C, 0x1B6B, 0x1B6D,
    0x1B6E, 0x1B6F, 0x1B70, 0x1B71, 0x1B72, 0x1B73, 0x1CD0, 0x1CD1,
    0x1CD2, 0x1CDA, 0x1CDB, 0x1CE0, 0x1DC0, 0x1DC1, 0x1DC3, 0x1DC4,
    0x1DC5, 0x1DC6, 0x1DC7, 0x1DC8, 0x1DC9, 0x1DCB, 0x1DCC, 0x1DD1,
    0x1DD2, 0x1DD3, 0x1DD4, 0x1DD5, 0x1DD6, 0x1DD7, 0x1DD8, 0x1DD9,
    0x1DDA, 0x1DDB, 0x1DDC, 0x1DDD, 0x1DDE, 0x1DDF, 0x1DE0, 0x1DE1,
    0x1DE2, 0x1DE3, 0x1DE4, 0x1DE5, 0x1DE6, 0x1DFE, 0x20D0, 0x20D1,
    0x20D4, 0x20D5, 0x20D6, 0x20D7, 0x20DB, 0x20DC, 0x20E1, 0x20E7,
    0x20E9, 0x20F0, 0x2CEF, 0x2CF0, 0x2CF1, 0x2DE0, 0x2DE1, 0x2DE2,
    0x2DE3, 0x2DE4, 0x2DE5, 0x2DE6, 0x2DE7, 0x2DE8, 0x2DE9, 0x2DEA,
    0x2DEB, 0x2DEC, 0x2DED, 0x2DEE, 0x2DEF, 0x2DF0, 0x2DF1, 0x2DF2,
    0x2DF3, 0x2DF4, 0x2DF5, 0x2DF6, 0x2DF7, 0x2DF8, 0x2DF9, 0x2DFA,
    0x2DFB, 0x2DFC, 0x2DFD, 0x2DFE, 0x2DFF, 0xA66F, 0xA67C, 0xA67D,
    0xA6F0, 0xA6F1, 0xA8E0, 0xA8E1, 0xA8E2, 0xA8E3, 0xA8E4};

uint32_t ctui_gfx_kitty_diacritic(int n) { return g_kitty_diacritics[n]; }

/* the escape ctui_gfx_kitty_place_file() batches, into out (cap bytes);
 * its length, or 0 if it doesn't fit or the arguments are unusable.
 * Non-static only so tests/kitty_protocol_test.c can check the wire format
 * without a terminal (same gray-box arrangement as
 * ctui_gfx_kitty_reply_is_ok()); not in gfx.h. */
size_t ctui_gfx_kitty_place_file_escape(char *out, size_t cap,
                                        unsigned int image_id, const char *path,
                                        int cols, int rows) {
  /* the placeholders carry the id in a 24-bit colour */
  if (image_id == 0 || image_id > 0xFFFFFFu || path == NULL || cols < 1 ||
      rows < 1) {
    return 0;
  }
  CTUI_KITTY_GFX g = {.a = 'T',
                      .U = 1,
                      .f = 100,
                      .t = 'f',
                      .i = image_id,
                      .c = (uint32_t)cols,
                      .r = (uint32_t)rows,
                      .q = 1};
  const char *err = NULL;
  size_t n = ctui_kitty_gfx_build(&g, path, strlen(path), out, cap, &err);
  if (n == 0) {
    ctui_logf(E_WRN, "[CTUI:GFX] - kitty place_file: %s (%s)\n", err, path);
  }
  return n;
}

void ctui_gfx_kitty_place_file(unsigned int image_id, const char *path,
                               int cols, int rows) {
  if (g_sink) {
    g_sink->place_file(g_sink_ctx, image_id, path, cols, rows);
    return;
  }
  if (!isatty(STDOUT_FILENO)) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_place_file rejected @ tick %d, stdout "
              "isn't a real terminal\n",
              ctui_tick_advance());
    return;
  }
  char out[64 + (CTUI_KITTY_MAX_NAME + 2) / 3 * 4];
  size_t n = ctui_gfx_kitty_place_file_escape(out, sizeof out, image_id, path,
                                              cols, rows);
  if (n == 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_place_file rejected @ tick %d (id=%u, "
              "%dx%d)\n",
              ctui_tick_advance(), image_id, cols, rows);
    return;
  }
  kitty_batch_append(out, n);
  ctui_logf(E_INF,
            "[CTUI:GFX] - kitty_place_file @ tick %d (id=%u, %dx%d) %s\n",
            ctui_tick_advance(), image_id, cols, rows, path);
}

/* the escape ctui_gfx_kitty_frame_file() batches, into out (cap bytes);
 * its length, or 0 if it doesn't fit or the arguments are unusable.
 * Non-static only for tests/kitty_protocol_test.c; not in gfx.h. */
size_t ctui_gfx_kitty_frame_file_escape(char *out, size_t cap,
                                        unsigned int image_id, const char *path,
                                        int gap_ms) {
  if (image_id == 0 || image_id > 0xFFFFFFu || path == NULL || !path[0] ||
      gap_ms < 0) {
    return 0;
  }
  /* kitty reads a=f's z as the frame's gap: a whole frame from the file
   * (f=100,t=f) on a blank canvas, nothing composed under it */
  CTUI_KITTY_GFX g = {.a = 'f',
                      .f = 100,
                      .t = 'f',
                      .i = image_id,
                      .z = gap_ms,
                      .q = 1};
  const char *err = NULL;
  size_t n = ctui_kitty_gfx_build(&g, path, strlen(path), out, cap, &err);
  if (n == 0) {
    ctui_logf(E_WRN, "[CTUI:GFX] - kitty frame_file: %s (%s)\n", err, path);
  }
  return n;
}

void ctui_gfx_kitty_frame_file(unsigned int image_id, const char *path,
                               int gap_ms) {
  if (!isatty(STDOUT_FILENO)) {
    return;
  }
  char out[64 + (CTUI_KITTY_MAX_NAME + 2) / 3 * 4];
  size_t n =
      ctui_gfx_kitty_frame_file_escape(out, sizeof out, image_id, path, gap_ms);
  if (n == 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_frame_file rejected @ tick %d (id=%u)\n",
              ctui_tick_advance(), image_id);
    return;
  }
  kitty_batch_append(out, n);
}

/* the escape ctui_gfx_kitty_animate() batches (as above) */
size_t ctui_gfx_kitty_animate_escape(char *out, size_t cap,
                                     unsigned int image_id, int first_gap_ms) {
  if (image_id == 0 || image_id > 0xFFFFFFu || first_gap_ms < 0) {
    return 0;
  }
  /* frame 1's gap (r=1,z=), then run it (s=3), looping for ever (v=1) */
  CTUI_KITTY_GFX g = {.a = 'a',
                      .i = image_id,
                      .r = 1,
                      .z = first_gap_ms,
                      .s = 3,
                      .v = 1,
                      .q = 1};
  const char *err = NULL;
  size_t n = ctui_kitty_gfx_build(&g, NULL, 0, out, cap, &err);
  if (n == 0) {
    ctui_logf(E_WRN, "[CTUI:GFX] - kitty animate: %s\n", err);
  }
  return n;
}

void ctui_gfx_kitty_animate(unsigned int image_id, int first_gap_ms) {
  if (!isatty(STDOUT_FILENO)) {
    return;
  }
  char out[128];
  size_t n =
      ctui_gfx_kitty_animate_escape(out, sizeof out, image_id, first_gap_ms);
  if (n == 0) {
    return;
  }
  kitty_batch_append(out, n);
}

/* the escapes ctui_gfx_kitty_put() / _unput() batch, into out (cap
 * bytes); the length, or 0 if it doesn't fit or the arguments are
 * unusable. Non-static only for tests/kitty_protocol_test.c, like
 * ctui_gfx_kitty_place_file_escape(); not in gfx.h. */
size_t ctui_gfx_kitty_put_src_escape(char *out, size_t cap,
                                     unsigned int image_id,
                                     unsigned int placement_id, int row,
                                     int col, int cols, int rows, int z, int sx,
                                     int sy, int sw, int sh);
size_t ctui_gfx_kitty_put_escape(char *out, size_t cap, unsigned int image_id,
                                 unsigned int placement_id, int row, int col,
                                 int cols, int rows, int z) {
  return ctui_gfx_kitty_put_src_escape(out, cap, image_id, placement_id, row,
                                       col, cols, rows, z, 0, 0, 0, 0);
}

/* the same with a source rect (sw 0: the whole image) */
size_t ctui_gfx_kitty_put_src_escape(char *out, size_t cap,
                                     unsigned int image_id,
                                     unsigned int placement_id, int row,
                                     int col, int cols, int rows, int z, int sx,
                                     int sy, int sw, int sh) {
  if (image_id == 0 || placement_id == 0 || row < 1 || col < 1 || cols < 1 ||
      rows < 1 || sx < 0 || sy < 0 || sw < 0 || sh < 0 ||
      (sw > 0) != (sh > 0)) {
    return 0;
  }
  /* C=1: the cursor stays (see ctui_gfx_kitty_display()) */
  CTUI_KITTY_GFX g = {.a = 'p',
                      .i = image_id,
                      .p = placement_id,
                      .c = (uint32_t)cols,
                      .r = (uint32_t)rows,
                      .z = z,
                      .q = 1,
                      .C = 1};
  if (sw > 0) {
    g.x = (uint32_t)sx;
    g.y = (uint32_t)sy;
    g.w = (uint32_t)sw;
    g.h = (uint32_t)sh;
  }
  int n = snprintf(out, cap, "\x1b[%d;%dH", row, col);
  if (n < 0 || (size_t)n >= cap) {
    return 0;
  }
  const char *err = NULL;
  size_t k = ctui_kitty_gfx_build(&g, NULL, 0, out + n, cap - (size_t)n, &err);
  if (k == 0) {
    ctui_logf(E_WRN, "[CTUI:GFX] - kitty put: %s\n", err);
    return 0;
  }
  return (size_t)n + k;
}

size_t ctui_gfx_kitty_unput_escape(char *out, size_t cap, unsigned int image_id,
                                   unsigned int placement_id) {
  if (image_id == 0 || placement_id == 0) {
    return 0;
  }
  /* d=i: the placement only, the image data stays */
  CTUI_KITTY_GFX g = {
      .a = 'd', .d = 'i', .i = image_id, .p = placement_id, .q = 1};
  const char *err = NULL;
  return ctui_kitty_gfx_build(&g, NULL, 0, out, cap, &err);
}

void ctui_gfx_kitty_put(unsigned int image_id, unsigned int placement_id,
                        int row, int col, int cols, int rows, int z) {
  if (g_sink) {
    g_sink->put(g_sink_ctx, image_id, placement_id, row, col, cols, rows, z);
    return;
  }
  char out[160];
  size_t n =
      isatty(STDOUT_FILENO)
          ? ctui_gfx_kitty_put_escape(out, sizeof out, image_id, placement_id,
                                      row, col, cols, rows, z)
          : 0;
  if (n == 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_put rejected @ tick %d (id=%u, p=%u, "
              "%dx%d @ %d,%d)\n",
              ctui_tick_advance(), image_id, placement_id, cols, rows, row,
              col);
    return;
  }
  kitty_batch_append(out, n);
}

int ctui_gfx_kitty_put_src_ok(void) {
  if (g_sink) {
    return g_sink->put_src &&
           (!g_sink->put_src_ok || g_sink->put_src_ok(g_sink_ctx));
  }
  return (ctui_g_gfx_mode & CTUI_GFX_KITTY) && isatty(STDOUT_FILENO);
}

int ctui_gfx_kitty_put_src(unsigned int image_id, unsigned int placement_id,
                           int row, int col, int cols, int rows, int z, int sx,
                           int sy, int sw, int sh) {
  if (sw < 1 || sh < 1 || sx < 0 || sy < 0 || !ctui_gfx_kitty_put_src_ok()) {
    return -1;
  }
  if (g_sink) {
    g_sink->put_src(g_sink_ctx, image_id, placement_id, row, col, cols, rows, z,
                    sx, sy, sw, sh);
    return 0;
  }
  char out[192];
  size_t n =
      ctui_gfx_kitty_put_src_escape(out, sizeof out, image_id, placement_id,
                                    row, col, cols, rows, z, sx, sy, sw, sh);
  if (n == 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_put_src rejected @ tick %d (id=%u, p=%u, "
              "%dx%d @ %d,%d)\n",
              ctui_tick_advance(), image_id, placement_id, cols, rows, row,
              col);
    return -1;
  }
  kitty_batch_append(out, n);
  return 0;
}

void ctui_gfx_kitty_unput(unsigned int image_id, unsigned int placement_id) {
  if (g_sink) {
    g_sink->unput(g_sink_ctx, image_id, placement_id);
    return;
  }
  char out[96];
  size_t n =
      isatty(STDOUT_FILENO)
          ? ctui_gfx_kitty_unput_escape(out, sizeof out, image_id, placement_id)
          : 0;
  if (n == 0) {
    ctui_logf(E_WRN,
              "[CTUI:GFX] - kitty_unput rejected @ tick %d (id=%u, p=%u)\n",
              ctui_tick_advance(), image_id, placement_id);
    return;
  }
  kitty_batch_append(out, n);
}
