#ifndef CTUI_GFX_H
#define CTUI_GFX_H

#include <stdint.h>

/* terminal-level graphics capability, negotiated once at ctui_init() time
 * (see term.h). Distinct from CTUI_COLOR_MODE_* (cell.h), which is a
 * per-cell encoding choice, not a terminal capability -- see
 * GFX_DESIGN.md's "Resolved open questions" for why these are two enums,
 * not one.
 *
 * Bit flags, not sequential indices: ctui_gfx_detect_caps() ORs together
 * every tier the terminal supports and callers test membership with a
 * plain &, so each tier needs its own bit. */
typedef enum {
  CTUI_GFX_ANSI16 = 1 << 0, /* mandatory floor -- always set, see below */
  CTUI_GFX_ANSI256 = 1 << 1,
  CTUI_GFX_TRUECOLOR = 1 << 2,
  CTUI_GFX_KITTY = 1 << 3, /* pixel graphics protocol */
} CTUI_GFX_MODE;

/* env-sniffing only for v1 (TERM, COLORTERM, KITTY_WINDOW_ID) -- no
 * escape-sequence capability querying yet (see GFX_DESIGN.md's Deferred
 * section). CTUI_GFX_ANSI16 is unconditionally set in the returned
 * bitmask: assumed universal in 2026, not derived from env vars that some
 * terminals may simply not bother setting. */
unsigned int ctui_gfx_detect_caps(void);

/* approximates one of the 9 CTUI_COLOR_* basic-palette indices (cell.h) as
 * a 24-bit RGB triple -- xterm's standard normal-intensity palette values,
 * close enough to "the same color" for a pixel-tier (Kitty) renderer that
 * has to draw the same zone/accent coloring its ANSI16 sibling uses, not
 * itself a claim about what any given user's terminal theme actually maps
 * those indices to. Promoted here once a second consumer (widgets/border.c's
 * Kitty gfx_render, alongside ctui-mus's own meter widget) needed the exact
 * same table -- see CLAUDE.md's promotion rule. */
void ctui_gfx_ansi16_rgb(unsigned char color, unsigned char *r,
                         unsigned char *g, unsigned char *b);

/* the session's tier set directly, for a host that never calls
 * ctui_init() (a window, a test): mode is one CTUI_GFX_MODE bit, as
 * ctui_init() would have negotiated. A host whose graphics sink (below)
 * shows images sets CTUI_GFX_KITTY, and widgets' kitty renderers run. */
void ctui_gfx_set_mode(unsigned int mode);

/* where the ctui_gfx_kitty_* image calls go instead of the terminal (a GPU
 * backend, a test): each member stands for the call of its name, same
 * arguments and meaning, minus the wire -- no isatty() check, no
 * compression, no shm. Every member is required. Images are named by
 * their id throughout (a CTUI_GFX_KITTY_IMAGE forwards its own id), so
 * image_begin() returns the buffer to paint (NULL: skip this frame) and
 * image_commit() places what was painted in it. flush() ends a frame's
 * graphics (ctui_widget_flush_gfx(), after the text: the screen sink's
 * frame() comes first, and a frame whose cells didn't change has no
 * frame() at all, only this). The terminal-only calls (frame_file/
 * animate, reply) have no member: under a sink their escapes are dropped
 * at the flush, logged. */
