#define _GNU_SOURCE
#include "link.h"
#include "wire.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* an image being painted (image_begin()'s buffer), kept between frames:
 * a keep needs the last committed pixels */
typedef struct {
  uint32_t id;
  int w, h;
  unsigned char *px;
} PIX;

/* a live image's last call, kept for a host that lost it: what defines
 * image id (DISPLAY / COMMIT / RGBA / PX / FILE: one per id), a put of it
 * (one per id and placement), its wipe (one per id). Pixels a copy (a
 * COMMIT's are the PIX buffer's), a FILE's path its own */
typedef struct {
  uint32_t type;
  CTUI_LINK_M_GFX g;
  CTUI_LINK_M_WIPE w;
  unsigned char *px;
  char *path;
} REC;

struct CTUI_LINK {
  int fd;
  CTUI_SCREEN *screen;
  CTUI_INPUT_SOURCE src;
  /* the host's grid (shared), its generation */
  uint32_t gen;
  int rows, cols;
  CTUI_CELL *grid;
  size_t grid_bytes;
  /* the newest cells and which changed since the last frame shipped; one
   * frame in flight until the host acks it */
  CTUI_CELL *latest;
  unsigned char *dirty;
  int any_dirty, inflight;
  CTUI_LINK_RUN *runs;
  /* clusters the host knows, by the app's index */
  unsigned char *told;
  uint32_t n_told;
  int resized;
  CTUI_RESIZE_EVENT_DATA resize;
  CTUI_LINK_M_EVENT ev;
  PIX *pix;
  int n_pix;
  CTUI_LINK_APP_FN app;
  void *app_ctx;
  CTUI_LINK_DND_FN dnd;
  void *dnd_ctx;
  int dnd_can; /* the host sent DND_CAN (since its last RESET) */
  int scroll_can; /* the host sent SCROLL_CAN (since its last RESET) */
  int layer_can;  /* the host sent LAYER_CAN (since its last RESET) */
  int crop_can;   /* the host sent CROP_CAN (since its last RESET) */
  /* the cells the grid holds: its own, then (a host that makes them) the
   * layers' spills -- all of them or none */
  size_t ncells;
  /* the newest layers, and whether the host has them yet */
  CTUI_LAYER layer[CTUI_LAYERS];
  int layers_dirty;
  /* an OSC from the host for the loop (take()'s 2) */
  CTUI_OSC_EVENT_DATA osc;
  char *osc_text;
  char *buf; /* a message in */
  /* what a host that lost it all (CTUI_LINK_RESET) is sent again: the
   * live images' calls (REC), the default colours, the pointer's shape */
  REC *recs;
  int n_recs;
  int has_default;
  CTUI_LINK_M_DEFAULT dflt;
  char pointer[CTUI_LINK_POINTER_MAX];
  int full; /* the next frame ships every cell (a new grid's first) */
};

static int send0(CTUI_LINK *l, uint32_t type, const void *fixed, size_t n) {
  if (ctui_link_send(l->fd, type, fixed, n, NULL, 0, -1) != 0) {
    ctui_logf(E_WRN, "[CTUI:LINK] - a message (%u) didn't go\n", type);
    return -1;
  }
  return 0;
}

/* --- the pointer --- */

static void pointer(void *ctx, const char *name) {
  CTUI_LINK *l = ctx;
  size_t n = strlen(name) + 1;
  if (n <= CTUI_LINK_POINTER_MAX) {
    memcpy(l->pointer, name, n);
    ctui_link_send(l->fd, CTUI_LINK_POINTER, name, n, NULL, 0, -1);
  }
}

/* --- frames --- */

/* the host told about cluster ch before a frame names it */
static void tell_cluster(CTUI_LINK *l, uint32_t ch) {
  uint32_t i = ch & ~CTUI_CELL_CLUSTER;
  if (i < l->n_told && l->told[i]) {
    return;
  }
  if (i >= l->n_told) {
    uint32_t n = i + 64;
    unsigned char *t = realloc(l->told, n);
    if (!t) {
      return;
    }
    memset(t + l->n_told, 0, n - l->n_told);
    l->told = t;
    l->n_told = n;
  }
  int n = 0;
  const uint32_t *cps = ctui_cell_cluster(ch, &n);
  if (!cps || n <= 0 || n > CTUI_CLUSTER_MAX) {
    return;
  }
  CTUI_LINK_M_CLUSTER m = {.index = i, .n = (uint32_t)n};
  memcpy(m.cps, cps, (size_t)n * sizeof *cps);
  if (send0(l, CTUI_LINK_CLUSTER, &m, sizeof m) == 0) {
    l->told[i] = 1;
  }
}

/* the run row of cell i: the grid's, past it rows + a spill's slot */
static int run_row(const CTUI_LINK *l, size_t i, size_t *col) {
  size_t grid = (size_t)l->rows * (size_t)l->cols;
  if (i < grid) {
    *col = i % (size_t)l->cols;
    return (int)(i / (size_t)l->cols);
  }
  size_t stride = CTUI_SPILL(l->rows, l->cols);
  *col = (i - grid) % stride;
  return l->rows + (int)((i - grid) / stride);
}

/* what changed since the last frame shipped, into the grid and to the
 * host as its runs: one frame in flight */
static void ship(CTUI_LINK *l) {
  if (l->inflight || (!l->any_dirty && !l->layers_dirty) || !l->grid) {
    return;
  }
  uint32_t nr = 0;
  int all = 0;
  size_t n = l->ncells, col0, colj;
  for (size_t i = 0; i < n; i++) {
    if (!l->dirty[i]) {
      continue;
    }
    size_t j = i;
    int row = run_row(l, i, &col0);
    while (j < n && l->dirty[j] && run_row(l, j, &colj) == row) {
      uint32_t ch = l->latest[j].ch;
      if ((ch & CTUI_CELL_CLUSTER) && !(ch & CTUI_CELL_CONT)) {
        tell_cluster(l, ch);
      }
      l->dirty[j++] = 0;
    }
    memcpy(&l->grid[i], &l->latest[i], (j - i) * sizeof(CTUI_CELL));
    if (nr < CTUI_LINK_RUNS) {
      l->runs[nr] = (CTUI_LINK_RUN){.row = (uint16_t)row,
                                    .col = (uint16_t)col0,
                                    .n = (uint16_t)(j - i)};
    }
    nr++;
    i = j - 1;
  }
  if (nr > CTUI_LINK_RUNS) {
    all = 1;
  }
  if (l->layers_dirty) {
    CTUI_LINK_M_LAYERS m = {.gen = l->gen};
    memcpy(m.layer, l->layer, sizeof m.layer);
    send0(l, CTUI_LINK_LAYERS, &m, sizeof m);
    l->layers_dirty = 0;
    if (!nr) {
      /* the layers alone moved: a frame of one empty run (none would be
       * the whole grid) */
      l->runs[nr++] = (CTUI_LINK_RUN){0, 0, 0};
    }
  }
  CTUI_LINK_M_FRAME f = {.gen = l->gen, .runs = all ? 0 : nr};
  l->any_dirty = 0;
  if (ctui_link_send(l->fd, CTUI_LINK_FRAME, &f, sizeof f, l->runs,
                     all ? 0 : nr * sizeof *l->runs, -1) != 0) {
    ctui_logf(E_WRN, "[CTUI:LINK] - a frame didn't go\n");
    return;
  }
  l->inflight = 1;
}

/* the screen sink: always takes the frame, the host gets it when it's
 * done with the one before */
static int sink_frame(void *ctx, const CTUI_SCREEN *s) {
  CTUI_LINK *l = ctx;
  if (s->rows != l->rows || s->cols != l->cols) {
    return 0; /* a grid that's gone: the resize redraws all of it */
  }
  /* the spills and layers only to a host that draws them */
  int layers = l->layer_can && l->ncells == ctui_screen_ncells(s);
  size_t n = layers ? l->ncells : (size_t)s->rows * (size_t)s->cols;
  int full = l->full;
  l->full = 0;
  if (layers && (full || memcmp(l->layer, s->layer, sizeof l->layer))) {
    memcpy(l->layer, s->layer, sizeof l->layer);
    l->layers_dirty = 1;
  }
  for (size_t i = 0; i < n; i++) {
    if (full || memcmp(&s->cells[i], &s->buffer[i], sizeof(CTUI_CELL)) != 0) {
      l->latest[i] = s->cells[i];
      l->dirty[i] = 1;
      l->any_dirty = 1;
    }
  }
  ship(l);
  return 0;
}

/* the host draws layers once it said so */
static int sink_layers(void *ctx) { return ((CTUI_LINK *)ctx)->layer_can; }

static const CTUI_SCREEN_SINK k_screen = {.frame = sink_frame,
                                          .layers = sink_layers};

/* --- images --- */