typedef struct {
  void (*display)(void *ctx, int row, int col, int cell_cols, int cell_rows,
                  const unsigned char *rgba, int width, int height,
                  unsigned int image_id, int z);
  unsigned char *(*image_begin)(void *ctx, unsigned int image_id, int width,
                                int height, int keep);
  void (*image_commit)(void *ctx, unsigned int image_id, int row, int col,
                       int cell_cols, int cell_rows, int z);
  void (*image_free)(void *ctx, unsigned int image_id);
  void (*delete)(void *ctx, unsigned int image_id);
  void (*place_file)(void *ctx, unsigned int image_id, const char *path,
                     int cols, int rows);
  /* place_file() of the pixels themselves (ctui_gfx_place_rgba()) */
  void (*place_rgba)(void *ctx, unsigned int image_id,
                     const unsigned char *rgba, int width, int height,
                     int cols, int rows);
  /* display() into a pixel rect of its cells (ctui_gfx_display_px()) */
  void (*display_px)(void *ctx, int row, int col, int cell_cols,
                     int cell_rows, int x, int y, int w, int h,
                     const unsigned char *rgba, int width, int height,
                     unsigned int image_id, int z);
  /* image_id shown as a wipe that moves (ctui_gfx_wipe()) */
  void (*wipe)(void *ctx, unsigned int image_id, unsigned int left_id,
               unsigned int marker_id, double x, double px_per_s,
               double x_end);
  void (*put)(void *ctx, unsigned int image_id, unsigned int placement_id,
              int row, int col, int cols, int rows, int z);
  void (*unput)(void *ctx, unsigned int image_id, unsigned int placement_id);
  void (*flush)(void *ctx);
  /* put() of the image's pixel rect sx, sy, sw x sh alone, scaled into the
   * cells as put() scales the whole (ctui_gfx_kitty_put_src()); NULL: the
   * sink can't crop */
  void (*put_src)(void *ctx, unsigned int image_id, unsigned int placement_id,
                  int row, int col, int cols, int rows, int z, int sx, int sy,
                  int sw, int sh);
  /* 1 while put_src() crops (a link: once its host offered it); NULL:
   * whenever put_src is there */
  int (*put_src_ok)(void *ctx);
} CTUI_GFX_SINK;

/* sends the image calls to sink (NULL: back to the terminal). Set it
 * before any image is made: an image keeps the path it was made on. */
void ctui_gfx_set_sink(const CTUI_GFX_SINK *sink, void *ctx);

/* 1 while a graphics sink takes the image calls */
int ctui_gfx_sunk(void);

/* width x height RGBA as image_id for its placeholder cells, fit into
 * cols x rows of them: what ctui_gfx_kitty_place_file() has a terminal
 * read from a PNG, without the file -- so only through a sink (a terminal
 * reads files). 0 once the sink took it, -1 when there's none (the caller
 * writes the PNG and places that: look/drawn.c) */
int ctui_gfx_place_rgba(unsigned int image_id, const unsigned char *rgba,
                        int width, int height, int cols, int rows);

/* ctui_gfx_kitty_display()'s picture scaled into the w x h px rect x, y px
 * from the top left of its cell_cols x cell_rows cells (in ctui_cell_px()'s
 * pixels), e.g. inside a frame shown as an image of its own: a small
 * picture goes as it is and the sink scales it. Only through a sink (kitty
 * scales to whole cells): 0 once the sink took it, -1 when there's none
 * (the caller paints the picture at its cells' size) */
int ctui_gfx_display_px(int row, int col, int cell_cols, int cell_rows, int x,
                        int y, int w, int h, const unsigned char *rgba,
                        int width, int height, unsigned int image_id, int z);

/* image_id (place_rgba()'s, shown by its placeholder cells) as a wipe:
 * left_id's pixels left of column x (in the image's texels), its own from
 * x on, and marker_id's centred on x (opaque where it has any alpha; 0:
 * none) -- a slider from its track filled, empty and its thumb
 * (look/control.h's CTUI_LOOK_CTL_PART_*). x moves at px_per_s from now
 * until x_end, the sink drawing each frame it presents where x is then,
 * so the motion is as smooth as the display, not the app's tick. Set
 * again each tick from the real position: one within a pixel of where
 * the sink has it already keeps its timeline (no step back). left_id 0
 * ends the wipe. Only through a sink: 0 once the sink took it, -1 when
 * there's none (the caller draws the control as a whole) */
int ctui_gfx_wipe(unsigned int image_id, unsigned int left_id,
                  unsigned int marker_id, double x, double px_per_s,
                  double x_end);