static PIX *pix_find(CTUI_LINK *l, uint32_t id) {
  for (int i = 0; i < l->n_pix; i++) {
    if (l->pix[i].id == id) {
      return &l->pix[i];
    }
  }
  return NULL;
}

static void pix_drop(CTUI_LINK *l, uint32_t id) {
  PIX *p = pix_find(l, id);
  if (p) {
    free(p->px);
    *p = l->pix[--l->n_pix];
  }
}

/* --- what a host that lost it all is sent again --- */

static int rec_define(uint32_t type) {
  return type == CTUI_LINK_G_DISPLAY || type == CTUI_LINK_G_COMMIT ||
         type == CTUI_LINK_G_RGBA || type == CTUI_LINK_G_PX ||
         type == CTUI_LINK_G_FILE;
}

/* the kind a record's slot is per: 0 an image's definition, 1 a put, 2 a
 * wipe */
static int rec_kind(uint32_t type) {
  return type == CTUI_LINK_G_PUT ? 1 : type == CTUI_LINK_G_WIPE ? 2 : 0;
}

static void rec_clear(REC *r) {
  free(r->px);
  free(r->path);
}

/* image id's records gone (a put's only with placement id2, else all) */
static void rec_drop(CTUI_LINK *l, uint32_t id, int put_only, uint32_t id2) {
  for (int i = 0; i < l->n_recs;) {
    REC *r = &l->recs[i];
    uint32_t rid = r->type == CTUI_LINK_G_WIPE ? r->w.id : r->g.id;
    if (rid == id &&
        (!put_only || (r->type == CTUI_LINK_G_PUT && r->g.id2 == id2))) {
      rec_clear(r);
      memmove(r, r + 1, (size_t)(l->n_recs - i - 1) * sizeof *r);
      l->n_recs--;
    } else {
      i++;
    }
  }
}

/* the record for this call's slot, emptied (a new one at the end: the
 * order the calls came in) */
static REC *rec_slot(CTUI_LINK *l, uint32_t type, uint32_t id, uint32_t id2) {
  int kind = rec_kind(type);
  for (int i = 0; i < l->n_recs; i++) {
    REC *r = &l->recs[i];
    uint32_t rid = r->type == CTUI_LINK_G_WIPE ? r->w.id : r->g.id;
    if (rec_kind(r->type) == kind && rid == id &&
        (kind != 1 || r->g.id2 == id2)) {
      rec_clear(r);
      memset(r, 0, sizeof *r);
      r->type = type;
      return r;
    }
  }
  REC *t = realloc(l->recs, (size_t)(l->n_recs + 1) * sizeof *t);
  if (!t) {
    return NULL;
  }
  l->recs = t;
  REC *r = &l->recs[l->n_recs++];
  memset(r, 0, sizeof *r);
  r->type = type;
  return r;
}

/* an image's call kept: g's fields, a copy of its pixels (copy: rgba w x
 * h, or NULL: none kept -- a COMMIT's are the PIX buffer's) */
static void rec_gfx(CTUI_LINK *l, uint32_t type, const CTUI_LINK_M_GFX *g,
                    const unsigned char *copy) {
  REC *r = rec_slot(l, type, g->id, g->id2);
  if (!r) {
    return;
  }
  r->g = *g;
  if (copy) {
    size_t bytes = (size_t)g->width * (size_t)g->height * 4u;
    r->px = malloc(bytes);
    if (!r->px) {
      rec_drop(l, g->id, 0, 0);
      return;
    }
    memcpy(r->px, copy, bytes);
  }
}

/* an image call with pixels (w x h RGBA) in an fd of their own */
static void send_px(CTUI_LINK *l, uint32_t type, const CTUI_LINK_M_GFX *g,
                    const unsigned char *rgba) {
  size_t bytes = (size_t)g->width * (size_t)g->height * 4u;
  int fd = rgba && bytes ? ctui_link_memfd(rgba, bytes) : -1;
  if (fd < 0) {
    ctui_logf(E_WRN, "[CTUI:LINK] - an image's pixels couldn't be sent\n");
    return;
  }
  if (ctui_link_send(l->fd, type, g, sizeof *g, NULL, 0, fd) != 0) {
    ctui_logf(E_WRN, "[CTUI:LINK] - an image call (%u) didn't go\n", type);
  }
  close(fd);
}