/* transmits and displays a width x height RGBA image via the Kitty
 * graphics protocol (https://sw.kovidgoyal.net/kitty/graphics-protocol/),
 * writing the APC escape sequence straight to stdout -- unlike every
 * ctui_widget_putc_*() variant, this bypasses CTUI_CELL entirely, since
 * pixel graphics can't be expressed as a colored character cell (see
 * GFX_DESIGN.md's "Non-degradable protocols"). row/col are 1-based
 * terminal cell coordinates (as consumed by the CUP cursor-position
 * escape, same convention ctui_screen_flush() uses); cell_cols/cell_rows
 * say how many character cells wide/tall the terminal should scale the
 * image to cover. rgba must be exactly width*height*4 bytes (8-bit RGBA,
 * row-major, no padding). image_id lets a caller re-transmit under the
 * same id on a later frame to replace the previous one in place, instead
 * of layering a new image on top each time -- pass any nonzero value
 * that's stable across a widget's redraws. Sent with q=1: no OK replies,
 * but kitty's refusals come back through the input loop, which logs them
 * ("[CTUI:GFX] - kitty refused a command"; ctui_input_loop() reads APC
 * replies instead of taking them for keys).
 *
 * z is the Kitty protocol's own placement z-index (spec: "Z-stacking of
 * images"): z>=0 draws above all text (the protocol's default, and what
 * every ctui-mus Kitty widget before this parameter existed always got,
 * hence z=0 being the right value for any caller that isn't specifically
 * trying to out-stack another Kitty image); z<0 draws below text but above
 * cell background colors. Ties between two images at the same z-index
 * break by image_id (lower id = lower stacking), so a caller that needs to
 * guarantee it wins against every other Kitty-rendered widget in the app --
 * e.g. an overlay that has to occlude other widgets' images it has no
 * knowledge of, not just its own previous frame -- should pick a z clearly
 * above 0 (see widgets/modal.c's own doc comment for the concrete case
 * this was added for) rather than relying on id ordering.
 *
 * Caller (ctui_app_render()'s Phase 4 dispatch, see widget.h's
 * ctui_widget_set_gfx_renderer()) is responsible for only calling this
 * once CTUI_GFX_KITTY is actually the negotiated ctui_g_gfx_mode -- this
 * function itself doesn't check. No-ops (logs E_WRN) if stdout isn't a
 * real terminal or the image is degenerate (non-positive dimensions or a
 * NULL buffer).
 *
 * Phase 5: the wire bytes this builds (CUP escape, every chunk's key-list
 * prefix, base64 body, terminator) are appended to an internal batch
 * buffer rather than written to stdout directly -- see
 * ctui_gfx_kitty_flush(), the only thing that actually issues a write().
 * Before base64-encoding, the raw RGBA payload is run through
 * ctui_deflate_compress() (unless ctui_gfx_kitty_set_compression(0)
 * turned that off) and the compressed bytes are used instead -- with
 * `o=z` added to the escape's key list -- whenever that's actually
 * smaller than the raw buffer; otherwise this transmits raw exactly as it
 * always did. Phase 6: if ctui_gfx_kitty_probe_shm() determined this
 * terminal supports Kitty's t=s (shared-memory) transmission medium, the
 * payload goes through a POSIX shm object instead of base64+chunking
 * (still through the same batch buffer, just a much shorter control
 * string); otherwise this falls back to the original t=d path
 * unchanged. All of this is invisible to the caller: same signature, same
 * "one call transmits one frame" contract. */
void ctui_gfx_kitty_display(int row, int col, int cell_cols, int cell_rows,
                            const unsigned char *rgba, int width, int height,
                            unsigned int image_id, int z);