static void g_display(void *ctx, int row, int col, int cell_cols, int cell_rows,
                      const unsigned char *rgba, int width, int height,
                      unsigned int image_id, int z) {
  CTUI_LINK_M_GFX g = {.id = image_id,
                       .row = row,
                       .col = col,
                       .cols = cell_cols,
                       .rows = cell_rows,
                       .z = z,
                       .width = width,
                       .height = height};
  send_px(ctx, CTUI_LINK_G_DISPLAY, &g, rgba);
  rec_gfx(ctx, CTUI_LINK_G_DISPLAY, &g, rgba);
}

static unsigned char *g_image_begin(void *ctx, unsigned int image_id, int width,
                                    int height, int keep) {
  (void)keep; /* the buffer holds the last commit's pixels either way */
  CTUI_LINK *l = ctx;
  if (width <= 0 || height <= 0) {
    return NULL;
  }
  PIX *p = pix_find(l, image_id);
  if (!p) {
    PIX *t = realloc(l->pix, (size_t)(l->n_pix + 1) * sizeof *t);
    if (!t) {
      return NULL;
    }
    l->pix = t;
    p = &l->pix[l->n_pix++];
    *p = (PIX){.id = image_id};
  }
  if (p->w != width || p->h != height) {
    unsigned char *px = calloc((size_t)width * (size_t)height, 4);
    if (!px) {
      return NULL;
    }
    free(p->px);
    p->px = px;
    p->w = width;
    p->h = height;
  }
  return p->px;
}

static void g_image_commit(void *ctx, unsigned int image_id, int row, int col,
                           int cell_cols, int cell_rows, int z) {
  CTUI_LINK *l = ctx;
  PIX *p = pix_find(l, image_id);
  if (!p) {
    return;
  }
  CTUI_LINK_M_GFX g = {.id = image_id,
                       .row = row,
                       .col = col,
                       .cols = cell_cols,
                       .rows = cell_rows,
                       .z = z,
                       .width = p->w,
                       .height = p->h};
  send_px(l, CTUI_LINK_G_COMMIT, &g, p->px);
  rec_gfx(l, CTUI_LINK_G_COMMIT, &g, NULL);
}

static void g_image_free(void *ctx, unsigned int image_id) {
  CTUI_LINK *l = ctx;
  pix_drop(l, image_id);
  rec_drop(l, image_id, 0, 0);
  CTUI_LINK_M_GFX g = {.id = image_id};
  send0(l, CTUI_LINK_G_FREE, &g, sizeof g);
}

static void g_delete(void *ctx, unsigned int image_id) {
  CTUI_LINK *l = ctx;
  pix_drop(l, image_id);
  rec_drop(l, image_id, 0, 0);
  CTUI_LINK_M_GFX g = {.id = image_id};
  send0(l, CTUI_LINK_G_DELETE, &g, sizeof g);
}

static void g_place_file(void *ctx, unsigned int image_id, const char *path,
                         int cols, int rows) {
  CTUI_LINK *l = ctx;
  CTUI_LINK_M_GFX g = {.id = image_id, .cols = cols, .rows = rows};
  if (ctui_link_send(l->fd, CTUI_LINK_G_FILE, &g, sizeof g, path,
                     strlen(path) + 1, -1) != 0) {
    ctui_logf(E_WRN, "[CTUI:LINK] - a placed file didn't go\n");
  }
  REC *r = rec_slot(l, CTUI_LINK_G_FILE, image_id, 0);
  if (r) {
    r->g = g;
    if (!(r->path = strdup(path))) {
      rec_drop(l, image_id, 0, 0);
    }
  }
}

static void g_place_rgba(void *ctx, unsigned int image_id,
                         const unsigned char *rgba, int width, int height,
                         int cols, int rows) {
  CTUI_LINK_M_GFX g = {.id = image_id,
                       .cols = cols,
                       .rows = rows,
                       .width = width,
                       .height = height};
  send_px(ctx, CTUI_LINK_G_RGBA, &g, rgba);
  rec_gfx(ctx, CTUI_LINK_G_RGBA, &g, rgba);
}

static void g_display_px(void *ctx, int row, int col, int cell_cols,
                         int cell_rows, int x, int y, int w, int h,
                         const unsigned char *rgba, int width, int height,
                         unsigned int image_id, int z) {
  CTUI_LINK_M_GFX g = {.id = image_id,
                       .row = row,
                       .col = col,
                       .cols = cell_cols,
                       .rows = cell_rows,
                       .z = z,
                       .width = width,
                       .height = height,
                       .x = x,
                       .y = y,
                       .w = w,
                       .h = h};
  send_px(ctx, CTUI_LINK_G_PX, &g, rgba);
  rec_gfx(ctx, CTUI_LINK_G_PX, &g, rgba);
}

static void g_wipe(void *ctx, unsigned int image_id, unsigned int left_id,
                   unsigned int marker_id, double x, double px_per_s,
                   double x_end) {
  CTUI_LINK_M_WIPE m = {.id = image_id,
                        .left = left_id,
                        .marker = marker_id,
                        .x = x,
                        .px_per_s = px_per_s,
                        .x_end = x_end};
  send0(ctx, CTUI_LINK_G_WIPE, &m, sizeof m);
  REC *r = rec_slot(ctx, CTUI_LINK_G_WIPE, image_id, 0);
  if (r) {
    r->w = m;
  }
}

static void g_put(void *ctx, unsigned int image_id, unsigned int placement_id,
                  int row, int col, int cols, int rows, int z) {
  CTUI_LINK_M_GFX g = {.id = image_id,
                       .id2 = placement_id,
                       .row = row,
                       .col = col,
                       .cols = cols,
                       .rows = rows,
                       .z = z};
  send0(ctx, CTUI_LINK_G_PUT, &g, sizeof g);
  rec_gfx(ctx, CTUI_LINK_G_PUT, &g, NULL);
}

static void g_put_src(void *ctx, unsigned int image_id,
                      unsigned int placement_id, int row, int col, int cols,
                      int rows, int z, int sx, int sy, int sw, int sh) {
  CTUI_LINK *l = ctx;
  if (!l->crop_can) {
    return; /* ctui_gfx_kitty_put_src() asked g_put_src_ok() first */
  }
  CTUI_LINK_M_GFX g = {.id = image_id,
                       .id2 = placement_id,
                       .row = row,
                       .col = col,
                       .cols = cols,
                       .rows = rows,
                       .z = z,
                       .x = sx,
                       .y = sy,
                       .w = sw,
                       .h = sh};
  send0(l, CTUI_LINK_G_PUT, &g, sizeof g);
  rec_gfx(l, CTUI_LINK_G_PUT, &g, NULL);
}

static int g_put_src_ok(void *ctx) { return ((CTUI_LINK *)ctx)->crop_can; }

static void g_unput(void *ctx, unsigned int image_id,
                    unsigned int placement_id) {
  CTUI_LINK_M_GFX g = {.id = image_id, .id2 = placement_id};
  send0(ctx, CTUI_LINK_G_UNPUT, &g, sizeof g);
  rec_drop(ctx, image_id, 1, placement_id);
}

static void g_flush(void *ctx) { send0(ctx, CTUI_LINK_G_FLUSH, NULL, 0); }

static const CTUI_GFX_SINK k_gfx = {
    .display = g_display,
    .image_begin = g_image_begin,
    .image_commit = g_image_commit,
    .image_free = g_image_free,
    .delete = g_delete,
    .place_file = g_place_file,
    .place_rgba = g_place_rgba,
    .display_px = g_display_px,
    .wipe = g_wipe,
    .put = g_put,
    .unput = g_unput,
    .flush = g_flush,
    .put_src = g_put_src,
    .put_src_ok = g_put_src_ok,
};

/* --- the host's messages --- */

/* a host that lost it all (CTUI_LINK_RESET): told it all again -- the
 * clusters as frames name them, the whole screen with the next grid's
 * first frame (take_grid), the frame in flight forgotten (its ack won't
 * come) */
/* fine scroll asked of a host that offered it */
static void want_scroll(void *ctx) {
  CTUI_LINK *l = ctx;
  if (l->scroll_can && ctui_mouse_scroll_fine_on()) {
    send0(l, CTUI_LINK_SCROLL_WANT, NULL, 0);
  }
}