/* a Kitty image the caller paints straight into: its pixel buffers are
 * POSIX shm objects mapped once, so a frame costs no copy, no deflate and
 * no shm_open()/ftruncate()/mmap() -- only a link(2) of the buffer's shm
 * object under a fresh name, which the terminal reads (t=s) and unlinks.
 * Kitty unlinks a t=s name only after it has read the whole object
 * (kitty/graphics.c: pread, close, shm_unlink), so a buffer whose frame
 * name is gone is free to paint again: up to CTUI_GFX_KITTY_IMAGE_BUFS
 * buffers rotate, and a terminal that falls behind shows as begin()
 * returning NULL (skip the frame) instead of frames queueing up.
 *
 * Where t=s isn't available (no kitty shm, link() fails) the same calls
 * work through one plain buffer and ctui_gfx_kitty_display() -- the
 * caller has one path either way. */
typedef struct CTUI_GFX_KITTY_IMAGE CTUI_GFX_KITTY_IMAGE;

#define CTUI_GFX_KITTY_IMAGE_BUFS 3

/* a buffer still unread after this long is taken back (the terminal
 * dropped it: a refusal, a detached window) */
#define CTUI_GFX_KITTY_IMAGE_STALE_MS 2000

/* image_id as in ctui_gfx_kitty_display(); NULL if out of memory */
CTUI_GFX_KITTY_IMAGE *ctui_gfx_kitty_image_new(unsigned int image_id);

/* the RGBA buffer (width*height*4 bytes, row-major, no padding, 64-byte
 * aligned) to paint the next frame into, or NULL when every buffer is
 * still waiting for the terminal (or on a local failure): skip this frame
 * and try again on the next. keep != 0 fills it with the last committed
 * frame (free when that buffer is itself free again, a copy otherwise),
 * for painters that only touch what changed; keep == 0 leaves whatever
 * the buffer held (repaint everything). Contents after a size change are
 * undefined either way. A begin() without a commit() sends nothing; the
 * next begin() may return the same buffer. */
unsigned char *ctui_gfx_kitty_image_begin(CTUI_GFX_KITTY_IMAGE *img, int width,
                                          int height, int keep);

/* transmits the buffer the last begin() returned, placed like
 * ctui_gfx_kitty_display() (same row/col/cells/z meaning, same rule:
 * only from a gfx_render, batched until ctui_gfx_kitty_flush()). Never
 * compressed on the t=s path: the terminal reads raw pixels out of the
 * shm object. No-op without an open begin(). cell_cols and cell_rows 0:
 * the pixels sent and held, placed nowhere (kitty's a=t) -- shown by
 * ctui_gfx_kitty_put() / _put_src() alone, which the caller makes again
 * after it (kitty may drop an image's placements with its new pixels). */
void ctui_gfx_kitty_image_commit(CTUI_GFX_KITTY_IMAGE *img, int row, int col,
                                 int cell_cols, int cell_rows, int z);

/* unmaps and unlinks the buffers (the terminal's image stays: see
 * ctui_gfx_kitty_delete()); NULL is a no-op */
void ctui_gfx_kitty_image_free(CTUI_GFX_KITTY_IMAGE *img);

/* removes an image previously placed by ctui_gfx_kitty_display() under
 * image_id -- unlike a colored character cell, a Kitty-placed image is a
 * raster overlay independent of the text grid, so it stays on screen even
 * after whatever widget put it there stops being drawn (e.g. a toggled-off
 * panel that ctui_split_render() simply no longer traverses). A caller
 * whose image can become not-currently-visible must call this explicitly
 * when that happens; there's no implicit cleanup. Deletes both the
 * placement and the stored image data (`d=I`) -- safe here since
 * ctui_gfx_kitty_display() always retransmits the full pixel buffer on
 * every redisplay rather than relying on previously cached data. No-op
 * (logs E_WRN) if stdout isn't a real terminal, same convention as
 * ctui_gfx_kitty_display(). Like ctui_gfx_kitty_display(), its escape
 * bytes go through the Phase 5 batch buffer, not a direct write(). */
void ctui_gfx_kitty_delete(unsigned int image_id);

/* the Kitty protocol's Unicode placeholder: a cell holding it (fg = the
 * image id) shows that cell's slice of the image's virtual placement --
 * see ctui_widget_put_kitty_placeholder() (widget.h) */
#define CTUI_GFX_KITTY_PLACEHOLDER 0x10EEEEu