static void take_reset(CTUI_LINK *l) {
  l->dnd_can = 0; /* a new host says again whether it does */
  l->scroll_can = 0;
  l->layer_can = 0;
  l->crop_can = 0;
  l->layers_dirty = 0;
  if (l->told) {
    memset(l->told, 0, l->n_told);
  }
  l->inflight = 0;
  if (l->has_default) {
    send0(l, CTUI_LINK_DEFAULT, &l->dflt, sizeof l->dflt);
  }
  if (l->pointer[0]) {
    ctui_link_send(l->fd, CTUI_LINK_POINTER, l->pointer, strlen(l->pointer) + 1,
                   NULL, 0, -1);
  }
  /* the images, then what puts them elsewhere, then their wipes */
  for (int kind = 0; kind < 3; kind++) {
    for (int i = 0; i < l->n_recs; i++) {
      const REC *r = &l->recs[i];
      if (rec_kind(r->type) != kind) {
        continue;
      }
      if (r->type == CTUI_LINK_G_WIPE) {
        send0(l, CTUI_LINK_G_WIPE, &r->w, sizeof r->w);
      } else if (r->type == CTUI_LINK_G_FILE) {
        ctui_link_send(l->fd, CTUI_LINK_G_FILE, &r->g, sizeof r->g, r->path,
                       strlen(r->path) + 1, -1);
      } else if (r->type == CTUI_LINK_G_PUT) {
        send0(l, CTUI_LINK_G_PUT, &r->g, sizeof r->g);
      } else if (rec_define(r->type)) {
        PIX *p = r->type == CTUI_LINK_G_COMMIT ? pix_find(l, r->g.id) : NULL;
        const unsigned char *px = p ? p->px : r->px;
        if (px) {
          send_px(l, r->type, &r->g, px);
        }
      }
    }
  }
  if (l->n_recs) {
    send0(l, CTUI_LINK_G_FLUSH, NULL, 0);
  }
  ctui_logf(E_INF,
            "[CTUI:LINK] - the host lost it all: %d image call(s) sent again "
            "@ tick %d\n",
            l->n_recs, ctui_tick_advance());
}

/* a new grid from the host: mapped, the newest cells sized to it */
static int take_grid(CTUI_LINK *l, const CTUI_LINK_M_GRID *g, int fd) {
  if (fd < 0 || g->rows <= 0 || g->cols <= 0 ||
      (unsigned)g->rows + (unsigned)g->cols >= CTUI_LINK_SIDES_MAX) {
    return -1;
  }
  /* an older host's grid is its cells alone: no spills in it */
  size_t n = (size_t)g->rows * (size_t)g->cols;
  size_t all = n + CTUI_LAYERS * CTUI_SPILL(g->rows, g->cols);
  struct stat st;
  if (fstat(fd, &st) == 0 && (size_t)st.st_size >= all * sizeof(CTUI_CELL)) {
    n = all;
  }
  void *map = mmap(NULL, n * sizeof(CTUI_CELL), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
  CTUI_CELL *latest = calloc(n, sizeof *latest);
  unsigned char *dirty = calloc(n, 1);
  if (map == MAP_FAILED || !latest || !dirty) {
    if (map != MAP_FAILED) {
      munmap(map, n * sizeof(CTUI_CELL));
    }
    free(latest);
    free(dirty);
    return -1;
  }
  if (l->grid) {
    munmap(l->grid, l->grid_bytes);
  }
  free(l->latest);
  free(l->dirty);
  l->grid = map;
  l->grid_bytes = n * sizeof(CTUI_CELL);
  l->ncells = n;
  l->layers_dirty = 0;
  l->latest = latest;
  l->dirty = dirty;
  l->any_dirty = 0;
  l->gen = g->gen;
  l->rows = g->rows;
  l->cols = g->cols;
  l->resize.rows = g->rows;
  l->resize.cols = g->cols;
  l->resized = 1;
  /* the new grid starts empty: its first frame is every cell, the next
   * flush handing one even when the app's screen didn't change */
  l->full = 1;
  if (l->screen) {
    ctui_screen_set_sink(l->screen, &k_screen, l);
  }
  ctui_cell_px_set(g->cw, g->ch);
  ctui_logf(E_INF, "[CTUI:LINK] - grid %dx%d, cells %dx%d px @ tick %d\n",
            g->cols, g->rows, g->cw, g->ch, ctui_tick_advance());
  return 0;
}

/* one message: 1 an event for the loop in l->ev, 0 handled, -1 broken */
static int take(CTUI_LINK *l, long len, int fd) {
  const CTUI_LINK_HDR *h = (const CTUI_LINK_HDR *)l->buf;
  const char *body = l->buf + sizeof *h;
  size_t blen = (size_t)len - sizeof *h;
  int r = 0;
  switch (h->type) {
  case CTUI_LINK_GRID:
    if (blen < sizeof(CTUI_LINK_M_GRID)) {
      r = -1;
      break;
    }
    CTUI_LINK_M_GRID g;
    memcpy(&g, body, sizeof g);
    r = take_grid(l, &g, fd);
    break;
  case CTUI_LINK_ACK:
    l->inflight = 0;
    ship(l);
    break;
  case CTUI_LINK_RESET:
    take_reset(l);
    break;
  case CTUI_LINK_EVENT:
    /* an older host's is shorter (no scroll_x/y): zeros for the rest */
    if (blen < CTUI_LINK_EVENT_MIN) {
      r = -1;
      break;
    }
    memset(&l->ev, 0, sizeof l->ev);
    memcpy(&l->ev, body, blen < sizeof l->ev ? blen : sizeof l->ev);
    r = 1;
    break;
  case CTUI_LINK_SCROLL_CAN:
    l->scroll_can = 1;
    want_scroll(l);
    break;
  case CTUI_LINK_CROP_CAN:
    l->crop_can = 1;
    break;
  case CTUI_LINK_LAYER_CAN:
    /* the layers and spills go from the next frame: every cell again */
    l->layer_can = 1;
    if (l->screen) {
      ctui_screen_set_sink(l->screen, &k_screen, l);
    }
    break;
  case CTUI_LINK_APP:
    if (l->app) {
      l->app(l->app_ctx, body, blen);
    }
    break;
  case CTUI_LINK_DND_TELL: {
    CTUI_LINK_DND m;
    const char *mimes = ctui_link_dnd_parse(body, blen, &m);
    if (!mimes) {
      r = -1;
      break;
    }
    if (m.kind == CTUI_LINK_DND_CAN) {
      l->dnd_can = 1;
    }
    if (l->dnd) {
      l->dnd(l->dnd_ctx, &m, mimes, fd);
      fd = -1; /* the callee's */
    }
    break;
  }
  case CTUI_LINK_OSC_IN: {
    int code;
    size_t n;
    const char *text = ctui_link_osc_parse(body, blen, &code, &n);
    if (!text) {
      r = -1;
      break;
    }
    if (!l->osc_text && !(l->osc_text = malloc(CTUI_OSC_MAX + 1))) {
      break;
    }
    memcpy(l->osc_text, text, n + 1);
    l->osc = (CTUI_OSC_EVENT_DATA){
        .code = code, .text = l->osc_text, .len = n, .truncated = 0};
    r = 2;
    break;
  }
  default:
    ctui_logf(E_WRN, "[CTUI:LINK] - a message the app doesn't know (%u)\n",
              h->type);
  }
  if (fd >= 0) {
    close(fd);
  }
  return r;
}

static int src_next(void *ctx, CTUI_EVENT *ev, int readable) {
  CTUI_LINK *l = ctx;
  for (;;) {
    if (l->resized) {
      l->resized = 0;
      ev->type = CTUI_RESIZE_EVENT;
      ev->scope = CTUI_EVENT_SCOPE_GLOBAL;
      ev->ev_source = "terminal";
      ev->event_data = &l->resize;
      ev->origin = NULL;
      return 1;
    }
    if (!readable) {
      return 0;
    }
    int fd;
    long len = ctui_link_recv(l->fd, l->buf, &fd);
    if (len == 0) {
      return 0;
    }
    if (len < 0) {
      ctui_logf(E_INF, "[CTUI:LINK] - the host's gone @ tick %d\n",
                ctui_tick_advance());
      return -1;
    }
    int r = take(l, len, fd);
    if (r < 0) {
      ctui_logf(E_ERR, "[CTUI:LINK] - a broken message from the host\n");
      return -1;
    }
    if (r > 0) {
      ev->type = r == 2 ? CTUI_OSC_EVENT : (CTUI_EVENTTYPE)l->ev.type;
      ev->scope = CTUI_EVENT_SCOPE_GLOBAL;
      ev->ev_source = "input";
      ev->event_data = r == 2 ? (void *)&l->osc : (void *)&l->ev.d;
      ev->origin = NULL;
      return 1;
    }
  }
}

/* --- open, attach, close --- */

CTUI_LINK *ctui_link_open(int fd, unsigned mode, int *rows, int *cols,
                          char *err, size_t n) {
  CTUI_LINK *l = calloc(1, sizeof *l);
  if (l) {
    l->buf = malloc(CTUI_LINK_MAX);
    l->runs = malloc(CTUI_LINK_RUNS * sizeof *l->runs);
  }
  if (!l || !l->buf || !l->runs) {
    snprintf(err, n, "out of memory");
    if (l) {
      free(l->buf);
      free(l->runs);
      free(l);
    }
    close(fd);
    return NULL;
  }
  l->fd = fd;
  CTUI_LINK_M_HELLO hello = {.magic = CTUI_LINK_MAGIC,
                             .version = CTUI_LINK_VERSION,
                             .cell_size = sizeof(CTUI_CELL)};
  if (send0(l, CTUI_LINK_HELLO, &hello, sizeof hello) != 0) {
    snprintf(err, n, "the host isn't there");
    ctui_link_close(l);
    return NULL;
  }
  /* the first grid: what to draw at */
  while (!l->grid) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, 5000) <= 0) {
      snprintf(err, n, "no grid from the host");
      ctui_link_close(l);
      return NULL;
    }
    int mfd;
    long len = ctui_link_recv(fd, l->buf, &mfd);
    if (len < 0 || (len > 0 && take(l, len, mfd) < 0)) {
      snprintf(err, n, "the host went before its grid");
      ctui_link_close(l);
      return NULL;
    }
  }
  l->resized = 0; /* the app's first size, not a resize */
  *rows = l->rows;
  *cols = l->cols;
  ctui_gfx_set_mode(mode);
  ctui_gfx_set_sink(&k_gfx, l);
  ctui_pointer_set_sink(pointer, l);
  ctui_mouse_scroll_fine_set_sink(want_scroll, l);
  l->src = (CTUI_INPUT_SOURCE){.fd = fd, .next = src_next, .ctx = l};
  return l;
}