/* how many image rows placeholders can address (kitty_row in cell.h) */
#define CTUI_GFX_KITTY_MAX_ROWS 255

/* the combining mark kitty reads as number n (0-based) in a placeholder's
 * row/column diacritic (its rowcolumn-diacritics.txt), n below
 * CTUI_GFX_KITTY_MAX_ROWS */
uint32_t ctui_gfx_kitty_diacritic(int n);

/* has the terminal load the PNG at path (an absolute path the terminal
 * process can read; it decodes the file itself) as image_id, with a
 * virtual placement cols x rows cells big (a=T,U=1,f=100,t=f): nothing
 * shows until cells hold CTUI_GFX_KITTY_PLACEHOLDER with that id. Unlike
 * ctui_gfx_kitty_display(), no pixels pass through here and nothing has to
 * run after the text flush: a widget draws the placeholders in its plain
 * render(), and the image scales into however many cells they cover.
 * Re-placing the same id replaces the image. Batched like every Kitty
 * escape (ctui_gfx_kitty_flush()); only call it once CTUI_GFX_KITTY was
 * negotiated. No-op (logs E_WRN) if stdout isn't a real terminal, the id
 * doesn't fit 24 bits or kitty would refuse the command (a path over
 * CTUI_KITTY_MAX_NAME, 2048 bytes: kitty.h). */
void ctui_gfx_kitty_place_file(unsigned int image_id, const char *path,
                               int cols, int rows);

/* one more frame of image_id (placed with ctui_gfx_kitty_place_file()):
 * the PNG at path, the same size as the image, shown for gap_ms (0:
 * kitty's default, 40 ms) once ctui_gfx_kitty_animate() runs them --
 * kitty plays the frames itself, nothing is redrawn here. Re-placing the
 * id drops them. Batched, after the placement in the same flush. */
void ctui_gfx_kitty_frame_file(unsigned int image_id, const char *path,
                               int gap_ms);
/* image_id's frames played round and round, the first shown for
 * first_gap_ms (0: kitty's default) */
void ctui_gfx_kitty_animate(unsigned int image_id, int first_gap_ms);

/* a placement of an image the terminal already holds (one placed with
 * ctui_gfx_kitty_place_file(), say) at row/col (1-based, as
 * ctui_gfx_kitty_display()), scaled to cols x rows cells, at z-index z,
 * as placement placement_id of it (1..0xFFFFFFFF; placing the same pair
 * again moves it). Unlike a placeholder this is no cell: text draws over
 * it when z < 0, and below CTUI_GFX_KITTY_Z_UNDER_BG only cells left on
 * the default background show it -- a bevel under a label, which a
 * dialog's painted cells cover. Nothing moves or clears it with the
 * text: the caller takes it away (ctui_gfx_kitty_unput()) when what it
 * belongs to moves or goes. Batched (written after the frame's text, so
 * safe from a plain render()); only once CTUI_GFX_KITTY was negotiated.
 * No-op (logs E_WRN) if stdout isn't a real terminal or the arguments
 * are unusable. */
/* a placement id's flag: the placement is in the spill row of the scroll
 * layer just above the row it's at (screen.h), drawn up with that layer
 * and clipped to it -- a placement on that row without it is the row's
 * own, whatever layer ends above. Only puts drawn into a spill
 * (CTUI_WIDGET.layer_spill) carry it, only where layers are drawn */
#define CTUI_GFX_PUT_SPILL 0x80000000u
void ctui_gfx_kitty_put(unsigned int image_id, unsigned int placement_id,
                        int row, int col, int cols, int rows, int z);

/* ctui_gfx_kitty_put() of the image's pixel rect sx, sy, sw x sh alone (its
 * source rectangle: kitty's x y w h), scaled into cols x rows cells as
 * put() scales the whole image -- a strip of a wide image shown where it's
 * cut off, the rest never drawn. 0 once placed, -1 where nothing crops
 * (ctui_gfx_kitty_put_src_ok(): nothing placed) or the arguments are
 * unusable (sw, sh < 1, or the rect past 0) */
int ctui_gfx_kitty_put_src(unsigned int image_id, unsigned int placement_id,
                           int row, int col, int cols, int rows, int z, int sx,
                           int sy, int sw, int sh);
/* 1 when ctui_gfx_kitty_put_src() crops: kitty itself (CTUI_GFX_KITTY
 * negotiated), or a sink that does (a link: once its host offered it) */
int ctui_gfx_kitty_put_src_ok(void);

/* takes placement placement_id of image_id away (the image stays) */
void ctui_gfx_kitty_unput(unsigned int image_id, unsigned int placement_id);

/* kitty draws images below this z-index under cells with a non-default
 * background (its INT32_MIN / 2) */
#define CTUI_GFX_KITTY_Z_UNDER_BG (-1073741824)

/* issues the one real write() for every Kitty escape batched this frame
 * by ctui_gfx_kitty_display()/ctui_gfx_kitty_delete() (kitty_batch_append(),
 * core/gfx.c), then resets the batch for the next frame. Collapses what
 * used to be N widgets x M chunks x 3 write()s into a single write() per
 * frame -- the syscall-count overhead GFX_DESIGN.md's Phase 5 profiling
 * numbers point at. Does not shrink the worst-case stall if the terminal
 * genuinely can't drain the bytes fast enough -- the same total byte
 * count still blocks on this one call, just consolidated instead of
 * scattered (see GFX_DESIGN.md's Phase 5a "what this fixes vs. doesn't").
 * No-op if nothing was batched this frame. Called by
 * ctui_widget_flush_gfx() (core/widget.c), right after its own loop over
 * gfx_pending[] -- the one place already guaranteed to run once per frame
 * after ctui_screen_flush(), for the same pixels-after-text-flush
 * ordering reason documented on ctui_widget_flush_gfx() itself. Not
 * expected to be called directly by app/widget code. */
void ctui_gfx_kitty_flush(void);

/* Phase 6: one-shot startup probe for Kitty's t=s (shared-memory)
 * transmission medium -- see GFX_DESIGN.md's Phase 6 and the doc comment
 * on this function's definition (core/gfx.c) for the full mechanism and
 * fallback behavior. Called by ctui_init() (core/term.c) once
 * CTUI_GFX_KITTY has been negotiated; every subsequent
 * ctui_gfx_kitty_display() call in the process transparently uses
 * whichever transport this determined is supported. Not expected to be
 * called directly by app/widget code, same convention as
 * ctui_gfx_kitty_flush(). */
void ctui_gfx_kitty_probe_shm(void);

/* Phase 6: unlinks any t=s shared-memory segment still outstanding (and
 * the buffers of every CTUI_GFX_KITTY_IMAGE not freed yet) --
 * i.e. one the terminal accepted the name of but never read (and
 * therefore never unlinked itself, as the spec makes it responsible for
 * doing). Called by ctui_shutdown() (core/term.c); a no-op on every
 * non-Kitty tier and whenever the terminal has been keeping up, which is
 * the overwhelmingly common case. See the doc comment on this function's
 * definition (core/gfx.c) for why the leak is worth bounding at all. Not
 * expected to be called directly by app/widget code, same convention as
 * ctui_gfx_kitty_flush(). */
void ctui_gfx_kitty_shm_reap(void);

/* opts the Kitty transport in (default) or out of Phase 5b's `o=z`
 * payload compression (ctui_deflate_compress(), core/deflate.h). This is
 * a runtime toggle, not a negotiated CTUI_GFX_MODE bit: the risk it
 * guards against is a bug in ctui's own new DEFLATE encoder, not a
 * terminal that can't handle o=z (that's spec-mandated for any real
 * Kitty-protocol terminal, so there's no capability to detect). Affects
 * every subsequent ctui_gfx_kitty_display() call process-wide; there's no
 * per-widget override. */
void ctui_gfx_kitty_set_compression(int enabled);

#endif