void ctui_link_attach(CTUI_LINK *l, CTUI_SCREEN *screen) {
  l->screen = screen;
  ctui_screen_set_sink(screen, &k_screen, l);
  ctui_input_set_source(&l->src);
}

void ctui_link_close(CTUI_LINK *l) {
  if (!l) {
    return;
  }
  if (l->src.ctx) {
    ctui_input_set_source(NULL);
    ctui_gfx_set_sink(NULL, NULL);
    ctui_pointer_set_sink(NULL, NULL);
    ctui_mouse_scroll_fine_set_sink(NULL, NULL);
  }
  if (l->screen) {
    ctui_screen_set_sink(l->screen, NULL, NULL);
  }
  if (l->grid) {
    munmap(l->grid, l->grid_bytes);
  }
  for (int i = 0; i < l->n_pix; i++) {
    free(l->pix[i].px);
  }
  free(l->pix);
  for (int i = 0; i < l->n_recs; i++) {
    rec_clear(&l->recs[i]);
  }
  free(l->recs);
  free(l->latest);
  free(l->dirty);
  free(l->told);
  free(l->osc_text);
  free(l->runs);
  free(l->buf);
  close(l->fd);
  free(l);
}

void ctui_link_set_default(CTUI_LINK *l, uint32_t fg, uint32_t bg) {
  CTUI_LINK_M_DEFAULT m = {.fg = fg, .bg = bg};
  l->dflt = m;
  l->has_default = 1;
  send0(l, CTUI_LINK_DEFAULT, &m, sizeof m);
}

int ctui_link_app(CTUI_LINK *l, const void *msg, size_t n) {
  if (n > CTUI_LINK_MAX - sizeof(CTUI_LINK_HDR)) {
    return -1;
  }
  return ctui_link_send(l->fd, CTUI_LINK_APP, msg, n, NULL, 0, -1);
}

void ctui_link_on_app(CTUI_LINK *l, CTUI_LINK_APP_FN fn, void *ctx) {
  l->app = fn;
  l->app_ctx = ctx;
}

void ctui_link_on_dnd(CTUI_LINK *l, CTUI_LINK_DND_FN fn, void *ctx) {
  l->dnd = fn;
  l->dnd_ctx = ctx;
}

int ctui_link_dnd_can(const CTUI_LINK *l) { return l && l->dnd_can; }

int ctui_link_osc(CTUI_LINK *l, int code, const char *text, size_t n) {
  if (!l || !l->dnd_can) {
    return -1;
  }
  return ctui_link_osc_send(l->fd, CTUI_LINK_OSC_OUT, code, text, n);
}

int ctui_link_dnd(CTUI_LINK *l, const CTUI_LINK_DND *m, const char *mimes) {
  size_t n = mimes ? strlen(mimes) + 1 : 1;
  if (!l || !l->dnd_can || n > CTUI_LINK_DND_MIMES) {
    return -1;
  }
  return ctui_link_send(l->fd, CTUI_LINK_DND_ASK, m, sizeof *m,
                        mimes ? mimes : "", n, -1);
}
