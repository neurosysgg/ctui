# ctui — progress notes

A lean & mean widget-based C TUI library. Long-term goal: a personalized
shell to eventually replace plasmashell.

## Status

First substantial C project. Core building blocks exist and work
end-to-end (see `demo.c`) — a 3-area (header/main/footer) layout with a
bordered, centered title; a keyboard-navigable menu whose items are
independently toggleable; a status line that updates itself by
listening for the menu's value-changed event; and a debug-info panel
that splits into view under the menu when its item is toggled on, and
closes again when toggled off. All three areas reflow correctly on
terminal resize.

## Architecture

- **Rendering**: full redraw per frame, diffed against a shadow buffer
  (`CTUI_SCREEN.buffer` vs `.cells`) so unchanged cells are skipped on
  flush. Cursor-movement/color escapes are only emitted when they
  actually change. Widgets draw into a `CTUI_COMPOSITOR` (one shared
  backing buffer, sliced per-widget by `ctui_widget_init()`).
  `ctui_app_render()` clears the whole compositor (`ctui_compositor_clear()`)
  before any widget draws, then blits it onto the screen once per frame
  after every widget has drawn — the clear matters because a cell a
  widget drew to last frame but doesn't touch this frame (it moved,
  shrank, or got hidden) would otherwise keep showing stale content
  forever, since nothing else ever writes there again. True run-length
  diffing (skipping ahead over runs of unchanged cells) is still not
  implemented, but the groundwork is there.
- **Widgets**: `x, y, w, h`, `widget_data`, a required `render()`, and
  an optional `layout()` that recomputes `x/y/w/h` from the
  compositor's current `rows`/`cols`. `layout()` is re-run by
  `ctui_widget_init()` — both at startup and on every resize — so
  "cols/2"-style dynamic geometry stays correct without any
  special-casing. No per-widget `on_event` anymore (see Events).
- **Groups** (`CTUI_GROUP`): an array of widgets that share a single
  compositor slice (bound once, from the first member's `(x,y)`) and
  draw into it in registration order — cheap layering (borders under
  content, etc.) without a real z-order/painter's-algorithm system.
- **Splits** (`CTUI_SPLIT`): a sub-compositor utility, not a themed
  widget (same category as `CTUI_GROUP`, lives in the core). Given a
  mode (`CTUI_SPLIT_V` stacks children top-to-bottom dividing height;
  `CTUI_SPLIT_H` arranges them left-to-right dividing width) and an
  array of children, `ctui_split_layout()` divides self's *current*
  `x/y/w/h` evenly across the first `count` children and rebinds each
  one via `ctui_widget_init()` against the same real compositor self
  is bound to — no virtual sub-buffer needed. Division is even-only for
  now (no per-child weights/ratios). `count` can change at runtime
  (e.g. from an event handler); the split caches its `comp` pointer on
  every layout call specifically so such code can call
  `ctui_split_layout(self, split->comp)` immediately, rather than
  waiting for the next resize to reveal/hide a pane.
- **Events**: a central registry, closer to `addEventListener` than the
  original "every widget sees every event" model. `ctui_event_register
  (source, type, widget, handler)` registers interest in one
  `(source, type)` pair; `ctui_handle_event(ev)` walks the registry and
  fires every matching handler. `source` is a plain string convention
  (`"input"` for keypresses, `"terminal"` for resizes, or whatever a
  widget chooses when emitting its own event, e.g. `"menu"`) — not tied
  to widget identity, so two instances of the same widget kind can't be
  told apart by source alone *under `CTUI_EVENT_SCOPE_GLOBAL`* — see
  `CTUI_EVENT_SCOPE_BUBBLE` below for the opt-in fix. A widget emits its
  own event by calling `ctui_handle_event()` again from inside a handler
  (see `ctui_menu_handle_keypress()`). The registry itself is a
  realloc-grown array with linear-scan matching, not a real hash map —
  plenty fast at this scale, and the public API (register-by-key /
  dispatch-by-key) would look identical either way.
- **Event bubbling (`CTUI_EVENT_SCOPE_BUBBLE`)**: opt-in per event,
  `CTUI_EVENT_SCOPE_GLOBAL` stays the default and is unchanged. Every
  `CTUI_WIDGET` now carries `parent` (set by `ctui_split_layout()` for
  each active child, and by `ctui_group_init()` from `CTUI_GROUP.parent`
  — see `EVENT_DESIGN.md`'s Resolved open question 1, since a group has
  no natural "self" widget to derive this from the way a split does) and
  `is_active_child` (set only by `ctui_split_layout()`; `NULL` on a
  group parent, since `CTUI_GROUP` has no active/inactive subset at
  all — every member's always active). An emitter that wants
  disambiguated, instance-scoped delivery sets `CTUI_EVENT.origin =
  self` and `.scope = CTUI_EVENT_SCOPE_BUBBLE`; `ctui_handle_event()`
  then walks `origin`, then `origin->parent`, etc., running only
  handlers registered against each widget actually on that chain.
  `origin`'s own handlers always fire; `is_active_child` only gates
  whether the walk is allowed to continue past a step to that step's
  parent — pruning a still-registered handler on a widget that's no
  longer one of its split's active children, with no per-app "is this
  currently visible" check needed. `list.c`/`menu.c`/`navbar.c`/
  `grid.c`'s own `CTUI_VALUE_CHANGED_EVENT` emit sites all set `.origin
  = self` now (still `.scope = GLOBAL` there — bubbling is per-app,
  opt-in at the registration end, not forced by the emit site). See
  `EVENT_DESIGN.md` for the full design and `tests/event_test.c`'s
  `test_bubble()` for the sibling-isolation / ancestor-reach /
  active-pruning behavior verified end to end.
- **Resize**: `SIGWINCH` sets a flag (signal-safe: just a
  `sig_atomic_t`), picked up by `ctui_input_loop()` — which relies on
  the interrupted blocking `read()` returning `EINTR` to notice
  promptly rather than waiting for the next keypress — and turned into
  a `CTUI_RESIZE_EVENT`. `ctui_app_resize()` reallocates the compositor
  and screen in place, force-clears the real terminal (a shrink could
  otherwise leave stale content outside the new bounds), re-runs
  `ctui_widget_init()` (and so every widget's `layout()`) for every
  widget, then dispatches the resize event through the registry.
- **Ticking**: `ctui_input_loop()` takes an optional `tick_ms`; when
  `> 0` it waits on stdin via `select()` with that timeout (instead of a
  plain blocking `read()`) and, on timeout with nothing pending, emits a
  `CTUI_TICK_EVENT` (source `"timer"`, no payload) rather than reading.
  `EINTR` from a real `SIGWINCH` during the wait still falls through to
  the resize check first, so a resize during a tick wait is never
  mistaken for a tick. `ctui_app_run()` threads `tick_ms` straight
  through; `<= 0` is the original blocking-on-input-only behavior, so
  every existing caller is unaffected by just passing `0`. No special
  casing needed in the run loop itself — `CTUI_TICK_EVENT` isn't
  `RESIZE` or `ESC`, so it already falls through to the generic
  `ctui_handle_event()` → re-render-if-changed path. Added to drive the
  `examples_apps/clock` app.
- **Timers** (`src/core/timer.c`/`timer.h`, new subsystem): a second,
  independent ticking mechanism alongside `CTUI_TICK_EVENT` above, for
  widgets that each want their *own* period instead of sharing the
  app's one `tick_ms`. `ctui_timer_register(duration_ms, widget,
  handler)` registers a standalone timer with its own private
  countdown. `ctui_timer_register_synchronized(duration_ms, widget,
  handler)` instead buckets every registration sharing the same
  `duration_ms` into one `CTUI_TIMER_GROUP` with a single shared
  deadline, so e.g. three widgets all registered at 300ms fire in the
  same `ctui_timer_tick()` call, frame after frame, rather than three
  independently-scheduled 300ms timers that would eventually drift
  apart. Both public functions share a `make_timer()` helper for the
  actual `CTUI_TIMER` allocation/fill (`group` is `NULL` for an
  independent timer, or the shared group being joined otherwise) —
  they differ only in which array the new timer gets appended to and
  whether that array is a group's `members` or the flat independent
  list. Both registries are file-static in `timer.c` (not stored on
  `CTUI_APP`, unlike the event handler registry) — simpler, and there's
  only ever one live app per process anyway; `ctui_timer_reset()`
  clears them, called by both `ctui_app_init()` (fresh slate) and
  `ctui_app_free()` (teardown). `ctui_app_run()` calls
  `ctui_timer_tick()` once per loop iteration and folds its return into
  the same changed-so-render check `ctui_handle_event()` already
  feeds — so a timer's real firing resolution is bounded by whatever
  `tick_ms` the app's `ctui_app_run()` call was given, same limitation
  `CTUI_TICK_EVENT` already has. A fired timer dispatches a
  `CTUI_TIMER_EVENT` (source `"timer"`, no payload) directly to its own
  `(widget, handler)` pair — not through `ctui_handle_event()`'s
  registry, since the whole point is the timer subsystem already knows
  exactly who to call. `src/widgets/periodic.c`/`periodic.h` is timer
  glue and nothing else: `ctui_periodic_register(widget, duration_ms,
  synchronized, handler)` wraps `ctui_timer_register()`/
  `ctui_timer_register_synchronized()` so a caller never touches
  `core/timer.h` directly, just this one widget-level call — it holds
  no `widget_data` or render of its own, `handler` is the caller's.
  `CTUI_FLICKER` (`examples_apps/flicker/widgets/flicker.c`/`flicker.h`)
  is the actual content built on top: a hashed random char-or-blank
  fill, reseeded on every timer fire it's wired to via
  `ctui_periodic_register()`. Keeping these separate (rather than one
  widget owning both the render and its own registration, an earlier
  pass at this got called out for) means `periodic.c` stays reusable
  by any future self-scheduling widget, not just this one. Only
  `periodic.c`/`periodic.h` went straight into `src/widgets/` — a
  deliberate exception to the usual second-app-needs-it promotion bar
  (see `CLAUDE.md`), since `ctui_periodic_register()` reads as
  generically reusable timer glue on its own; `CTUI_FLICKER` itself is
  the specific, unproven-generic content, so it stays staged
  app-local like any other new widget until a second app actually
  wants a hashed-fill effect. Demonstrated by the `examples_apps/
  flicker` app: six `CTUI_FLICKER` panes, three synchronized at
  300ms, two more at 600ms, and one independent widget at 450ms that
  visibly drifts in and out of phase with both groups. See
  `tests/timer_test.c` for real
  wall-clock (`nanosleep`-driven) proof that a synchronized pair fires
  together while an independent timer fires on its own schedule.
- **`examples_apps/`**: real, runnable ctui apps now live here, one
  subfolder per app (`main.c` + an optional local `widgets/`), moved out
  of `src/` so `src/` stays core-engine-and-stdlib-only. `demo` moved in
  unchanged (`src/demo.c` → `examples_apps/demo/main.c`); `clock` and
  `file_browser` are new. Each app's local `widgets/` is a staging area:
  an app-local widget is built exactly like a real one (same naming,
  same `[CTUI:...]` log tags) but only promotes to `src/widgets/` once a
  *second* app needs it — nothing promoted speculatively. The `-Isrc`
  build (replacing the previously-unused `-Iinclude`) makes
  `#include "widgets/foo.h"` resolve to an app's own local copy first,
  falling back to the real stdlib only if there isn't one, so a
  promotion is just `git mv` + deleting the local copy.
- **Terminal I/O**: raw ANSI/terminfo escapes, termios raw mode,
  alternate screen buffer, `SIGWINCH` handling. The Kitty *graphics*
  protocol (pixel images, `CTUI_GFX_KITTY`) landed -- see the changelog
  entry below and `GFX_DESIGN.md`'s Phase 4. Kitty's separate *keyboard*
  protocol (richer key-event reporting) is still a possible future
  upgrade, not a near-term priority.
- **Testing**: `ctui_init()` was split so its logger setup is now its
  own public function, `ctui_log_init()` — `ctui_init()` still calls it
  as the first step, but headless callers (namely `tools/ctui_test.h`)
  can now get a working `ctui_logf()` without a real tty, since the
  rest of `ctui_init()` (`tcgetattr`/`tcsetattr` raw mode) would
  otherwise fail outside one. `tools/ctui_test.h` and `tests/*.c` (run
  via `make test`) exercise widget/event/layout logic directly —
  inject a key or resize through the real `ctui_handle_event()`/
  `ctui_app_resize()` paths, assert against `screen->cells` — with no
  pty or subprocess involved. `tools/pty_harness.py` still covers what
  that can't reach: raw-mode byte/ESC-sequence decoding in
  `ctui_input_loop()`, real `SIGWINCH` delivery, and the literal ANSI
  bytes `ctui_screen_flush()` emits. See `CLAUDE.md`'s Testing approach
  for when to reach for which. `make coverage` (`tools/coverage.sh`,
  plain `gcov`) reports current line coverage per `src/core/*.c` file
  — see the changelog entry below for the current numbers and which
  gaps are structural (pty-only) vs. actually missing tests.
- **Text is UTF-8, cells are codepoints** (`core/utf8.c`).
  `CTUI_CELL.ch` is a `uint32_t` codepoint; a width-2 glyph occupies
  its cell plus a `CTUI_CELL_CONT` marker cell to its right, and
  `ctui_cell_set_ch()` is the one place that keeps lead/CONT pairs
  consistent when something overwrites half of one. Widths come from
  `core/utf8_props.h`, generated from the Unicode data with kitty's
  rules (`tools/gen_utf8_props.py`, `--check` for drift) and compared
  with a running kitty (`tools/check_widths.py`, dev-time) -- libc
  `wcwidth()` disagreed with kitty on ~57k codepoints (see Fixed).
  Strings are laid out by grapheme cluster (`ctui_utf8_cluster()`, UAX
  #29 as kitty applies it): a multi-codepoint cluster is one cell whose
  `ch` is an interned `CTUI_CELL_CLUSTER`. `ctui_screen_flush()`
  encodes UTF-8, skips CONT cells, tracks the cursor by glyph width,
  and never emits a raw control byte or noncharacter (U+FFFD instead).
- **One `select()` for everything** (`core/input.c`, `core/io.c`).
  `ctui_input_loop()` waits on stdin, every `ctui_io_watch()`ed fd, the
  next timer deadline (`ctui_timer_ms_until_due()`) and the tick
  deadline together, returning whichever fires first as a single
  event. fd watches and timers dispatch straight to their own handler;
  keys/mouse/ticks go through the registry. This is what lets a widget
  own a DBus connection or a socket without threads, and timers no
  longer depend on `tick_ms` to fire. The tick deadline is only reset
  by real input, so "tick after tick_ms without input" still holds
  however often other sources wake the loop.
- **Input decoding** handles full CSI sequences (params, modifiers,
  `~` keys), SS3, alt+key, UTF-8 keypresses and SGR mouse reports
  (opt-in via `ctui_mouse_enable()`), and focus reports (`CSI I`/`CSI O`
  -> `CTUI_FOCUS_EVENT`, opt-in via `ctui_focus_enable()`), and kitty
  keyboard protocol reports (`CSI code;mods u`, opt-in via
  `ctui_kitty_keys_enable()`). Unknown sequences are consumed whole and
  resolve to `CTUI_KEY_NONE`.

## Fixed / addressed

- [x] **Fine scroll: `CTUI_MOUSE_SCROLL`, `ctui_mouse_scroll_fine()`**
  (2026-12-04, ctui-wm's notes/mouse.md s1: a hi-res wheel's eighths and
  a touchpad's run were rounded into whole clicks in `wl.c`, so nothing
  could move by less than a click). `CTUI_MOUSE_EVENT_DATA` grew
  `scroll_x/scroll_y` (120ths of a click, `CTUI_SCROLL_CLICK`, + =
  down/right) and the action `CTUI_MOUSE_SCROLL`, sent only to an app
  that asked with `ctui_mouse_scroll_fine()` -- every other one keeps
  whole-click `SCROLL_UP/DOWN`. src/wl binds wl_seat up to 8 for a
  wheel's `axis_value120`, gathers a pointer frame's axis amounts and
  sends one `CTUI_MOUSE_SCROLL` at its end (value120 from a wheel, a
  touchpad's axis at 12 a unit -- a click is 10 there); without fine
  scroll the old path is untouched. The link: the host offers it after
  HELLO and each RESET (`CTUI_LINK_SCROLL_CAN`, host -> app; an older app
  logs the type and goes on), an app that wants it answers
  `CTUI_LINK_SCROLL_WANT` (only to a host that offered, so an older host
  never sees it), and `ctui_link_host_event()` turns a `CTUI_MOUSE_SCROLL`
  into whole clicks for every app that didn't ask
  (`ctui_scroll_clicks()`: the rest kept, dropped on a turn). An EVENT
  from an older host is shorter: the app takes it from
  `CTUI_LINK_EVENT_MIN` on, the new fields zero; an older app reads only
  the prefix of a newer host's. No link version bump: both ways still
  work. The sink pattern (`ctui_mouse_scroll_fine_set_sink()`) tells the
  link when an app asks after its HELLO. tests: event_test (the clicks'
  arithmetic), link_test (half clicks, clicks both ways, asked for, an
  older host's event), present_test (a virtual pointer in the headless
  sway: a wheel's click as SCROLL_DOWN, then as 120, a touchpad's 1.25
  as 15).
- [x] **The widgets take fine scroll: `ctui_scroll_lines()`** (2026-12-05,
  ctui-wm's notes/mouse.md s2). `ctui_scroll_lines(&acc, m, per_click)`
  gives a mouse event's vertical steps: `SCROLL_UP/DOWN` -/+per_click, a
  `CTUI_MOUSE_SCROLL` its scroll_y's share (one step per 120/per_click, the
  rest kept as `ctui_scroll_clicks()` keeps it), anything else 0. The
  table and textview move a row per 40 (3 a click, as before), the form
  (focus, a dropped list) and tabs a step per click; each keeps its rest
  in a new `scroll_acc` field; the popmenu ignores fine scroll as it
  ignores the wheel. So an app that asks for fine scroll loses nothing in
  these. tests: event_test (lines per 40, a terminal's click, a press),
  table_test (a fine scroll up of 40: a row), textview_test (30 + 30: a
  row).
- [x] **Scroll layers: a rect drawn up and left by pixels** (2026-12-05,
  ctui-wm's notes/mouse.md s3: a cell grid moves by whole rows, our own
  renderer needn't). `ctui_screen_layer(s, i, row, col, rows, cols)` makes
  slot i (`CTUI_LAYERS` 8) a scroll layer, `ctui_screen_layer_offset()`
  draws its content dx, dy pixels up and left (held below a cell,
  `ctui_cell_px()`), `ctui_screen_layer_cell()` is its content's cell
  (r, c): the screen's own in the rect, a *spill* on its row below
  (cols + 1, the corner last) and column right -- what comes into view as
  it moves. The spills live in the screen's cells after its grid
  (`ctui_screen_ncells()`, `CTUI_SPILL()`), so the sink's diff, the link's
  shared grid and the card's cell buffer all just grew. A terminal flush
  ignores layers, spills and offsets (whole rows, nothing lost); a sink
  gets a frame when only a layer moved. src/vk/: the layer table rides in
  the cell buffer after the spills (a cell's 4 words a layer: no new
  binding), `cells.comp` maps a pixel in a rect through its offset into
  the grid or the spill, a push constant counts the layers; a changed
  layer repaints its old and new rects, a cell in an offset layer marks
  the row above and the column left too. The link: the host offers
  `CTUI_LINK_LAYER_CAN` with SCROLL_CAN, makes its grids with the spills
  (an app maps them only when the memfd holds them: an older host's
  doesn't), and an app that was offered sends `CTUI_LINK_LAYERS` before
  the FRAME it goes with (taken with it), the spills' runs as rows past
  the grid's last; an offset alone is a frame of one empty run. Grids are
  held to rows + cols < `CTUI_LINK_SIDES_MAX` so a spill's run fits its
  u16s. Measured with the new `make vkbench` on an RTX 3070 Ti: a
  full-screen layer gliding a pixel a frame costs the card 0.16 ms a
  frame at 2560x1440 (0.15 ms with no layer, every tile painted) and
  0.34 ms at 3840x2160, the CPU 0.06-0.08 ms (median; 0.11-0.13 ms p95,
  the row-crossing frames) against 0.43-0.49 ms for a whole-row scroll
  every frame -- so no "rows moved" copy on the card: re-sending the cells
  once a row is cheap. Pixel placements don't move with a layer yet
  (placeholder cells do). tests: screen_test (a terminal writes nothing
  for them, a resize drops them, an offset alone a sink frame),
  vk_test (offsets up and left against the reference, the spill's row
  in the rect's bottom pixels, only the rect's tiles, a changed cell
  and spill cell, dropped, an offset past a cell held), link_test (a
  layer, spill and offset reach the host; an offset alone; dropped;
  layers and spill runs out of bounds refused).
- [x] **Lists glide: the table and the textview on layers, every app
  for free** (2026-12-05, ctui-wm's notes/mouse.md s5: "just works" in
  the apps, not one implementation each). Four pieces, no app changes:
  (1) the compositor holds layers as the screen does --
  `ctui_compositor_layer()` (the next free slot; -1 when the screen
  draws none: `comp->layers`, set by `ctui_app_render()` from the sink's
  new optional `layers` slot, which vk's and the link's -- once the host
  offered LAYER_CAN -- answer 1), `_layer_offset()`, `_layer_cell()`;
  its cells grew the spills, `ctui_compositor_blit()` hands grid, spills
  and layers on in one go (a frame without them drops the screen's).
  `ctui_widget_layer(self, comp, row, rows, cols, &spill)` declares one
  over a widget's rows and makes `spill` a one-row widget over the row
  below them, drawn into the spill with the usual calls (writes may reach
  one past the grid's last row there; `CTUI_WIDGET.layer_spill`, before
  `is_active_child`). (2) `ctui_timer_frame(ms)`: the next
  `ctui_timer_tick()` from then reports a change, so `ctui_app_run()`
  draws once more -- a render can animate itself. (3) `core/glide.h`:
  `ctui_glide_follow(g, row, ch, far, &row, &dy)`, a drawn position easing
  after a logical row (exponential, `CTUI_GLIDE_TAU_MS` 25: three rows
  ~95 % there in 75 ms; a jump past `far` rows lands at once; asks for a
  frame while it moves), `ctui_glide_ease()` the bare step (ctui-term's
  history uses it). (4) `CTUI_TABLE` and `CTUI_TEXTVIEW` keep `scroll` /
  `top` as ever (jumped to at once: the apps that read them unchanged)
  and draw from the eased position on a layer while it moves -- the row
  coming in drawn into the spill, the scrollbar and header outside the
  layer; new rows (`count` changed) or a reflow land at once. So
  whatever moves a view by a page or less glides: keys, the wheel, the
  scrollbar. Over a terminal nothing changes (no layer, no glide). And
  vk moves pixel placements with the layer their cell is in (the look's
  selection and hover bars), clipped to its rect: a placement is 12
  words now (a clip rect), the shader's origin signed. One on the row
  below a layer is that row's own unless its id carries
  `CTUI_GFX_PUT_SPILL`, which drawn.c's under-placements get from a spill
  widget -- else a status bar's button under a list would vanish during
  a glide. tests: compositor_test (none without layers; slots; the cell
  map; blit hands them on and drops them; a widget's spill row, at the
  grid's bottom too), timer_test (a frame asked for: one tick's change;
  the ease on a fixed clock: starts, 63 % in 25 ms, settles, upward,
  past `far`, no pixels, reset), table_test (a layer under the header
  with the next row in its spill, pixels up, settled to none, a jump
  past a page, a terminal), vk_test (placements 7 px up with their
  layer, clipped at its top, a spill one in its bottom pixels, the row
  below's own left alone).
- [x] **A terminal's tilt: SGR 66/67 as a sideways fine scroll**
  (2026-12-05, for ctui-daw's tilt in kitty). input.c dropped the
  horizontal wheel's reports; an app that asked for fine scroll now gets
  them as a `CTUI_MOUSE_SCROLL` of -/+120 in `scroll_x` (mods kept),
  everyone else nothing, as before. tests: input_test (66 ignored, then
  asked: 66 left, 67 + shift right, 64 still a whole click up).
- [x] **The pointer's frames capped: `CTUI_APP_FRAME_MS`** (2026-12-05,
  ctui-daw on a G502's free-spinning wheel at 1 kHz). The loop drew a
  frame for every event that changed something: a hi-res wheel or a
  touchpad at the mouse's report rate drew hundreds a second, the
  presenter dropping most of them, the app's main thread saturated and
  input queueing behind it. Motion and scrolling within 7 ms of the last
  frame now ask for the next one (`ctui_timer_frame()`) instead; keys,
  clicks, I/O and timers draw at once as before -- the harness reads a
  key's or a click's frame as soon as it's answered (an all-event cap
  failed harness_test). ctui-daw measured it in its own notes.
- [x] **The painter culls placements a tile** (2026-12-05, ctui-daw's lanes
  as ~700 tiles at 4K: the card at 116 W scrolling). Each pixel tested
  every placement in turn, 12 words read a test: 8.3 M pixels times the
  placements at every repaint. A workgroup (a 16 x 16 tile) now tests them
  once with its 256 threads into a shared bitmask (128 words: 4096
  placements, past that every pixel tests all as before) and each pixel
  walks the set bits in order, the z order kept, so the pixels are the
  same (vk_test's reference unchanged). Measured on the same scroll: 116 W
  -> 39 W, the idle desktop's 35 W.
- [x] **A put cropped: `ctui_gfx_kitty_put_src()`** (2026-12-05, ctui-daw's
  Arrangement as tiles: strips of a lane moved by puts, cut off at the
  timeline's edges). A placement of the image's pixel rect sx, sy, sw x sh
  alone, scaled into its cells as a put scales the whole; -1 where nothing
  crops (`ctui_gfx_kitty_put_src_ok()`). kitty: its own `x y w h` on
  `a=p`. The sink's two new optional slots, `put_src` and `put_src_ok`.
  src/vk/: a placement keeps the rect and the record's writer draws the
  whole image around it at that scale, clipped to the cells (and the
  layer's clip): no shader change. The link: no new message -- the put's
  `x y w h` carry it, sent only to a host that offered
  `CTUI_LINK_CROP_CAN` (after HELLO and every RESET, when its gfx sink
  crops), kept for replay as any put; the host hands a put with a rect to
  `put_src`. A commit of 0 x 0 cells now holds the image without placing
  it (kitty's a=t; the card drops its placement 0), so a tile is shown by
  its cropped put alone. tests: kitty_protocol_test (the escape, the bad rects),
  vk_test (half an image in its cells unscaled, nothing either side; a
  quarter scaled into them), link_test (no CROP_CAN: refused, nothing
  sent; with it: put_src at the host, a plain put still put).

- [x] **kitty's feature query: `CTUI_KITTY_GFX.e`** (2026-12-03, kitty
  0.51.1's "kitty as the spec" pass). kitty 0.50 added the graphics key
  `e`: `a=q,i=N,e=ACTION,...` asks whether an action and the other keys
  given are supported, and the reply echoes `e` and each supported key
  (`a=q,i=31,e=T,U=1,C=1` -> `i=31,e=T,C=1,U=1;OK`: Unicode
  placeholders and `C=1` both there). The key is any letter (kitty's
  parser takes `string.ascii_letters` so an unknown action still gets a
  reply, one without `e`). The builder writes it after `o`; the check
  lets a feature query through without image keys or payload (kitty
  answers it before looking at them), still wanting the id and a letter.
  tools/check_kitty_protocol.py reads the new `flag(string.X)` form of
  kitty's keymap (it crashed on it) and sends five feature queries to
  kitty's parser: all 526 commands agree with 0.51.1. tests/kitty_cmd_test.c:
  the bytes, a non-letter refused, the id still needed. Nothing sends one
  yet; widths, clusters and the Unicode data (17.0.0) agree with 0.51.1
  unchanged.

- [x] **The log rotates: `ctui_log_set_max_size()`, `CTUI_LOG_MAX`**
  (2026-11-25, after ctui-mus's log at `E_INF` reached 254 MB in a few
  weeks -- ctui logs every timer, render pass and flush at that level,
  ~50 lines per 20 ms tick -- and the suites' own `ctui.log` 69 MB). Past
  the cap (8 MB by default) `PATH` moves to `PATH.1`, replacing an older
  one, and starts again with a line naming where the old lines went: at
  most ~16 MB per log. Checked at open and as lines are written; the
  logger counts what it writes on top of the size it last saw and only
  `fstat()`s once that reaches the cap, so the per-line cost is an add
  and a compare. The path is made absolute at open (a `chdir()` later
  still renames this file), and a log another process already rotated
  (same `PATH`, a different inode) is reopened, not renamed again. The
  environment's `CTUI_LOG_MAX` (`8M`, `512K`, bytes, `0` = none) wins
  over the app's cap, for a debugging run. A lock around each line: the
  count and a rotation's `fclose()` raced other threads' writes (ctui-wm's
  TSAN run found it in the web suites; stdio only locks one `fwrite()`).
  tests/log_test.c: the rotation, one generation, a big file rotating at
  open, another process's rotation, four threads through rotations, no
  cap, the variable and its syntax (clean under TSAN and ASan + UBSan).

- [x] **Anti-aliased lines and discs: `ctui_look_paint_polyline()`,
  `ctui_look_paint_disc()`** (2026-11-23,
  for ctui-daw's device views and the graph control). look/paint.h's
  first anti-aliased primitive: a line through n points (px, a pixel's
  centre at its whole coordinates), any width, round ends and joins,
  each pixel blended by its distance from the line (a box filter's 1 px
  across the edge), "over" a clear pixel too; clipped to a
  `CTUI_LOOK_RECT` or the canvas. The whole line is one coverage mask
  (the most of any segment per pixel) blended once, so a join isn't
  counted twice. A level line on whole rows stays exactly its colour.
  The GRAPH control's line (`graph_line()`) draws through it, clipped to
  the well; its keys and `ctui_look_graph_at()` are unchanged. Tests: a
  level line sharp, between two rows half of each, a slanted one's
  edges in between, a line in pieces the same pixels as whole, 3 px
  thick clipped over clear pixels (5). `ctui_look_paint_disc()` beside
  it: a radius around a centre (the same px), hollow inside a second
  (0: whole) for a ring, blended the same way. Tests: whole inside, half
  on its edge, a ring hollow, clipped (3). The polyline's cost: each
  segment set up once (no division a pixel), a long slanted one scanned
  column by column over only the rows within reach (a short one its
  box), and only the rows each column reached blended -- the same
  pixels. The GRAPH's points in quarter px (2026-11-25): a sample
  between two rows lands between them, so a slow rise is a slope, not
  steps a row high; the key hashes the same quarters, so keys alike
  still paint alike. Tests: the line found near its rows (a level line
  between two lights both by halves).
- [x] **Colour emoji in the Vulkan painter** (2026-11-25, for
  ctui-wm's ctui-host). The glyph provider's hook is now
  `CTUI_VK_GLYPH_FN(ctx, const CTUI_VK_GLYPH_ASK *)`: the codepoints (one,
  or an emoji sequence whole: a ZWJ, VS16, keycap, skin tone, flag or
  tag in the cluster), cells, the cell's metrics, a coverage and an RGBA
  buffer; it answers `CTUI_VK_GLYPH_COV`, `_COLOR` or -1 (a sequence then
  falls to its first codepoint). A colour glyph is four atlas slots a
  cell of premultiplied 0xRRGGBBAA, its cell flagged `CTUI_VK_COLOR` (a
  CONT takes slot + 4); cells.comp composites it over the background
  (`over_pm()`), an underline or strike over it in the foreground, never
  tinted, dimmed or smeared. A width-2 glyph goes to the provider before
  the font. Sequences are keyed by their interned cluster index
  (`GKEY_CLUSTER`). Tests: vk_test's `test_color()` -- 👍🏽 asked whole
  in colour, its halves four slots apart, 🇩🇪 not had whole then its
  first codepoint's coverage, é never asked, the card's pixels the
  reference's (which mirrors `colour()` / `over_pm()`), half red over
  blue checked by value, nothing asked again once cached.
- [x] **10-bit words from the painter** (2026-11-14, for syNESthesia's
  10-bit swapchain: ctui-wm's notes/hdr.md h1). `ctui_vk_resize()`'s
  `bgra` flag is now `words`, `CTUI_VK_WORDS_*`: RGBA8 and BGRA8 (0 and
  1, so every caller passing the flag is unchanged) and RGB10A2 /
  BGR10A2, the layouts of `VK_FORMAT_A2B10G10R10` / `A2R10G10B10_UNORM_PACK32`
  (R or B in the low bits). The cells' colours stay 8 bits: each channel
  goes out as `v * 1023 / 255` rounded, alpha in two bits, so an app
  that copies the surface into a deeper swapchain beside a deeper
  picture of its own can. Other values are refused. The direct path
  (storage images) already wrote any format. Tests: a picture painted
  as RGBA8, then again in each 10-bit layout, every pixel against the
  8-bit one converted; out-of-range words refused (5).
- [x] **An app drawn by a host: `link/hostwin.h`** (2026-11-13, promoted
  from ctui-wm's `src/app/hostwin`: ctui-daw, which links only ctui, is
  its second user -- kitty measured at 10-12.5 % of a core under it
  playing, ctui-wm's notes/kittyless.md "z8 step 3"). `ctui_hostwin_open()`
  asks ctui-host for an xdg window (one SOCK_SEQPACKET message, "window
  app/PID.N" and its title / app id / size lines, the link's other end
  beside it), `ctui_hostwin_term()` takes a ctui-term pane's link,
  `_adopt()` one someone else asked for; then attach, close, a title,
  OSCs, stepping aside for a program on the pane's pty. The message
  builds and sends here (no ctui-wm header); ctui-wm's base/hostmsg.c
  parses it and its hostwin_test holds the two together. Tests: the
  message, a forked fake host over a real link (grid, cell, title, its
  end), a pane's link refused, OSCs (16).
- [x] **Underline styles and colours in the cell** (2026-11-13, ctui-wm's
  call: for every app, and a terminal of its own -- ctui-term -- that
  shows what programs ask). `CTUI_CELL` grew from 16 to 20 bytes: the
  underline's style in `attr`'s three free bits (`CTUI_ATTR_UL()`,
  `CTUI_UL_SINGLE` 0 so a plain underline is unchanged; double, curly,
  dotted, dashed) and `ul_mode` + `ul_r/g/b`, its own colour, read as
  fg is. No padding (a static assert), so the byte compares stay right.
  The flush: `4:N` (re-sent when only the style changes), `58;5;N` /
  `58;2;R;G;B`, `59` back to the text's colour (also at a frame's first
  escape when the terminal may hold one), only where the terminal is
  known to draw them -- kitty's caps, ghostty, WezTerm, foot, alacritty,
  ctui-term (`ctui_term_set_ul_styles()` for tests) --, else plain `4`
  and nothing more (some would read 4:3 as underline then italic). The
  painter: a 4th word a cell (`CTUI_VK_CELL_WORDS` 4: the colour |
  `CTUI_VK_UL_OWN`), the five shapes by one integer rule in vk.c's
  `ctui_vk_underline()` and cells.comp alike (curly a triangle wave a
  cell wide, its height gh/14, joined pixel to pixel; dotted, dashed by
  the pixel across cells so patterns run on). The pty harness reads
  `4:N` (sub-parameters marked: 4:3 isn't 4;3), 58 and 59, prints styles
  as `U~` / `U=` / `U.` / `U-` and `_COLOUR`, and keeps 32 SGR
  parameters (16 cut a full one). The link's HELLO carries the cell's
  size: a host and its apps must be of this build together. Tests: the
  escapes both ways (screen_test), the harness round trip with every
  style and colour, vk_test's reference painting four styles (one in its
  own colour).
- [x] **OSC over a link** (2026-11-13, ctui-wm: ctui apps drawing a
  ctui-term pane over a link, whose drag and drop and clipboard copies
  are OSCs). `ctui_link_osc(l, code, text, n)` sends what the app would
  write to a terminal (`CTUI_LINK_OSC_OUT`, the host's
  `CTUI_LINK_HOST_SINKS.osc`), only once the host said `DND_CAN` -- which
  now also means "takes OSCs and skips unknown types", and goes before
  the grid, so an app starting has it before its first write;
  `ctui_link_host_osc()` answers (`CTUI_LINK_OSC_IN`), which the app's loop
  hands out as a `CTUI_OSC_EVENT` (its text in the link's own buffer, as
  the terminal's is static). link_test: both ways.
- [x] **Drag and drop: Wayland's, and over a link** (2026-11-13, ctui-wm:
  ctui-term speaking kitty's OSC 72 to its panes from ctui-host's
  surface). src/wl/dnd.c is wl_data_device on a connection:
  `ctui_wl_dnd_init(d, ops, ctx)` binds the manager from the globals
  wl.c leaves unbound (so a consumer that doesn't list dnd.c -- ctui-mus
  -- links as before; wl.c only keeps the left button's press serial
  and calls dnd.c's hooks through pointers). A drag over a surface comes
  as `CTUI_WL_DND_ENTER` / MOTION / LEAVE / DROP events (the offer's
  types space-separated, where in buffer pixels and cells as the
  pointer's), answered by `ctui_wl_dnd_accept()` (a type and an action,
  set_actions on v3), `ctui_wl_dnd_receive()` (a nonblocking pipe's read
  end) and `ctui_wl_dnd_finish()` (wl_data_offer.finish only when a type
  was taken and the compositor chose an action: else it's a protocol
  error, so the offer only goes); the leave after a drop keeps the offer
  until the finish. A drag of the app's own: `ctui_wl_dnd_start(wl,
  types, actions)` while the left button that went down on wl is held
  (-1 else), its events `CTUI_WL_DND_S_*` and the data asked for as an
  fd to write into (`ops->send`, nonblocking). The link carries the
  same both ways: `CTUI_LINK_DND` (kind, actions, action, cell, pixel,
  tag) plus its types, an fd beside it for the drop's data
  (`CTUI_LINK_DND_DATA`, RECEIVE's answer) or the drag's
  (`CTUI_LINK_DND_SEND`); `ctui_link_on_dnd()` / `ctui_link_dnd()` at
  the app's end, `CTUI_LINK_HOST_SINKS.dnd` / `ctui_link_host_dnd()` at
  the host's. The app sends only after the host said `CTUI_LINK_DND_CAN`
  (after its first grid and after a RESET's), since a host of an older
  build dropped the link over a type it didn't know; and the host's end
  now skips an unknown type (logged) instead. link_test: CAN, an enter's
  types, an accept, a drop's pipe handed over, the limits, a broken
  message; layer_test: sway's device bound, nothing without a button or
  a drop; clean under ASan + UBSan. A real drag (vptr in a headless sway)
  is checked from ctui-wm.
- [x] **A link's host losing it all: reset** (2026-11-13, ctui-wm:
  ctui-host re-exec'ing to a new build, a terminal zone kept while its
  monitor's unplugged). A host's end could only start with an app's
  HELLO, and the app assumed the host kept everything it had sent: its
  images, clusters, default colours, pointer, the cells of the last
  frame. Now `CTUI_LINK_RESET` (host to app) says the host lost it: the
  app sends its default colours and pointer again, replays its live
  images and forgets which clusters it told; an app's first frame after
  any GRID now carries every cell (the screen's sink re-set, so even an
  unchanged screen hands one). The app's end keeps a replay table of
  each live image's last defining call (display / commit / rgba /
  display_px / file, one per id; puts per placement; wipes), dropped by
  free / delete / unput -- pixels a copy, a commit's the PIX buffer's.
  The host's end: `ctui_link_host_adopt()` (a link whose HELLO came to
  the host before), `ctui_link_host_set_sinks()` (NULL: frames acked
  into nothing, images dropped) and `ctui_link_host_reset()` (then a
  grid). An older app ignores the message (logged). link_test: a host
  freed with its socket handed to an adopting one, the whole screen,
  clusters, images (not the deleted or unput), colours and pointer back;
  clean under ASan + UBSan. Also: the logger opens its file
  close-on-exec, so what an app starts (a terminal's shells, a host's
  next image) no longer inherits ctui.log.
- [x] **ctui-term counts as kitty for graphics** (2026-11-12, ctui-wm:
  ctui-top in ctui-term drew truecolour cells, not its pixel graphs).
  `ctui_gfx_detect_caps()` takes `TERM_PROGRAM=ctui-term` as kitty:
  ctui-wm's terminal keeps kitty's pictures in libghostty-vt and its
  host draws them (placements, placeholders, animation, every medium).
  tests/gfx_sink_test.c's test_detect.
- [x] **A super modifier** (2026-11-12, ctui-wm: ctui-term's zone keys,
  super+A / super+1-9 / super+ctrl+1-9, had no way to be told apart).
  `CTUI_MOD_SUPER` (1 << 3) in key and mouse events: a window's from
  xkb's Logo modifier (src/wl), a terminal's from bit 8 of kitty's CSI u
  and the modifier params (input.c masked them to 3 bits), `super+` in
  `ctui_key_parse()` and the nodes' key verbs. On the way the parser's
  shift+letter became its capital without the SHIFT bit ("shift+g":
  'G'), as every input path gives it -- "super+shift+g" could never
  match before. tests/input_test.c, tests/ui_test.c.
- [x] **Bold and italic faces in src/vk/** (2026-11-12, ctui-wm:
  ctui-term's bold looked smeared next to kitty's). `ctui_vk_set_face()`
  gives the painter a TrueType face for bold, italic or both (the
  caller's bytes, one copy for every `CTUI_VK`), drawn by the same
  rasterizer at the regular font's cell. The glyph cache keys a slot by
  its face too; a cell drawn from a bold face goes to the card without
  `CTUI_ATTR_BOLD`, so the shader's 1 px smear only applies where there
  is none, and a glyph the face lacks (the regular font's, the
  provider's) is smeared on the host instead. Bold italic falls back to
  bold, then italic; italic without a face stays upright. ctui-wm's
  ctui-host finds the faces of kitty.conf's family through fontconfig.
  tests/vk/vk_test.c's test_faces.
- [x] **ctrl+@ in a window, and a window's base keys** (2026-11-12,
  ctui-wm: ctui-term's ctrl+shift+alt+2, "layout stack", never arrived).
  xkbcommon's Control turns shift+2's '@' into NUL and gives it as no
  character, so `ctui_wl_key_event()` dropped the key. With ctrl held a
  key whose character Control emptied now takes the keysym's own: '@'
  .. '_' become their control byte (ctrl+@ a NUL, ctrl and shift in
  it), anything else keeps ctrl (ctrl+space ' '), as core/input.c
  decodes kitty's CSI u. And a window's keys carry `base` as kitty's
  do: the key's unshifted character in the keymap's first layout
  (`ctui_wl_key_base()`), so the NUL still says it was the 2 key.
- [x] **ctrl+shift+letter in a window** (2026-11-12, ctui-wm: ctui-term
  in a window, whose copy / paste / find are ctrl+shift chords).
  `ctui_wl_key_event()` dropped shift from every character, so
  ctrl+shift+C arrived as ctrl+C's control byte, the same event. A
  control byte typed with shift now keeps `CTUI_MOD_SHIFT`, as
  core/input.c already decodes kitty's CSI u for it.
- [x] **A window's palette** (2026-11-11, ctui-wm: ctui-top `-w`, its
  first app in a window of its own after ctui-mus). `CTUI_HOST` took the
  default colours (`ctui_host_set_default()`) but not the 16 that
  `CTUI_COLOR_*` index, so a window painted xterm's while the app in a
  kitty showed the theme's. `ctui_host_set_palette()` hands them to the
  window's painter (`ctui_vk_set_palette()`).
- [x] **Pointer shapes without a terminal; a seat's devices coming back**
  (2026-11-11, ctui-wm: hover cursors gone from its panel host's zones).
  `ctui_pointer_shape()` only ever wrote kitty's OSC 22, so an app drawn
  by a host (src/link/) or in src/vk/'s window lost its hand / I-beam /
  resize cursors. Now `ctui_pointer_set_sink()` takes them instead of the
  terminal; the link sets it and carries them (`CTUI_LINK_POINTER`, a
  CSS name checked by the host; `CTUI_LINK_VERSION` 2), the host's
  `CTUI_LINK_HOST_SINKS.pointer` gets them, and src/wl's
  `ctui_wl_pointer_shape()` maps the CSS names onto cursor-shape-v1 per
  surface (at once while the pointer's on it, else at its next enter).
  Found on the way, in a headless sway with a virtual pointer: src/wl
  asked for a `wl_pointer` / `wl_keyboard` when the seat gained one but
  never let it go when the seat lost it -- the compositor makes those
  inert, so after a mouse went and came back (a replug, a receiver
  asleep) the surfaces never heard of the pointer again (no enter, no
  clicks). They're released at the loss now (what they held going as a
  leave) and asked for again when the device is back. event_test (the
  sink), link_test (the message, five malformed ones refused); the
  shapes and the device's return checked end to end in ctui-wm's
  headless sway with `grim -c`.

- [x] **`look/png_read.c`: pictures past an icon's limits**
  (2026-11-11, ctui-wm's screenshot popup on its panel host, which
  decodes the capture itself). The reader refuses anything past 2048 x
  2048 px or a 16 MB file -- right for icon themes, but a 4K screen's
  capture is 8.3 M px. `ctui_look_png_load_max()` takes the caller's
  area and file limits (sides up to 16384); `ctui_look_png_load()` and
  `_decode()` keep the icon ones (png_test: a 2600 x 1700 picture
  refused by load(), read back by load_max() at its exact limits, a
  pixel or a byte past them refused). The read loop grows up to the
  file limit and a byte past it, not by doubling past it.

- [x] **`src/vk/`: see-through surfaces, the image arena shrinking**
  (2026-11-11, ctui-wm's layout editor and screenshot popup on its panel
  host, which kitty showed at `background_opacity`). The painter's
  pixels were all opaque. Now `ctui_vk_set_opacity()` gives the default
  background an alpha, as kitty's `background_opacity` does (only that
  background: a coloured cell, a glyph's ink and an opaque image stay
  opaque), and cells.comp carries alpha through its composite as
  premultiplied RGBA: the base premultiplied once, then the same
  integer sums as before for the colours (premultiplied "over" is the
  same formula) and `over_a()` for the alpha -- so at 255, the default,
  every pixel is what it was (vk_test's hashes unchanged). The CPU
  reference does the same; vk_test paints a half-clear and a clear
  surface (text, a red cell, an opaque and a half image), into the
  buffer and into RGBA / BGRA images. present.c asks for
  `COMPOSITE_ALPHA_PRE_MULTIPLIED` while the opacity is below 255 (nvidia
  offers it on Wayland), picked whenever a swapchain is due -- a host
  sets the opacity after making the presenter, and a first swapchain
  made opaque left sway culling what's under it -- and makes the
  swapchain again when it crosses 255 (`ctui_vk_win_see_through()`,
  present_test). The image arena only
  grew (made again at twice the live texels when full): after a 4K
  capture closed, ~66 MB of VRAM stayed held. `arena_place()` now makes
  it again smaller once the live images hold under a quarter of it
  (vk_test: 8 MB -> 1 MB after a 1024 x 1024 image goes).

- [x] **`src/vk/present.c`: the swapchain made at the first present**
  (2026-11-11, ctui-wm's popups on its panel host). `ctui_vk_win_new()`
  and `ctui_vk_win_resize()` made the swapchain before sizing the
  painter, so a host had the grid for its app only after the driver's
  slowest step (nvidia: 3-13 ms a swapchain, its second image's buffer
  alone ~11) -- and the app started drawing only then. Now `sizing()`
  reads the surface (capabilities, format, size, direct or not: cheap)
  and sizes the painter; `make()` creates the swapchain at the next
  `ctui_vk_win_present()` (also when stale, as before). The grid goes out
  ~5 ms after a popup's request instead of 10-20, the app draws while
  the driver works. A direct swapchain asks for `TRANSFER_DST` too where
  offered, so a view that fails falls back to the copy. present_test and
  vk_test unchanged and passing.
- [x] **`src/vk/`: painting straight into the swapchain's images**
  (2026-11-11, ctui-wm's panel host: VRAM). The painter wrote a storage
  buffer the size of the surface, copied into each image by the tiles
  it was behind on -- w x h x 4 bytes of VRAM a surface on top of its
  images (11 MB for a 2112 x 1310 panel). Now, where the device has
  `shaderStorageImageWriteWithoutFormat` and the surface offers
  `VK_IMAGE_USAGE_STORAGE_BIT` for a format with storage (nvidia: yes,
  BGRA8), `cells.comp` built with `-DDIRECT` (`cells_direct.spv.h`, a
  second glslc rule from the same source) `imageStore()`s into the image
  itself: `ctui_vk_set_direct()` (no surface buffer; any time, every tile
  again), `ctui_vk_set_images()` (the views, a descriptor set each),
  `ctui_vk_record_image()` (this frame's tiles plus the ones that image is
  behind on -- the same `behind` spans the copy regions came from --, all
  of them when fresh). The UNORM store's `c / 255` comes back as `c`, so
  the pixels are the buffer's to the bit, and the format's own order
  makes `bgra` moot there. `present.c` turns it on per swapchain (the
  feature enabled at device creation; `CTUI_VK_DIRECT=0` keeps the copy),
  a view an image, the acquire waited for at the compute stage. `vk.c`
  takes the direct shader only `__has_include` it: an app whose build
  makes `cells.spv.h` alone keeps the buffer. tests/vk/vk_test.c +8:
  an RGBA and a BGRA storage image painted fresh, then caught up on two
  titles' tiles (18 of 120), against the host reference to the pixel,
  and back onto the buffer; present_test presents through it (0
  validation warnings). ctui-wm's headless bench: VRAM 1 / 2 / 4 / 8 bars
  15 / 19 / 27 / 44 -> 14 / 17 / 24 / 37 MB, the big panel 47 -> 36; PSS
  and USS the same.
- [x] **`src/vk/` + `src/wl/`: presents paced by frame callbacks, a hidden
  surface never blocks; 2 swapchain images** (2026-11-11, ctui-wm's
  panel host live: a bar under a fullscreen video hung it). FIFO and an
  acquire with no timeout: a surface the compositor doesn't show gets no
  frame callbacks, so its queue never drained and the next present or
  acquire waited for good -- a clock ticking on it blocked the one
  thread serving every surface (the popups' first grids never came, the
  supervisor's connects backed up into its watchdog). `src/wl`:
  `ctui_wl_frame()` asks for a callback on the next commit,
  `ctui_wl_frame_waiting()` says it hasn't come, `ctui_wl_frame_cancel()`
  drops it (closing does too); `ctui_wl_dpy_flush()` / `ctui_wl_flush()`
  return 1 when one came in since (a present reads the connection: a
  loop presents again before it waits -- host.c's kick). A presenter
  asks for one before each `vkQueuePresentKHR` (dropped when the present
  failed: no commit, no answer) and holds its painter's changes (returns
  0) while it's out; the acquire waits 100 ms at most (held again,
  logged). Paced like that a third image only waits: the swapchain takes
  the driver's minimum, 2 at least (nvidia and lavapipe: 2; was 3) --
  an image of VRAM a surface. tests/vk/present_test.c +10: the existing
  presents spaced by callbacks (a change before the last frame's taken
  is held, the flush says when it's due), and test_hidden -- the suite's
  sway makes a "cover" window fullscreen over a bar (sway disables the
  top layer then): no callback, 8 more changes held in 2 ms, the
  cover gone and the callback comes, the changes presented. The old
  present.c hangs in it (timeout). ASan + UBSan clean.
- [x] **`src/vk/`: a cell as wide as kitty's at every scale**
  (2026-11-11, ctui-wm's notes/kittyless.md: its panel host at a 1.5
  output). `ctui_ttf_cell()` took the advance rounded up; kitty takes
  FreeType's hinted advance, rounded. 11 pt at 1.5 is a 22 px em, 13.2
  px an advance: kitty's cell 13 px, ours 14 -- a 3840 px bar 274
  columns instead of kitty's 295. Rounded now (the height still rounded
  up, which matches). Kitty's cells measured in a headless sway
  (TIOCGWINSZ): 9x20, 11x25, 13x30, 18x39 at 1, 1.25, 1.5, 2;
  tests/vk/vk_test.c +4 asserts them. Scale 1 and 2 unchanged (8.8 and
  17.6 round as they rounded up), so the first frame's hash too; ASan +
  UBSan clean; compat_mus.sh identical.
- [x] **`src/vk/`: a terminal's palette and padding** (2026-11-10,
  ctui-wm's panel host: its bars drew the 16 colours as xterm's -- the
  user's kitty theme makes color1 and color4 purples, they came out red
  and deep blue -- and without the padding kitty gave them).
  `ctui_vk_set_palette(vk, pal)`: the 16 colours a 256 index below 16
  and a basic `CTUI_COLOR_*` (BLACK..WHITE: 0..7) take, xterm's until
  set (resolved on the host as before, cells drawn from then on).
  `ctui_vk_set_pad(vk, pad)`: top, right, bottom, left in logical px,
  at the next resize scaled by its scale120; the cells start at its top
  left and the inset is the default background (the shader's push
  constants gain `pad_x` / `pad_y`; placements, tiles and placeholders
  follow the origin, `ctui_vk_origin()` says it), one leaving no whole
  cell ignored. `ctui_wl_cell_origin()`: the pointer's cells and pixels
  counted from there, as a terminal reports them past its padding;
  `ctui_vk_win_resize()` sets it. link.h's comment corrected: an app
  wanting its widgets' gfx renderers opens the link with
  `CTUI_GFX_KITTY` alone (the dispatch wants the exact tier).
  tests/vk/vk_test.c +6 (test_pad: the origin, the grid it leaves, the
  palette's colours, the card pixel-exact against the reference -- now
  counting from the origin -- with an image placed at a cell, the inset
  doubled at scale 2, one too big ignored); the first frame's hash
  unchanged; ASan + UBSan clean (the driver's and libdbus's own leaks
  aside); compat_mus.sh identical.
- [x] **`src/vk/`: what the font lacks from a provider, wide glyphs,
  past the BMP** (2026-11-10, ctui-wm's notes/kittyless.md z4: window
  titles, notifications and track names in the panel host).
  `ctui_vk_set_glyph_fn(vk, fn, ctx)`: a codepoint the built-in font
  (or CTUI_FONT's) lacks is asked of `fn` -- its coverage into the
  cell's buffer at `cells * gw x gh`, the em and baseline given -- so a
  host draws CJK or emoji from fontconfig while ctui links no font
  library; boxes drawn so far are asked again on their cells' next
  change. A width-2 glyph spans its cells: two consecutive slots, the
  lead's word flagged `CTUI_VK_WIDE` (bit 11, the shader ignores it) and
  its CTUI_CELL_CONT given the next slot by the frame (`ctui_vk_cont()`;
  a CONT whose lead changed is redone though its own cell didn't). The
  cache is a hash map keyed by codepoint | width (open addressing,
  doubling at half full) instead of the 64K-entry BMP table, so U+1xxxx
  codepoints go in; a cluster is drawn as its first codepoint at the
  cluster's width, no longer a box. tests/vk/vk_test.c (+7, test_glyphs:
  a provider's levels per half read back from the slots, 𝐀 narrow past
  the BMP, é as a cluster the font's e, one refused a box, the card
  pixel-exact against the reference -- which resolves CONTs the same
  way -- and two wide glyphs swapped with their CONT cells unchanged);
  the first frame's hash unchanged; clean under ASan + UBSan.
- [x] **`src/link/`: a ctui app drawn by another process** (2026-11-10,
  ctui-wm's notes/kittyless.md z3: zone processes painted by one panel
  host). What a terminal carries, minus the terminal, over one
  SOCK_SEQPACKET socket. The app's end (`CTUI_LINK`:
  `ctui_link_open(fd, mode, &rows, &cols)` -- HELLO, the host's first
  grid waited for, the cell's pixels to `ctui_cell_px_set()`, the tier
  set, no `ctui_init()` -- then `ctui_link_attach(screen)`) is a screen
  sink, a graphics sink and an input source; the host's end
  (`CTUI_LINK_HOST`: `_new(fd, sinks)`, `_grid()`, `_read()`, `_event()`,
  `_app()`) hands the same calls to sinks of its own (src/vk/'s, a
  test's), so the link knows nothing of Vulkan. Cells go through a grid
  both map (a memfd the host makes at each size, a generation each): a
  frame is the list of runs that changed, one in flight -- the app's sink
  always takes a frame and keeps what changed until the host's ack, so a
  slow host makes the app skip frames, never queue them (and no refused-
  frame warnings). A frame of an older grid is dropped and acked.
  Clusters go by their codepoints the first time a cell names one, the
  host interning its own. Image calls go as they are, pixels in a memfd
  each (mapped and size-checked on the host). Input (keys, releases, the
  mouse with its pixels, focus) to the app, a new grid as a
  CTUI_RESIZE_EVENT, default colours, messages of the app's own both
  ways. The host never blocks: a full socket drops input (logged), an
  ack that didn't go is sent at the next chance. Malformed messages end
  the link (runs past the grid, another build's cell size, a path
  without its NUL, pixels smaller than said). In `CORE_SRC` (libc and
  core; Linux: memfd, SCM_RIGHTS). tests/link_test.c (29): both ends in
  one process -- every path above; clean under ASan + UBSan with leak
  checks.
- [x] **`src/vk/present.h`: one device, a presenter per surface; the
  window host promoted** (2026-11-10, ctui-wm's notes/kittyless.md z2).
  ctui-mus's `src/gui/host/host.c` split along what's shared:
  `CTUI_VK_GPU` (`ctui_vk_gpu_open(dpy)`: the instance, one queue that
  computes and presents, the command pool) and `CTUI_VK_WIN`
  (`ctui_vk_win_new(gpu, wl)`: a surface's swapchain, its recordings,
  its own CTUI_VK; `_resize()`, `_present(now, &next)` -- moving wipes
  placed, nothing presented without a change), so one process paints any
  number of surfaces on one device (on nvidia a device is ~23 MB private
  + 5 MB VRAM a process). Lavapipe isn't loaded
  (`VK_LOADER_DRIVERS_DISABLE=*lvp*` around the instance's creation:
  -33 MB PSS) unless nothing else presents or the user chose drivers.
  `src/vk/host.{c,h}` is ctui-mus's `CTUI_HOST` on top, its API
  unchanged. The Makefile's vk lists are explicit now (`VK_SRC` vk.c +
  ttf.c, `VK_WL_SRC` present.c + host.c, which need src/wl/).
  tests/vk/present_test.c (17): two layer surfaces on one device in a
  headless sway on lavapipe -- a first frame each, nothing presented
  unchanged, one cell presenting one surface, the scale sway gives before
  mapping, a bar made taller and presented again, the validation layer
  clean -- and the host opened and closed; tests/wl/headless.h the sway
  both wl suites share. On the way: vk.c qsorted a NULL placement list
  of 0 (UBSan).
- [x] **`src/wl/`: several surfaces on one connection, layer shell**
  (2026-11-10, ctui-wm's notes/kittyless.md z1: a desktop's panels in
  one process instead of kitty's). `CTUI_WL_DPY` is the connection now
  (registry, seat, keyboard, pointer, xkb, the repeat, the input ring,
  wl_output 4 by name) and `CTUI_WL` one surface on it:
  `ctui_wl_connect()`, `ctui_wl_window()` (the xdg_toplevel as before),
  `ctui_wl_dpy_next()` saying which surface an event is for (the
  keyboard's enter surface, the pointer's; an event whose surface closed
  while queued is dropped), `ctui_wl_dpy_focus_events()` (FOCUS events
  on the keyboard's enter / leave, off by default as a terminal's are),
  `ctui_wl_outputs()`, `ctui_wl_logical()`, `ctui_wl_set_user()`. The
  pointer's cells come from the surface it's on. `ctui_wl_open()` and
  every `ctui_wl_*(CTUI_WL *)` call stay what they were (the surface's
  connection), so ctui-mus and syNESthesia build unchanged (checked:
  compat_mus.sh, syNESthesia's build and suites). `src/wl/layer.{c,h}`,
  optional on top: `ctui_wl_layer()` (output by name, layer, anchor,
  size, margins, exclusive zone, keyboard none / exclusive / on-demand,
  configured once) and `ctui_wl_layer_set()` (moved, resized, raised;
  another output or namespace refused). `protocols/wlr-layer-shell-
  unstable-v1.xml` vendored (kitty's copy of wlr-protocols': not in
  wayland-protocols; river's has an SPDX comment before the XML
  declaration, which wayland-scanner refuses). Shared state in a
  private `src/wl/wl_internal.h`. tests/wl/layer_test.c (18) against a
  headless sway of its own (the CPU renderer, a scratch runtime dir,
  skipped without sway): the output's name, a bar as wide as the
  output, a centred box, a window beside them, a resize configured
  again, the refusals, a missing output named; clean under ASan +
  UBSan. Input routing needs devices headless sway lacks: ctui-wm's
  screens drive it.
- [x] **Drawn controls without files under a sink** (2026-11-09,
  VK_DESIGN.md 4b). A changing drawn control (ctui-mus's seek slider,
  every tick) went paint -> PNG write -> PNG read in-process: 0.9 ms a
  frame for a 1300 x 16 slider, of which painting is 0.04. Now
  `ctui_gfx_sunk()` / `ctui_gfx_place_rgba()` (core, a new sink member)
  and `ctui_icon_slot()` (an id for a key, nothing placed) let
  look/drawn.c hand a sink the pixels: a static control once per slot, a
  live one when it changed, no file. tests/gfx_sink_test.c 8 -> 11.
- [x] **The drawn look on the card; a PNG decoder in ctui** (2026-11-09,
  VK_DESIGN.md 4b). ctui-wm's xdg/png.c promoted to `look/png_read.c`
  (`ctui_look_png_decode/load/size`: every colour type and depth, tRNS,
  Adam7, refusals checked) by its second consumer, with its suite and
  cases (tests/png_test.c 30). `CTUI_GFX_SINK` gains `put`/`unput`.
  `src/vk/`: placements a list by (image, placement id); `place_file()`
  decodes into an image with a virtual size; placeholder cells
  (`CTUI_VK_PLACEHOLDER`, the row/column resolved from the left as kitty
  does) paint the image fit and centred in its cells. vk_test 25 -> 33.
- [x] **Kitty's pixel images on the card** (2026-11-09, VK_DESIGN.md
  4a). `ctui_vk_gfx_sink()`: `display`, `image_begin/commit` and
  `delete` keep each image's texels on the host and upload them into one
  arena buffer at an offset; placements (cells, z) go up sorted. The
  painter composites per pixel in kitty's order (z < 0 under the glyph,
  below `CTUI_GFX_KITTY_Z_UNDER_BG` only on a default background; z >= 0
  over), alpha blended, each image area-averaged into its rect. Only the
  tiles an image covered or covers are repainted. tests/vk/vk_test.c
  16 -> 25. `place_file`, placeholders and `put` are 4b. Measured:
  ctui-mus playing with its visualizers ~95 % of a core in kitty, ~9 %
  in its own window (`-w`).
- [x] **`ctui_shutdown()` without `ctui_init()`** (2026-11-09, found
  building VK_DESIGN.md's window host). Shutdown restored `orig_termios`
  whether or not `ctui_init()` had ever filled it: a host app (a window
  of its own) or a test calling it put a zeroed termios on the launching
  terminal, and wrote the mode-off escapes to it. Now it only gives back
  a terminal it took (`g_termios_saved`); the mouse/focus/keys state is
  forgotten either way. tests/input_test.c: shutdown without init writes
  nothing, and the mouse's mode is reset all the same.
- [x] **`src/wl/`: a Wayland window, promoted from ctui-mus**
  (2026-11-09, its second user syNESthesia; VK_DESIGN.md "A window").
  `CTUI_WL`: an xdg_toplevel, fractional scale through a viewport (or
  whole), keys through xkbcommon (the compositor's keymap, compose and
  dead keys by locale, repeats on a timerfd) and the pointer as ordinary
  `CTUI_KEYPRESS_EVENT` / `CTUI_MOUSE_EVENT`s, mapped as a terminal's
  legacy bytes would be; cursor-shape-v1. Added on the way:
  `ctui_wl_set_raw_key()` (every key by evdev code before it becomes an
  event, a press it takes made no event: a game's buttons beside ctui's
  keys), the display's timing (`ctui_wl_feedback()` / `ctui_wl_timing()`,
  wp_presentation), and `ctui_wl_key_event()`, the keysym mapping on its
  own. Optional (`WL_OK`), the protocols' glue generated under wl-gen/;
  tests/wl/wl_test.c (20): keysyms and a US keymap's keys as the
  terminal's bytes, no compositor a NULL with a reason (it never opens a
  window).
- [x] **`ctui_vk_pending()`** (2026-11-09, VK_DESIGN.md step 3): whether
  the next record would paint anything, so a host acquires a swapchain
  image only then (tests/vk/vk_test.c: pending after a first frame, not
  after an unchanged one).
- [x] **`src/vk/`: ctui's text painted on the card** (2026-11-09,
  VK_DESIGN.md step 2). `CTUI_VK` on the caller's `VkPhysicalDevice` /
  `VkDevice`, recording into the caller's command buffer, owning no
  window, queue or swapchain: `ctui_vk_screen_sink()` diffs each frame
  into a host copy of the cells, `ctui_vk_record()` uploads only the
  changed cells' runs (a copy region each) and dispatches
  `shaders/cells.comp` over the touched 16 x 16 tiles of one surface
  buffer, `ctui_vk_regions()` gives a swapchain image the copy regions
  it's behind on. Spleen 8x16..32x64 by scale (`ctui_cell_px_set()` told),
  colours resolved on the host (basic, 256, RGB, RGB_FG; DEFAULT a flag
  the shader fills from `ctui_vk_set_default()`), bold/dim/underline/
  strike, a box for a missing glyph (logged once). Optional in the
  Makefile (`VK_OK`: Vulkan's headers and glslc; `*.spv.h` generated,
  gitignored); `tests/vk/vk_test.c` sits outside `tests/*.c` and skips
  itself without a device. 15 checks: pixel-exact against a host
  reference of the shader's rule, the hash pinned, nothing recorded when
  unchanged, one tile for one cell, the regions, new defaults without a
  cell upload, the validation layer clean.
- [x] **A graphics sink beside the screen sink** (2026-11-09,
  VK_DESIGN.md step 1). `CTUI_GFX_SINK` / `ctui_gfx_set_sink()` (gfx.h):
  `display`, `image_begin/commit/free`, `delete`, `place_file` and the
  frame's `flush` go to a backend instead of the terminal, same
  arguments, no isatty/compression/shm; a `CTUI_GFX_KITTY_IMAGE` made
  under a sink forwards by its id (and returns NULL from `begin()` if the
  sink was cleared under it). Terminal-only escapes batched under a sink
  are dropped at the flush, logged. `ctui_gfx_set_mode()` sets the tier
  without `ctui_init()`, so a window host sets `CTUI_GFX_KITTY` and every
  kitty renderer draws through the sink unchanged. The kitty path is
  untouched but for the `if (g_sink)` in front. tests/gfx_sink_test.c (6):
  the calls in order after the screen sink's frame, flush last, nothing
  on stdout; graphics without a frame() when no cell changed; free
  forwarded; cleared, the kitty path as before.
- [x] **Dialogs and forms written through ui/** (2026-11-08, ctui-wm
  session 326, notes/ui-nodes.md). A dialog's `entry` and new `press` (a
  button by its label), a form's `fields/NAME` and new `press` take writes
  whatever the naming flags: they're typed as keys, posted as
  `input/key`'s are, because the apps act on what `ctui_form_key()` /
  `ctui_dialog_key()` return, so state set directly would go unseen. The
  focus walked to the row (up / down, the shorter way round: the form
  wraps), then a toggle's space if it differs, a choice's left / right to
  the option, a slider's steps (home / end at its ends; EINVAL off its
  steps, ERANGE outside), an entry's ctrl+e ctrl+u and the text; a press
  focuses the button (a dialog's set directly: Tab only redraws) and sends
  Enter. Refused: ENXIO not shown or a closed dialog, ENOENT no such
  button / option, EPERM a disabled row, EBUSY a form under an open dialog
  drawn over it in the last frame (its keys would be the dialog's; ui_test
  saw the dialog's Enter pick Cancel) or with a choice's list down. The
  keys go where the app sends keys, which no widget can know (settings'
  pages: the sidebar has them until Enter), so the answer checks: held in
  the widget (`TYPED`, freed with it -- an unnamed dialog closed by its
  press is freed that very frame) until the wait after the keys' frame,
  then EIO if nothing was drawn since or, for a value, the node doesn't
  read what was written. `ctui_ui_post_keys()` shared with ui.c,
  `ctui_ui_widgets_answer()` called at each wait. tests/ui_test.c 43 ->
  49 (its app routes keys as apps do: the dialog while open, else the
  form).
- [x] **A table's nodes by column** (2026-11-08, ctui-wm session 326,
  notes/ui-nodes.md). `ui/w/NAME/` of a table now has `columns` (its
  titles, "Name|Size|Modified"), `cells/COL` (the cursor row's cell per
  column, named by title as a form's fields are, `colN` untitled),
  `view/N` (the rows on screen, cells joined by tabs) and, named
  `CTUI_UI_RDWR`, a writable `find`: "COLUMN=TEXT" (a cells/ name or a
  column's number) selects the first row whose cell there is TEXT,
  through `changed()` as `selected` does (ENOENT none, EINVAL no '=').
  Only the rows on screen are asked of `cell()`, so a 100 000-row table
  costs what drawing it does; `find` walks every row, but only when
  written. Measured under callgrind over ctui-files' screens (a new case
  in many/'s 2000 files): `ctui_ui_widgets_sync` 2.47M -> 1.79M
  instructions on `nav` once `view/N` grew and shrank at its tail instead
  of being republished whole (and a line copied, not `snprintf`'d) --
  about one table render (2.04M); two finds over 2000 rows 2.16M. A
  form's `fields/` and a table's `cells/` share `sync_names()`.
  tests/ui_test.c 41 -> 43.
- [x] **ui/'s screen rows cheaper per frame** (2026-11-08, ctui-wm session
  325, notes/ui-nodes.md w4). Measured under callgrind over ctui-top's
  ten screens cases with `ui/` on: the draw hook is free (6.6k
  instructions in all, 0.01 %; a frame draws a handful of widgets), but
  the rows weren't -- `on_wait` cost 66.7M instructions against the
  renders' 56.0M. Each frame every row was built cell by cell
  (`ctui_cell_encode()` + `ctui_buf_add()` each), UTF-8-checked a
  codepoint at a time, copied and compared in `set_value()`, and a
  changed one JSON-quoted with a `printf` per escape (the braille graphs:
  all escapes). Now: `row_text()` writes printable ASCII straight into a
  stack buffer; a row equal to its node's text isn't set at all;
  `utf8_ok()` steps over ASCII bytes; `ctui_json_quote()` adds runs of
  plain ASCII at once and writes `\uXXXX` by hand -- byte for byte the
  same output (ctui-wm's supervisor compares signatures written by older
  binaries; json_test pins the bytes, old code and new). `on_wait` 66.7M
  -> 17.0M, the run 153.6M -> 103.8M, the screens identical.
- [x] **The widgets found as they're drawn** (2026-11-08, ctui-wm session
  324, notes/ui-nodes.md w1-w2 there). Naming a widget by its
  `CTUI_WIDGET` didn't hold: most tables and every entry are drawn from
  inside another widget's render (a stack widget, `ctui_entry_draw()` at
  a row), so their rect was the enclosing widget's, and dialogs and forms
  come and go. Now the widgets say what they draw: `core/widget.h`'s
  `ctui_widget_drawn(self, kind, obj, col, row, w, h)`, called by table,
  entry, list, tabs, dialog (its box), form, textview and popmenu (its
  first level), to a hook (`ctui_widget_drawn_hook()`, NULL by default:
  one test per draw). `node/ui.c` keeps a frame's draws (the last place of a
  struct drawn twice) and matches them at the wait: `ctui_ui_name(ui,
  obj, name, flags, changed, user)` names a struct -- kind and rect come
  from its draws, `ui/w/NAME/shown` 1 while drawn in the last frame (0
  and kept when not; its other nodes once it has been) --, the four
  `ctui_ui_entry/table/list/tabs()` gone (`CTUI_UI_CHANGED` takes the
  struct). Every app gets the rest for free as `ui/w/KIND/N`, the Nth
  unnamed KIND drawn, there while drawn (a name whose last part is a
  number is refused for that). Generated nodes: a dialog's `title`,
  `text`, `buttons` ("Rename|Cancel"), `focus` (the label), `progress`,
  `entry`; a form's `focus` and `fields/NAME` by label ("Repeat rate" ->
  `repeat_rate`, a repeat `_2`; an entry's text, a toggle's 0/1, a
  choice's option, a slider's value; republished when the rows change);
  a popmenu's `items`, `focus`, `depth`; an entry inside a drawn form or
  dialog is theirs, not an unnamed one too. `click w/NAME` refuses one not
  shown (ENXIO) or a cell outside it (ERANGE). The harness:
  `ctui_hnodes_list()` and `CTUI_HS_NLIST(prefix)`, the nodes under a
  prefix into the dump, sorted (`PATH = VALUE`), so a screens case shows
  what the app holds beside what it drew. A widget's struct is read only
  at the wait right after a frame that drew it, one not drawn keeping its
  last values: ctui-settings' keyboard-layout picker, named, crashed once
  closed (its rows freed, its table's count left; ASan in ctui-wm's
  screens), and ui_test now checks a named table not drawn isn't read.
  `ctui_ui_slug()` names things as a form's fields are ("page/keyboard"
  from a title). The widgets' half is `node/ui_widgets.c`, the state both
  share `ui_internal.h`. tests/ui_test.c 31 -> 41, harness_test's toy
  reports its hand-drawn entry; 32 suites.
- [x] **A resize lost before select()** (2026-11-08, ctui-wm session 323:
  its screens, once their steps stopped sleeping, caught ctui-vms not
  redrawing after a resize). The SIGWINCH handler only set a flag, which
  the input loop reads before it blocks: a signal between the two (or
  taken by another thread: ctui-mail has sessions on threads) interrupted
  nothing, and the resize waited for the next wake -- for ever in an app
  without timers. The handler now also writes a byte to a non-blocking
  pipe (`ctui_g_winch_pipe`, made at init) that `select()` watches.
  harness_test's toy raises SIGWINCH from inside the wait hook, the last
  thing before select(): its frame within 300 ms (failed 3 of 3 before).
- [x] **An app's UI as control nodes: a low-level Selenium** (2026-11-08,
  ctui-wm session 323, notes/ui-nodes.md there). `core/keyname.h`:
  `ctui_key_parse()`, "ctrl+f" / "shift+tab" / "F5" / "é" into the
  `CTUI_KEYPRESS_EVENT_DATA` the terminal's bytes give (ctrl+letter its
  control byte, shift+tab BACKTAB). `core/input.h`: `ctui_input_post()`,
  events handed out before anything is read or waited for, through the
  run loop's own branches (ESC quits as typed); `ctui_input_on_wait()`, a
  hook as the loop is about to wait -- every posted event handled, its
  frame drawn. `CTUI_APP.frames` counts renders. `node/node.h`:
  `ctui_node_defer()` / `ctui_nodes_answer()`, a write answered later
  (from its `on_write`, alone, not in a batch); a begin / commit with no
  change between them isn't sent any more (the begin goes with the first
  change). `node/ui.h`: `ctui_ui_open()` / `ctui_ui_auto()` (with
  `$CTUI_UI_NODES`) publish `ui/`: `frame`, `idle`, `size`,
  `screen/NNN` (each row's text, sent when it changes), `input/key`,
  `input/text`, `input/mouse` (click / press / release / move / drag /
  scroll, at cells or at a named widget), `input/focus`; each write
  answered with the frame number once its frame is drawn. Widgets named
  by the app (`ctui_ui_entry/table/list/tabs()`) under `ui/w/NAME/`:
  rect, text, rows, selected, selected_text, top, label, read at every
  wait; `CTUI_UI_RDWR` (open(2)'s flags as the model) makes text /
  selected writable, handed to the app's `changed()`, answered after the
  frame it asks for. `tools/harness/hnodes.c`: the daemon's end of the
  wire, small, for the harness (no FUSE): `CTUI_PTY_SPAWN.nodes`,
  `ctui_pty_node_write()` / `_until_node()` / `_check_screen()`, steps
  `CTUI_HS_NKEY/NTEXT/NMOUSE/NWRITE/NREFUSED/NWAIT/NEQ/NIDLE`, and with
  nodes every DUMP compares the grid against the app's `ui/screen` (an
  app run by another in its terminal, a file chooser, answers first:
  the newest connection). tests/ui_test.c 31, harness_test's toy app
  (this binary run with --toy) driven end to end in ~1 ms; 32 suites.
  Then `ctui_ui_busy()`: the app's own "working where the loop can't see"
  (a child, a thread) as `ui/busy`, `ui/idle` 0 meanwhile, so a test
  waiting on idle waits that work out too.
- [x] **`node/`: control nodes** (2026-11-07, ctui-wm session 321,
  notes/nodes.md n1 there: the client half of a FUSE filesystem of
  functions and parameters, a study for µOS's typed `/proc` nodes).
  `value.c` is the text both sides share: `CTUI_NODE_TYPE` (int / float /
  bool / enum / string / trigger, a unit, a range, a scale, labels,
  `CTUI_NODE_WRITABLE`, `CTUI_NODE_CLAMP`), `ctui_node_parse()` strict --
  decimals in the C locale whatever LC_NUMERIC says (json.c's lesson), no
  inf / nan / hex, `+=N` / `-=N` / `toggle` against the value, one
  trailing newline dropped, UTF-8 checked, EINVAL / ERANGE --,
  `ctui_node_format()` (a float the fewest digits that read back,
  written plainly), the path rules and the type as JSON both ways.
  `nodes.c` is an app's table: published before any daemon, sent whole
  on every connect (`$CTUI_NODES_SOCK` or `$XDG_RUNTIME_DIR/
  ctui-nodes.sock`, JSON lines like ctui-wm's hub, non-blocking, output
  queued, dropped past 8 MiB); ids never reused, so a write in flight
  can't land on a newer node at the same path; paths sorted for lookups,
  a file can't sit above or under another; writes resolved and checked
  before `on_write`, the value taken unless the callback set one, the set
  sent before the ack; batches parsed whole, every `on_check` before any
  `on_write`, their sets between begin / commit; a node removed in its
  own callback freed after it. tests/node_test.c 66 (a fake daemon on a
  real socket); 1281 passed. Then, from ctui-wm's daemon (n2) and its
  fuzzer: a node without ops isn't advertised writable; labels and units
  must be UTF-8 (a stray byte came back from the wire's quoting as
  U+FFFD, three bytes, a different label); a trigger in a batch gets a
  reply buffer like any write (it was NULL), the reply dropped. 69 checks.
- [x] **The terminal's output written whole** (2026-11-04, ctui-wm session
  319, for ctui-daw's CI: Ubuntu's `_FORTIFY_SOURCE` warned on three
  unchecked `write()`s). `ctui_term_write()` (term.c, ctui_internal.h)
  carries on after a short write or EINTR and, when stdout is non-blocking
  (it's stdin's open file, so stdin's O_NONBLOCK is its too) and full,
  waits on POLLOUT up to a second at a time; giving up logs once. The
  screen's flush (both writes) and the kitty batch go through it: a frame
  was lost in part before whenever a signal (SIGWINCH, a timer) landed
  mid-write or the pty was full. term_write_test: a slow reader behind a
  non-blocking pipe, and a 1 ms SIGALRM over a blocking one, 1 MiB each,
  every byte in order (a plain write() fails both).

- [x] **A popmenu item's colour swatch** (2026-10-29, ctui-wm session
  301, for ctui-daw's track colours). `CTUI_POPMENU_ITEM.swatch`
  (popmenu.h, appended): 0xRRGGBB with `CTUI_POPMENU_SWATCH` set paints
  the mark's cell in that colour (RGB, whatever the style), the item's
  check or radio dot on it in black or white by its luminance -- a
  colour picker's rows. popmenu_test's `test_swatch`.

- [x] **A scrollbar over a miniature** (2026-10-29, ctui-wm session 301,
  for ctui-daw's devices and Arrangement: Ableton's overview).
  `CTUI_LOOK_CONTROL.map / map_w / map_h` (control.h, appended): a
  SCROLL's whole range in miniature, colours rows first (TINT set: one
  there). Painted in a sunken trough (the groove), each pixel the first
  set colour of the map cells it covers, the part outside the thumb
  dimmed three quarters of the way to the groove, the thumb an
  outline in the text role (2 px from 12 px across) instead of 95's raised
  one. Snap drops the map on every other kind and when empty; the key
  mixes it in only when there is one, so every key made before stays
  the same. look_test's `test_scroll_map`.

- [x] **Where a knob's modulation has it now** (2026-10-23, ctui-wm
  session 253, for ctui-daw's rack modulators: ctui-wm's notes/daw.md
  "d13's leftovers"). `CTUI_LOOK_CTL_MOD_AT` with
  `CTUI_LOOK_CONTROL.mod_at` (control.h, appended): a KNOB's modulated
  value now, of `max` -- a dot across the groove there, two steps wide
  (at least 6 degrees), in the text role (OFF greys it). Snap shares it to
  the arc's steps; the flag is dropped on every other kind and `mod_at`
  zeroed without it, and the cache key mixes it in only with the flag, so
  every key made before stays the same. look_test's `test_knob`: the
  dot's pixels where it is and none opposite, the sweep around it kept,
  keyed where it is, `mod_at` alone keying as nothing.

- [x] **A knob's modulation sweep** (2026-10-17, ctui-wm session 236,
  for ctui-daw's synth matrix: ctui-wm's notes/daw.md "Refinements,
  round 1"). `CTUI_LOOK_CONTROL.mod_lo / mod_hi` (control.h, appended):
  what a modulation sweeps a KNOB over, of `max` -- painted in the warm
  colour along the groove's inner two fifths from one to the other
  (Serum's ring), the value's accent arc kept on the groove's outer
  part; OFF greys it. Snap shares them to the arc's steps (swapped when
  given high to low) and drops them on every other kind and when they're
  equal, and the cache key mixes them in only when there is a sweep, so
  every key made before stays the same. look_test's `test_knob`: the
  sweep's pixels inside its range and none outside, an empty sweep
  keyed as none, a slider's ignored, off disabled.

- [x] **A mixer's meter, and the same image twice side by side**
  (2026-10-17, ctui-wm session 235, for ctui-daw's Mixer: ctui-wm's
  notes/daw.md d5a). `CTUI_LOOK_CTL_ZONED` (control.h): a METER taller
  than wide in the level meter's zones -- one column of LEDs from the
  bottom, green, the top 30 % amber, the top 5 % red, `span` the held
  peak, CHECKED the clip -- instead of Task Manager's all-green two
  columns (still the default upright). Snap drops the flag across, and
  on other kinds, so nothing else's cache entries split. look_test's
  `test_meter_graph` pins it. The bug it showed: kitty takes a
  placeholder's column from the cell to its left when no column
  diacritic says it, so two identical images side by side (a stereo
  pair of meters at the same level) drew the first and nothing for the
  second -- its cells continued the first's columns past its width.
  `CTUI_CELL.kitty_col` (the padding byte it had: still 16 bytes) names
  a placeholder's column; `ctui_widget_put_kitty_placeholder` sets it on
  each row's first cell and the flush sends it after the row's diacritic
  (row 0's when it has none): two more combining marks a run, a single
  row's first cell 4 bytes longer. screen_test (the diacritics, a
  changed kitty_col repaints; the padding check now flips whatever
  padding is left: none), widget_test (each row's first cell); the VT
  harness clears it as it does kitty_row.

- [x] **An XML reader and an inflate, promoted from ctui-wm** (2026-10-17,
  ctui-wm session 230, for ctui-daw's `.dawproject` import: a zip of
  project.xml and audio -- its second consumer). `json/xml.h`: ctui-wm's
  markup/xml.c as `ctui_xml_*`, unchanged but for its entities: XML's
  five and numeric ones by default (`ctui_xml_entity`), or a caller's
  (`CTUI_XML.entity`, `ctui_xml_unescape`'s argument) -- ctui-wm passes
  its HTML table, feeds being lenient. core/deflate.h gets an inflate:
  ctui-wm's xdg/png.c puff-shaped decoder (every block type) as
  `ctui_inflate_raw` (a zip member) and `ctui_inflate_zlib` (PNG's
  IDAT; the header checked, not the Adler-32), whole buffers of a known
  length. tests/xml_test.c (the reader's cases, moved, and the
  entities); deflate_test round-trips the compressor through the
  inflate, a dynamic block from zlib's level 9, a stored block, and
  short / long / broken streams. The fuzzing stays ctui-wm's (its feed
  and png cases now run this code).

- [x] **ctrl+shift+letter lost its shift under key events** (2026-10-17,
  ctui-wm session 229: ctui-daw's ctrl+shift+M, Z, S did nothing). With
  the alternate keys flag kitty sends ctrl+shift+m as "109:77;6u"; the
  shifted key ("M") replaced the key and shift was dropped, then ctrl
  folded it to 0x0d -- the same event as ctrl+M. With ctrl on a letter
  the shifted key is no longer taken, so shift stays (0x0d + SHIFT, as
  "109;6u" without the flag already gave); ctrl+shift+1 is still ctrl
  "!". input_test's `test_key_events` pinned the old way; now both forms.

- [x] **A knob, a fader and key releases** (2026-10-16, ctui-wm session
  222, for ctui-daw's device chain: ctui-wm's notes/daw.md d2b).
  `CTUI_LOOK_CTL_KNOB` (control.h): a raised round cap with a pointer
  line, in a sunken 270-degree groove lit in the accent from `span` to
  `value` (span 0 from the left end, max / 2 from the top: a pan's);
  OFF greys the marks, FOCUSED rings it; snapped to the arc's px at the
  groove's middle (so a 40 px knob is ~65 images, not one per value),
  and the paint works from the snapped step, so snap keeps the pixels.
  Too small (under 5 px) it draws nothing. A `CTUI_LOOK_CTL_SLIDER`
  taller than wide is now a fader: the same drawn upright, its thumb
  from the bottom (ART_VERSION 4: nothing drew one before, but its
  pixels changed). look_test pins both (`test_knob`, `test_fader`); the
  snap invariant covers them over every size and look.
  Key releases: `ctui_kitty_keys_enable_events()` (term.h) pushes kitty's
  flags 15 (disambiguate, event types, alternate keys, every key as an
  escape code -- else a key that types text has no release), or raises
  the entry `ctui_kitty_keys_enable()` pushed. A release arrives as
  `CTUI_KEYRELEASE_EVENT` (a type of its own: a handler knowing only
  presses never takes one for a second press), a repeat as a press with
  `CTUI_KEYPRESS_EVENT_DATA.repeat` set, `base` the key's place on a US
  layout (kitty's base layout key) when it differs; shift with its shifted key
  decodes as legacy does ("A", "!"). input.c parses "p1:shifted:base"
  and "p2:event"; the CSI tail moved into `resolve_csi_final()`.
  `ctui_kitty_keys_enable()` called twice no longer pushes twice.
  input_test's `test_key_events`.

- [x] **A single putc cost ~144 instructions and a stall** (2026-10-15,
  ctui-wm's notes/self-improving.md, session 220). ctui-top draws its
  boxes, bars and graphs a cell at a time, so the puts run path didn't
  reach it: `widget_put` + `ctui_cell_set_ch` were 27 % of its screens
  run. Now `widget_put()` is an inline fast path for a narrow glyph inside
  the widget and the compositor -- one unsigned compare per bound, the
  two CONT mends `ctui_cell_set_ch()` would make, the cell written -- and
  everything else (wide, zero width, out of bounds, putcs logged at
  E_DBG) goes to `widget_put_any()`, the old path, kept out of line.
  ASCII, box drawing, block elements and braille are known narrow
  without the width table. The style travels by value: with its address
  taken, gcc built a putc wrapper's style on the stack in pieces and the
  copy read it back whole, a failed store-to-load forward that cost more
  than the rest (147 -> 60 instructions a put bought nothing; by value
  it's 70, in half the time). A 240x60 frame of single putcs, gcc -O2:
  108 -> 58 us ASCII, 110 -> 62 a ctui-top mix (clang 93 -> 91:
  it still stages the style; only the sanitizer builds use it). ctui-top's
  screens run: 5.06 -> 4.15 M instructions, screens identical. widget_test
  keeps the old path as `ref_putc()` (the puts check uses it too) and
  puts 40000 random glyphs -- narrow, wide, zero width, controls, a CONT,
  clusters of both widths, wide neighbours of the inline ranges --
  through every putc variant onto rows of wide glyphs, at the edges and
  outside, for a group member too, the last 2000 with E_DBG on; and
  checks every codepoint of the inline ranges against the table. Planted
  bugs fail it: either mend dropped, a range widened, the compositor's
  addressing instead of the slice's, a bound off by one.

- [x] **Masked log calls and putting text cell by cell** (2026-10-15,
  ctui-wm's notes/self-improving.md, session 219). In ctui-wm's profiles
  `widget_put` led a frame (top 19 %, git 11 %), `ctui_logf` 4-5 %:
  every putc made an E_DBG call whose arguments (`ctui_tick_advance()`,
  a `strlen()` per puts) were evaluated before its level check. Now:
  - `ctui_logf()` is a macro checking `ctui_g_log_verbosity` first; a
    masked call evaluates nothing (`level` twice: constants or plain
    conditionals at all ~1000 call sites across ctui, ctui-wm, ctui-mus).
    The tick counter now numbers logged lines only.
  - the puts family shares `widget_put_str()`: a run of lone printable
    ASCII inside the widget is written straight into the row, one bounds
    check, the wide glyphs it cuts mended at its two edges (what
    `ctui_cell_set_ch()` does per cell comes to that).
  A 240x60 frame (60 puts lines + 4800 putc): 186 -> 143 (the macro) ->
  45 us. ctui-wm's screens runs since the UTF-8 step: ctui-git -27 %,
  top -10 %, mail / feeds / files -8 %. widget_test puts random strings
  (wide, combining, controls, cut by n) over rows of wide glyphs, at
  edges and outside the widget and the compositor, for a group member on
  another's slice too, both ways -- the run path and cluster by cluster
  through `widget_put()` -- and compares every cell and the returned
  width; four planted bugs fail it (either edge's mending, the slice's
  addressing, a run joined by a combining mark).

- [x] **The compositor's clear went cell by cell, fields left stale**
  (2026-10-15, ctui-wm's notes/self-improving.md, session 219). It set six
  fields per cell; the fields a cell's mode doesn't use (an RGB cell's
  bytes after a plain putc()) stayed, so an unchanged cell could differ
  in bytes and miss flush's row memcmp. Now a whole blank row is written
  and copied down: 240x60 6.0 -> 2.2 us, 400x100 16.7 -> 6.6 us (the blit
  after it is 3.1 / 10.1 us). Small next to a frame's work, but sound:
  compositor_test checks every cell is the blank bytewise (fails on the
  old clear).

- [x] **Measuring text was most of the text apps' instructions**
  (2026-10-15, ctui-wm's notes/self-improving.md, session 219). Callgrind
  over ctui-wm's screens: `cp_props`, `ctui_utf8_cluster`, `seg_step` and
  `sendable` were 28-56 % of every text app's instructions (ctui-git
  56 %). Every codepoint, ASCII too, went through a binary search over
  the 980 property ranges and the whole UAX #29 state machine. Now:
  - the properties come from a two-stage table (`utf8_props.h`: a block
    number per 128 codepoints, a packed 16-bit value per codepoint of the
    distinct blocks; Hangul's LV/LVT resolved in it; ~55 KB). Block sizes
    64-512 measured the same; a byte index into the 30 distinct values
    (~32 KB) was slower. All codepoints: 9.5 -> 1.2 ms.
  - `cluster_lone()` ahead of the segmentation: a codepoint of class
    Other whose next one isn't Extend, ZWJ, SpacingMark or zero width is
    a cluster of its own (nothing else joins after Other).
  `ctui_utf8_width` on 0.9 MB of ctui-wm's screen text: 25.0 -> 3.1
  ns/byte (clang 3.6); a CJK/emoji mix 12.3 -> 3.5. Whole screens runs
  (instructions, startup included): ctui-git -51 %, mail -31 %, feeds
  -30 %, files -28 %, top -21 %. The verifier: `tests/utf8_ref.h` keeps
  the old code (the ranges, now `tests/utf8_ref_props.h`, generated with
  the table) as the reference; utf8_test checks the table for every
  codepoint, every codepoint alone and cut short, a first and a last
  codepoint of each class next to each class both ways, runs of probes
  and random strings cut at every byte. Planted bugs (a dropped
  SpacingMark or zero-width check, one table value off) fail it.
  `tools/check_widths.py`: all codepoints and 20 716 clusters agree with
  kitty 0.49.2.

- [x] **Flush's compare was most of its time** (2026-10-15, ctui-wm's
  notes/self-improving.md, s3). Every cell went through the per-mode
  compare against the shadow buffer: 13.6 of flush's 18.6 ms on ctui-wm's
  recorded screens (tools/flushbench's new "unchanged" column: each frame
  flushed again against itself). Now a row whose bytes match the buffer's
  is skipped with one memcmp, and within a changed row equal bytes settle
  a cell; only cells whose bytes differ get the per-mode compare (fields
  a mode doesn't use and the padding may differ: the same cell still).
  Swept on the recordings: the per-mode compare 18.6 ms (compare alone
  13.6), bytes per cell first 10.6 (4.8), rows by memcmp only 9.7 (1.5),
  both 8.4 (1.45): taken. The synthetic worst case is unchanged. No
  canonical cells needed. screen_test: unused fields and the padding
  changed write nothing (fails with a bytes-only compare).

- [x] **Flush wrote more bytes than the screen needed** (2026-10-15,
  ctui-wm's notes/self-improving.md, s2). Every move was a CUP, every
  colour change a whole SGR (after a `0;` reset whenever an attribute
  changed), every glyph written out. Now `move_cursor()` takes the
  shortest of: nothing (the pending wrap after the last column lands on
  the next row's start), CR LF, the unchanged cells between written again
  (when they are one-column glyphs in the colours the terminal has), CUF,
  CUP; `emit_color()` sends only the fg / bg that changed and switches
  attributes off one by one (22, 23, 24, 29), a reset only when both
  colours change anyway (a frame's first escape stays whole: the pen
  isn't known there); a run of one glyph in one style becomes the glyph
  and a REP (`CSI n b`), up to the last cell of it that changed (not for
  clusters, wide glyphs, kitty placeholders). The harness VT learned REP.
  On ctui-wm's screens recorded (90 runs, 1933 frames, tools/flushbench):
  1.47 -> 0.60 MB (-59 %; REP alone -52 % of what was left), flush time
  20.8 -> 18.6 ms; kitty's own parser takes the same time for both (17.0
  vs 17.5 ms: its cost is per cell, not per byte). The synthetic worst
  case (every other cell, random colours) 0.12 -> 0.17 ms. Checked: the
  recordings' frames give the same cells in the VT and in kitty
  (check_flush_kitty.py); harness_test's new reference test (the old
  snprintf flush) draws the same screen on 32 random frames of runs and
  gaps and never in more bytes, and fails on four planted bugs (refill
  or REP ignoring colours, a wrong off code); screen_test has a case per
  saving. ctui-mus: screens identical.

- [x] **Flush's output had no check beyond its unit tests' bytes**
  (2026-10-15, ctui-wm's notes/self-improving.md, s2: fewer bytes per
  frame needs "the same screen", not "the same bytes"). The harness
  records apps' output under `$CTUI_PTY_RECORD` (sizes as APC marks);
  `tools/flushbench.c` replays a recording into a VT, takes the grid at
  each frame's closing `\e[0m`, flushes it again (bytes, best-of-N time
  against the frame before) and replays those bytes into a second VT,
  whose cells must match. `tools/check_flush_kitty.py` does the same
  comparison in kitty's own Screen, line by line after every frame.

- [x] **Flush's escapes were formatted with snprintf()** (2026-10-15,
  ctui-wm's notes/self-improving.md, s1). Every cursor move and SGR in
  `ctui_screen_flush()` went through glibc's vfprintf machinery for 1-3
  digit numbers. Now written by hand: literals `memcpy`'d with their
  compile-time length, 0..255 from a constant table of digits padded to
  4 bytes (one fixed copy, the overrun overwritten by what follows), a
  loop only past 255 (rows, columns, an out-of-range BASIC colour's
  code). No bounds check per write -- flush's existing 128 +
  CTUI_CLUSTER_MAX * 4 bytes kept free before each cell covers it.
  Whole flush (compare, format, memcpy, write to /dev/null), 240x60:
  every other cell changed, modes mixed, 1.22 -> 0.12 ms (gcc -O2),
  1.21 -> 0.10 ms (clang); text-like runs of one colour 0.20 -> 0.11 ms.
  A branchy `put_uint` without the table was 0.21 ms (gcc). The bytes
  are the same: screen_test's new reference is the old snprintf loop,
  matched byte for byte on random frames (every mode, attributes, wide
  glyphs, clusters, kitty placeholders, 300 columns, 270 rows); two
  planted bugs in the formatter fail it. ctui-mus: screens identical.

- [x] **The web filter and the PNG writer weren't safe from two threads**
  (2026-10-13, ctui-wm's ctui-web fitting pictures on a work thread
  while icons are written on its UI thread). `ctui_look_filter_web()`
  filled its palette and its 32K colour table lazily in plain statics,
  `ctui_look_png_write()` its CRC table, and the temporary file's name
  was only the pid's. Now the palette is made per call (microseconds),
  the colour table's entries are relaxed atomics holding the entry + 1
  (0: not found yet, so the zeroed table needs no setup), the CRC table
  is made per file (2K steps), and the temporary name carries a per-call
  counter. No pthreads in ctui: C11 atomics only. The output is the same
  byte for byte (look_test; ctui-wm's TSAN runs of its picture jobs).

- [x] **The harness waits for an app to end** (2026-10-13, ctui-mus's
  screens: ESC quits it). `ctui_pty_until_ended()` and the step
  `CTUI_HS_ENDED` (appended to the ops): the app reaped within a timeout.
  Waiting for its screen to go wasn't it -- the alternate screen is left
  before the exit, and a close in between SIGTERMed it, so a clean exit
  read as ours and its "-- exited 0 --" went missing under load.
  harness_test: 3 new.

- [x] **A flush with nothing changed wrote a lone `\e[0m`** (2026-10-13,
  ctui-mus's screens on the C harness never went quiet).
  `ctui_screen_flush()` ended every frame with the reset, cells changed or
  not, so an app that renders every frame (ctui-mus: its visualisers at
  rest, ~60 a second) woke the terminal and the pty reader for 4 bytes
  each time. No changed cell now writes nothing; the last frame's reset
  still holds. screen_test's no-change case asserts 0 bytes.

- [x] **tools/harness: the styles beside a dump** (2026-10-13, step t2 of
  ctui-wm's notes/c-harness.md: a colour or bold regression shows in its
  screens' diffs, which compared text only). `ctui_vt_styles()`: a line
  per row that isn't all plain, `ROW: COL STYLE ...` with a column
  wherever the style changes, STYLE as `FG/BG+BDIUS` (`d`, `kgrybmcw`,
  `@N`, `#rrggbb`); a blank cell's fg and bold / dim / italic aren't
  shown (they can't be seen), its underline and strike are.
  `ctui_pty_dump()` and `ctui_harness_steps()` take a second FILE for
  them (NULL: none). harness_test: 2 new.

- [x] **`ctui_utf8_cluster()` read past n** (2026-10-13, ctui-wm's fuzzer
  on tools/harness/vt.c). A multi-byte character cut at n was decoded
  from the bytes after n when they looked like its continuation bytes, so
  the cluster came back longer than n (the VT parser's pending text, a
  buffer reused without clearing, then moved a negative length). A
  character cut at n now decodes from a copy padded with NULs: U+FFFD,
  one byte, as a truncated one at a NUL always did. utf8_test: 2 new.

- [x] **`tools/harness/`: the pty harness in C** (2026-10-13, step t0 of
  ctui-wm's notes/c-harness.md: its screens scripts move from zsh step
  strings and fixed sleeps to C cases). `vt.c`: a terminal's output into
  a grid of `CTUI_CELL`s -- CUP/HVP, CUU/CUD/CUF/CUB, CHA, VPA, ED, EL,
  CR LF BS TAB, the deferred wrap, scrolling at the bottom, SGR into
  colours (the four shapes ctui's renderer sends map back to the cell
  they came from) and attributes, the alternate screen; text placed
  cluster by cluster with `ctui_utf8_cluster()` (kitty's widths, where
  pty_harness.py has Python's `unicodedata` and drops combining marks);
  strings (OSC, APC, DCS, ...) and every other sequence swallowed; a
  stream cut anywhere reads as the whole. Answers ctui's kitty shm probe
  when asked. `harness.c`: an app under a pty (`posix_openpt`, so glibc
  and musl alike, no `-lutil`) with its argv, cwd, environment set and
  unset; keys, SGR clicks and the wheel, resizes; the waits
  (`until_text`, `until_gone`, `until_quiet`, a plain `wait`), a dump in
  pty_harness.py's format; close says how the app ended unless it was
  our SIGTERM (killed by it, or a clean exit 0 after catching it): "--
  killed by signal 11 --", so a crash shows in a diff.
  Steps as data (`CTUI_HARNESS_STEP`, `CTUI_HS_*` macros, `CTUI_HK_*`
  keys); a failed wait prints why and the screen, and ends the case. A
  lone Esc is followed by 80 ms, so the app doesn't read it as the start
  of the next key. tests/harness_test.c (38): the parser on streams, fed
  whole and a byte at a time, six frames of `ctui_screen_flush()` read
  back cell for cell (wide glyphs, clusters, every colour mode and
  attribute), three examples' captured output against pty_harness.py's
  grid (`tools/harness/capture.py`), the pty side on /bin/sh (env, cwd,
  size, resize, timeouts, exits and a crash, a step run). Also checked by
  hand: six of ctui-wm's apps' output (files, settings, top, git, web,
  vms) gives the same grid in both parsers (git's once the alternate
  screen it leaves on SIGTERM is cut: a terminal shows the empty main
  screen there, pty_harness.py ignores it).

- [x] **A form's choice drops a list** (2026-10-12, asked from ctui-wm's
  ctui-files search form: "make the select boxes actual dropdowns; i'd
  like to see all the options"). Enter / Space or a click on a choice
  opens a list of every option under its field (above it when it doesn't
  fit below, else the roomier side, scrolled, ▴ ▾ where more are): the
  option it has in the heading's colour, the lit one a bar. Up / down,
  PgUp / PgDn, Home / End and a letter (the next option starting with
  it) move in it, Enter / Space take one (CHANGED), Esc closes it, Tab
  closes it and moves on; the pointer lights the option under it, a
  click takes it, the wheel scrolls it, a click beside it closes it.
  Left / right still step the choice without it. The list owns the keys
  and the mouse while down, so an app handling Esc / Enter before the
  form checks `ctui_form_list_open()` (`ctui_form_list_close()` to drop
  it). Drawn last, over the rows it covers, in the look's FRAME where
  there is one (else ╭─╮). form_test: 9 new, the click-steps checks now
  the list's.

- [x] **`json/record.h`: objects into fixed records** (2026-10-12, for
  ctui-wm's ctui-files fields cache, notes/files-search.md f4 there; the
  "scalar first version" of its notes/json-cache-engine.md). The app
  gives a table of the keys it wants (`CTUI_JSON_REC_FIELD`: key, kind --
  string / long long / double / bool --, the offset in its record, an
  optional "has" int's offset), hashed once (`ctui_json_rec_new()`);
  `ctui_json_rec_read()` reads one object into a record: other keys and
  nested values stepped over without being parsed, strings decoded
  (escapes, surrogate pairs, a lone one as U+FFFD) into a
  `CTUI_JSON_ARENA` of chained blocks whose pointers never move until
  `ctui_json_arena_reset()`. Integers are read exactly (json.c goes
  through a double: a time in nanoseconds is past 2^53), clamped;
  another kind or null leaves the field alone; strict JSON, a duplicate
  key's last value wins, nesting capped at 512, a raw control
  character in a string refused (ctui-wm's fuzzer, comparing it with
  json.c, found it taken). On ctui-wm's 129k-line search output (67 MB,
  13 fields): 60 ms warm, 1.1 GB/s, where json.c's DOM takes 235 ms
  freeing each line's tree. tests/
  json_record_test.c 16 (every cut of a line refused, the arena's
  pointers over 20k records, json.c's values on the same lines).

- [x] **`query/`: a search over records** (2026-10-11, for ctui-wm's
  ctui-files search, notes/files-search.md f0 there; ctui-mus's
  `src/library/query.c` made generic). The app gives a field table
  (`CTUI_QUERY_FIELD`: name, kind -- text / number / size / duration /
  date / age / flag --, `CTUI_QUERY_BARE` / `CTUI_QUERY_EXACT`, a cost)
  and a getter; `ctui_query_compile()` parses foobar2000's keywords as
  ctui-mus had them plus short forms (`field:x` HAS or IS, `field=x`,
  `>` `<` `>=` `<=`, `a..b` ranges, `a,b` lists, globs, `is:flag`,
  `-term`), typed values (sizes in 1024s, `1h30m` / `3:30`, a date as
  its whole period), `age<7d` as its date field's range from `now`.
  Matching allocates nothing and writes nothing to the query (a
  scratch on the caller's stack): one compiled query for any number of
  threads. An AND's terms run cheapest first (by the fields' costs);
  `ctui_query_fields()` says what a query reads (a search's columns);
  `ctui_query_run()` sorts with its context in each hit (no global, no
  qsort_r). Case folding is Unicode's simple folding over UTF-8
  (`src/query/casefold.h` from `tools/gen_casefold.py`, Unicode 17);
  bytes that aren't UTF-8 (an overlong NUL, a surrogate) stay bytes --
  ctui-wm's fuzzer found folding twice changed them. Split by concern:
  query.c (parsing), match.c, values.c, fold.c. `make query-alone`: the
  directory compiles with nothing of ctui's on the include path (ctui-mus's
  headless library links it). tests/query_test.c 61; 1043 passed.

- [x] **Hover in the app widgets** (2026-10-11, ctui-wm's hover h1). With
  `CTUI_MOUSE_TRACK_ANY` the widgets follow what's under the pointer and
  say so through its shape (`ctui_pointer_shape()`): the table's row gets
  the hook's faint bar (`CTUI_CONTROL_HOVER`, a new kind; the cursor
  stays), a header is lit (`CTUI_CONTROL.hover`, appended) with the hand;
  tabs lit (a sidebar's row the faint bar) with the hand; a dialog's
  button lit with the hand; a form's pointer says what a click would do
  (`text` over an entry, the hand over a toggle / choice / button,
  `grab` / `grabbing` on a slider, `not-allowed` over a disabled row), a
  button lit; the scrollbar's thumb `grab` / `grabbing`. Each keeps
  `hover` (1 + the item, 0 none, appended) and reports a change alone as
  `CTUI_TABLE_HOVER` / `CTUI_TABS_HOVER` / `CTUI_FORM_HOVER` (appended)
  or the dialog's `REDRAW` -- a redraw, no event. The look lights a
  BUTTON under the pointer (its face a third of the way to the highlight).
  `ctui_test_mouse()` in tools/ctui_test.h. Tests: table 5, tabs 4,
  dialog 2, form 10, look 1; 982 passed.

- [x] **The mouse pointer's shape** (2026-10-11, for ctui-wm's hover
  work: notes/hover.md there). `ctui_pointer_shape(name)` (term.h):
  kitty's OSC 22 with CSS cursor names, claimed by a widget's
  `CTUI_MOUSE_EVENT` handler and settled by `ctui_handle_event()` after
  the outermost mouse event (the last claim wins, none = the default,
  `=` sent only on a change), so widgets sharing a terminal don't fight
  over it; outside a mouse event set at once. Nothing written unless the
  mouse is on; the default put back at suspend and shutdown.
  `ctui_pointer_current()` for tests. event_test 6 new; 959 passed.

- [x] **A shield pictogram** (2026-10-11, for ctui-wm's `vpn` widget).
  `CTUI_LOOK_PICTO_SHIELD` appended, 16 and 24 px art (a top bar's):
  0 of 1 outlined (the tunnel down), 1 of 1 or no state filled in the
  accent through the dot's `+` mark, off greyed (the daemon stopped).
  look_test (1; the 24 px count 27 -> 28); 953 passed in all.

- [x] **A free after a failed `ctui_app_init()` was a double free**
  (2026-10-10, found by ctui-wm's cross-file analyzer run). A top-level
  widget wanting a gfx mode that wasn't negotiated makes init free the
  app and return -1; `ctui_app_free()` left `comp` and `handlers`
  pointing at what it had freed, so a caller that also freed on error
  freed them twice. It NULLs them now (and the handler counts), and a
  NULL compositor is skipped: a second call does nothing.
  kitty_protocol_test 1 new (nothing dangling, then the caller's free;
  the old code aborts with "free(): invalid pointer"); 952 passed.

- [x] **The input loop spun on a hung-up terminal** (2026-10-10, found
  by ctui-wm: a zone whose kitty went away first ran at 80 % CPU, and
  with logging on wrote 30 MB/s of "waiting" lines). At EOF read()
  returns 0 and leaves errno alone, and a hung-up tty reads as EOF;
  `ctui_input_loop()` then tested errno for EINTR and found the one an
  earlier interrupted select() (SIGWINCH, the hangup's SIGHUP) had left
  -- so it looped forever on a stdin that's always readable. errno only
  counts after a read that failed now. input_test 1 new (EOF with
  errno = EINTR beforehand, in a child with an alarm); 951 passed.

- [x] **A window's caption buttons** (2026-10-09, for ctui-wm's window
  frames drawn in the look). `CTUI_LOOK_GLYPH_MINIMIZE` (a bar on the
  baseline), `_MAXIMIZE` (a window, its title bar 2 px from an 8 px
  grid up) and `_RESTORE` (one in front of another, of the one behind
  only what shows), appended; with `CLOSE` a caption's three buttons
  are plain BUTTON controls. At 95's 16 x 14 they come out as its own
  8 px art. look_test 3 new (the art pixel for pixel); 950 passed.

- [x] **The sample under the pointer, a big graph** (2026-10-09, for
  ctui-wm's ctui-top: a graph's value on hover, a window-sized one).
  `ctui_look_graph_at(c, w, h, x)` (look/control.h): the index of GRAPH
  c's sample whose point is nearest pixel column x, -1 on the frame or
  left of the oldest -- graph_line()'s own spacing, so a caller never
  copies it. A GRAPH's `span` > 0: that many points across the well
  (a point every (w - 2) / span px) instead of one every tenth of the
  height, which on a tall graph left room for a few dozen; snapped to
  the most points the same step fits, so spans that look alike key
  alike. look_test 5 new; 944 passed.

- [x] **What can't be chosen is faint** (2026-10-09, for ctui-wm's
  looks, where it didn't show). A popmenu item that's OFF and a form's
  disabled row label are drawn in the dim colour *and* `CTUI_ATTR_DIM`
  (SGR 2): greyed in any terminal, and an app re-inking the text over a
  control it drew under it (ctui-wm's look) can tell "off" from a dim
  hint (a menu's keys, a label). popmenu_test, form_test 1 new each;
  939 passed in all; ctui-mus: 1228/0, its dumps identical.

- [x] **An upright meter, a graph's second line** (2026-10-09, for
  ctui-wm's ctui-top: NT Task Manager's performance page).
  `CTUI_LOOK_CTL_METER` taller than wide is Task Manager's usage meter:
  rows of LEDs from the bottom in two columns, all green (no amber/red
  zones, no peak). `CTUI_LOOK_CONTROL.samples2` (appended): a GRAPH's
  second series, as many as `samples`, a red line over the green one
  (Task Manager's kernel time; ctui-top's network sent), part of the
  picture's key; other kinds ignore it. A full graph's line now runs on
  to the well's left edge (toward the point past it, cut there; that
  point keys the picture too): on a tall graph a point every h / 10 px
  had left up to a step bare. look_test 8 new (the positional
  initializers completed); 937 passed in all.

- [x] **A level meter, a history graph, live images** (2026-10-09, for
  ctui-wm's apps in the look v3 step 4: ctui-audio's record meter,
  ctui-vms' CPU history). `CTUI_LOOK_CTL_METER`: value of max as LEDs in
  a black well (2 px each and a gap at 20 px high), green, the top 30 %
  amber, the top 5 % red in every look; span a held peak, CHECKED
  clipped (the last LED red); snapped to LEDs. `CTUI_LOOK_CTL_GRAPH`: NT
  Task Manager's history (black well, dim green grid, a bright green
  line through the samples, newest at the right); `samples` + `count`
  appended to `CTUI_LOOK_CONTROL`, keyed by the rows the shown points
  land on. `CTUI_DRAWN_LIVE` (drawn.h): a control whose pictures don't
  come back in one image id and two files of its own, painted and placed
  again (`ctui_icon_id_again()`) when the picture changes, the files
  removed by `ctui_drawn_live_free()` -- no file per picture piling up.
  look_test (11; the positional initializers there gained the two new
  fields); 929 passed in all.

- [x] **Pictograms for mail, feeds and trees; a bare control**
  (2026-10-09, for ctui-wm's apps in the look v3 step 3). Thirteen
  pictograms appended: `ENVELOPE`, `STAR`, `REPLY`, `FORWARDED`,
  `FOLDER` (1 of 1 open), `INBOX`, `SENT`, `DRAFTS`, `ARCHIVE`, `JUNK`,
  `TRASH`, `DOT` (a light in the accent, tinted by its user; 0 of 1 a
  ring) and `EXPANDER` (a tree's box, 1 of 1 a minus). Two template
  marks in picto.c's art: `+` (the dot's fill) and `|` (the plus's
  upright). `CTUI_LOOK_CTL_BARE`: nothing behind a control where the
  look would paint its panel (win95's face), for a pictogram in an app's
  list on that list's own background; dropped from the key where it
  changes nothing. look_test (4); 918 passed in all.

- [x] **Table headers, the cursor row and tabs asking the style's hook;
  a cell icon slot** (2026-10-09, for ctui-wm's apps in the look v3: the
  apps' tables, sidebars and tab rows in 95's chrome, ctui-files' file
  icons). Three kinds appended to `CTUI_CONTROL`, drawn under text:
  `HEADER` (a table column's title as a button, from its column to the
  next one's, the last to the table's edge; value = its sort, the ▾▴
  stay in the text), `TAB` (a bar's tab, value 1 the shown one; the │
  between tabs a gap then) and `SELECTION` (a table's cursor row or a
  sidebar's selection: the widget writes it in its plain colours and the
  hook colours it). `CTUI_TABLE.cell_icon`: something of the app's at the
  start of a cell (an icon), the text after the cells it took. Without a
  hook, or one that declines, all as before. table_test (5), tabs_test
  (3); 914 passed in all.

- [x] **A chip's glyph in its tint** (2026-10-08, for ctui-wm's menus: a
  submenu's ▶ on the selection's accent). `CTUI_LOOK_CTL_CHIP` keeps a
  `tint` now (`CTUI_LOOK_CTL_TINT` set, not `OFF`) and paints its glyph
  in it instead of the text role; with `under` the accent, a chip sits
  on a selection bar. Snap drops the tint of a disabled chip (greyed as
  before), so its key and pixels stay what paint makes. Untinted chips
  as they were. look_test (2); 906 passed in all.

- [x] **A bar's surface, a latched button, placements after a resize**
  (2026-10-08, for ctui-wm's bars in the look: a top bar, a dock and its
  taskbar buttons). `CTUI_LOOK_CTL_BAR`: the face, raised along the
  `sides` set (1 << top, right, bottom, left: the edges facing the
  screen; a flat look's a shadow line); only the sides tell two apart.
  `CTUI_LOOK_CTL_BUTTON` keeps `CHECKED` now: latched down, sunken with
  95's checker of the highlight over the face inside (a flat look's light
  face) -- the active window's taskbar button; its `span` is the px it
  keeps clear above and below (off a bar's edge, up to a quarter of its
  height). Appended to the kinds; a button's images as they were.
  Fixed: `ctui_screen_resize()` clears the terminal with `\e[2J`, which
  takes kitty's placements away, and `CTUI_DRAWN_UNDER` never put an
  unchanged one again -- a kitty resize left the controls under text
  gone until something moved (ctui-wm's padded zones, ctui-web's drawn
  toolbar). `ctui_screen_clears()` counts the clears; `_under_begin()`
  forgets what it had shown after one, so `_end()` puts every control
  again. look_test (10); 904 passed in all.

- [x] **`json/jsonedit`: a config edited in place** (2026-10-07,
  promoted from ctui-wm's `base/jsonedit`, its second user ctui-mus's
  layout editor). Set / remove a member at a path of keys (`"[N]"` an
  array's item), insert / swap array items: only that member's bytes
  change, comments and the rest of the file stay; each result parsed
  again and compared with the tree it should be, refused when not.
  `ctui_json_edit_write()` as a config writes JSON (short things on one
  line), `_load()` / `_save()` (a temp file renamed in, the old one kept
  as `.bak`, the mode kept). jsonedit_test (40). ctui-wm keeps its copy
  until it moves over.

- [x] **A popup menu: `widgets/popmenu`** (2026-10-07, for ctui-mus's
  right-click menus; ctui-wm's three app-local menus -- photo's and web's
  menubars, the tray's menuview -- are the same shape and can move to it).
  Opened at a cell, its submenus cascading beside their items, each level
  kept on screen (flipped left of / above its point when it won't fit,
  so the opening press's release lands on the frame's corner, never an
  item). Items: an `&` letter (underlined; "&&" an '&'), a key hint,
  act / arg, separator / off / checked / radio flags, a submenu. Keys
  (up / down wrapping and skipping what can't be chosen, Home / End,
  Right / Enter open a submenu, Left / Esc close a level, a letter
  chooses its one item or moves between several); the mouse (the pointer
  selects and opens a submenu, a release chooses -- press, drag,
  release works -- a press outside cancels). The frame goes to the
  style's hook as a `CTUI_CONTROL_FRAME`, else box drawing. Pure
  `_key()` / `_mouse()` returning NONE / REDRAW / CHOSEN / CLOSED as the
  dialog's, and event wrappers (source "popmenu"). popmenu_test (56).

- [x] **The table's and the tabs' right clicks** (2026-10-07, the same
  menus). A right click on the table's header returns
  `CTUI_TABLE_HEADER_MENU` with the column in `menu_col` (event
  "header_menu"); the sort is left alone. A right click on a tab returns
  `CTUI_TABS_MENU` with the item in `menu_item` (event "menu"), the
  selection left alone, so an app reacting to MOVED only isn't handed a
  selection it didn't show. table_test (1), tabs_test (2).

- [x] **The mouse in pixels: `ctui_mouse_pixels_enable()`** (2026-10-06,
  for ctui-wm's photo editor: a brush at the picture's pixels, not the
  cells'). Mode 1016 (SGR-Pixels) on top of whatever tracking is on,
  off again with it; `CTUI_MOUSE_EVENT_DATA.px/py` the pixel (kitty's
  0-based, negative or past the edge while a drag leaves the window),
  `row/col` derived from it by the cell size so hit tests stay as they
  are; kitty's leave report (256) resolves to nothing. Cell reports
  carry -1. `ctui_cell_px()` / `_set()` in core (the look's
  `ctui_drawn_cell_px()` now asks it). input_test (5).

- [x] **A marked table row filled: `CTUI_STYLE.mark_bg`** (2026-10-06,
  for ctui-mus's playlist selection). A style with a `mark_bg` (or its
  `CTUI_STYLE_MARK_BG` 24-bit colour) fills a marked row across in it,
  its text in `mark_fg`, as a selection; the cursor row stays the
  cursor's. `CTUI_COLOR_DEFAULT` (0, so every style made before) keeps
  marked rows as they were (only their text coloured). table_test (1).

- [x] **`CTUI_KITTY_IMAGE.z`** (2026-10-06, for ctui-mus's menu over its
  cover art). The image's z-index, passed to `ctui_gfx_kitty_display()`
  (and part of the skip-identical cache key); 0, the old fixed value,
  stays the default (over the text). Below `CTUI_GFX_KITTY_Z_UNDER_BG` a
  cell with a background of its own hides it, so a dialog drawn as cells
  covers a picture without taking it away.

- [x] **24-bit colours in `CTUI_STYLE`, a group box's rows** (2026-10-06,
  for ctui-mus's panels in the look). `CTUI_STYLE.rgb[CTUI_STYLE_SLOTS]`:
  per slot (`CTUI_STYLE_FG`, `_BG`, `_DIM`, `_TITLE`, `_SEL_FG`,
  `_SEL_BG`, `_MARK`, `_ERROR`) an optional `0xRRGGBB | CTUI_STYLE_RGB`,
  0 keeping the basic colour; `ctui_style_cell(st, fg, bg, ...)` makes
  the cell to write (an RGB fg over a basic bg keeps the terminal's
  background; an RGB bg takes the fg as RGB too, a basic one
  approximated). The table and the textview write through it so far (a
  row's own `row_fg` stays basic); entry, dialog, form and tabs keep
  their basic colours until an app needs theirs. Core:
  `ctui_widget_puts_cut_cell()` (`puts_cut` with a cell as the style).
  Look: `ctui_look_box_row(box, cols, r, rows, gap, gap_cols)`, the
  `CTUI_LOOK_CTL_BOX` for each row of a framed box (the place flags, the
  heading's gap on top), promoted from ctui-wm's appshell now that
  ctui-mus frames its panels as group boxes too. Tests: table_test (5),
  widget_test (1), look_test (3).

- [x] **A splitter control, `CTUI_LOOK_CTL_SPLITTER`** (2026-10-06, for
  ctui-mus's resizable panels). The bar between two panes, vertical when
  taller than wide: the face with three raised bumps across its middle
  (in the shadow without bevels), the face turning to the shadow while
  `PRESSED` (being dragged); `PRESSED` is the only state it keeps, so a
  hovered one shares the plain one's image. Appended to the kinds (their
  numbers unchanged). Five new assertions in `tests/look_test.c` (the
  snap invariant covers it too); 23 suites, 779 passed.
- [x] **Spanning rows in `CTUI_TABLE`** (2026-10-06, for ctui-mus's
  playlist: group headers over its track columns). An optional
  `row_span(ctx, row)`: a nonzero row is drawn as column 0's text across
  the whole width, in the style's `title_fg` (a `row_fg` still wins);
  the other columns aren't asked. For the cursor, marks, clicks and
  events it is a row like any other (the app decides what activating it
  does, e.g. collapsing the group). Four new assertions in
  `tests/table_test.c`; 23 suites, 774 passed.
- [x] **JSON and the look, promoted from ctui-wm** (2026-10-05, ctui-mus
      the second app wanting them: its overhaul draws its controls in
      ctui-wm's look and reads its config as JSON). Two new directories
      beside `core/` and `widgets/`, included by path like the widgets
      (`"json/json.h"`, `"look/drawn.h"`), not through `ctui.h`:
      `src/json/` -- `buf` (a growable string, `CTUI_BUF`) and `json`
      (`CTUI_JSON`: a DOM parser for hand-edited configs, comments and
      trailing commas allowed, key order kept, positions kept for
      editing in place; a writer that reads back equal). `src/look/` --
      `look` (colour roles + shape parameters, the built-ins win95 / nt
      / ...), `lookconf` (a config's `"look"` from JSON), `paint` (the
      primitives), `control` (`CTUI_LOOK_CONTROL`: sliders, levels,
      checks, toggles, buttons, chips, scrollbars, fields, frames,
      panels, boxes as pure functions of their state and a box in device
      pixels; named `LOOK_` beside the style hook's `CTUI_CONTROL`),
      `picto` (16 / 24 px pictograms in roles), `filter` (period filters
      for icons), `resample` (area resampling), `png` (an RGBA writer on
      core's DEFLATE), `icon` (images by path as Unicode placeholders,
      an LRU of ids, a prepare hook) and `drawn` (a control's PNG cached
      by its key in `ctui_drawn_dir()`, placed and shown in cells, or
      under the text; the text glyphs without a look or kitty). The
      cache dir is a setting now (default `$XDG_RUNTIME_DIR/ctui`;
      ctui-wm sets its runtime dir). Moved with their tests:
      `json_test.c` (44), `look_test.c` (171; ctui-wm keeps its
      icon-theme part). The code is ctui-wm's as it was, renamed
      `ctui_wm_` -> `ctui_` (`CTUI_LOOK_*` for the look's kinds).
- [x] **A run loop inside a handler** (2026-10-04, for ctui-wm's browser:
      a page script's `alert()` / `confirm()` / `prompt()` return the
      user's answer, so the script waits in its call while the app keeps
      drawing and handling input). `ctui_app_run_until(app, screen,
      tick_ms, &done)`: `ctui_app_run()`'s body as `loop()`, run until
      `*done` or a quit; a quit (or ESC with `quit_on_esc`) inside it
      sets `quit_requested`, so the outer run ends too. Tested in
      `input_test.c` (answered: the handler goes on; a quit inside: both
      end).
- [x] **Controls drawn under text; render hooks** (2026-10-03, for
      ctui-wm's apps: buttons, drop-downs, text fields, group boxes and
      dialog frames drawn in its "look"). `CTUI_CONTROL` gains the kinds
      that carry text -- `BUTTON`, `CHOICE`, `FIELD`, `GROUP`, `FRAME` --
      which a hook draws *under* the cells (kitty: `ctui_gfx_kitty_put()`
      below the text); when it takes one the widget writes its text plain:
      a form's button and choice without `[ ]` / `‹ ›` (a choice's field
      as wide as its widest option, clicks in it stepping), a heading as
      a group over its rows (`label` / `label_cols`: the opening its
      heading sits in), a dialog's frame without box drawing and its
      buttons without `sel_bg` (focus is the control's), an entry's text
      over a field (its cursor cell keeps `sel_bg`). A hook that declines
      (or none) leaves every glyph as before. `CTUI_APP.render_begin` /
      `rendered` / `render_end` (+ `render_arg`): called as a frame
      starts, after each widget `ctui_widget_dispatch_render()` draws
      (nested ones first) and once the frame is in the compositor -- for
      an app keeping placements across a frame's widgets (one drawn over
      by a later widget goes). Tested in `form_test.c`, `dialog_test.c`,
      `widget_test.c`.
- [x] **A mouse's side buttons** (2026-10-03, for ctui-wm's browser:
      back / forward on the mouse): SGR reports buttons 8-11 as 128-131,
      and `resolve_mouse()` read only their low bits -- the back button
      came out as a left click, forward as a middle one.
      `CTUI_MOUSE_EVENT_DATA.button` is now `CTUI_MOUSE_BUTTON_BACK` (3)
      / `CTUI_MOUSE_BUTTON_FORWARD` (4) for them, 5 and 6 for 10 and 11,
      in presses, releases and drags; 0-2 unchanged, so handlers testing
      `button != 0` or a range keep working. Tested in `input_test.c`.
- [x] **Kitty animations** (2026-10-02, for ctui-wm's web pages: an
      animated GIF / WebP): kitty plays an image's frames itself, but
      nothing here sent them. `ctui_gfx_kitty_frame_file(id, path, gap)`
      adds a frame to an image `ctui_gfx_kitty_place_file()` placed (a
      whole one from a PNG by path: `a=f,t=f,f=100,z=gap`; a gap of 0
      leaves z out, kitty's 40 ms -- a negative one would be gapless),
      `ctui_gfx_kitty_animate(id, first_gap)` sets frame 1's gap and runs
      them for ever (`a=a,r=1,z,s=3,v=1`); batched after the placement.
      `ctui_kitty_gfx_check()` checks an `a=f` with data as the
      transmission it is. Tested in `kitty_protocol_test.c`;
      `tools/check_kitty_protocol.py` still agrees (521 commands, kitty
      0.49.1), and kitty's own parser took a placement, a frame and the
      control (two frames, gaps 120 / 90, running).
- [x] **Kitty placements under text** (2026-10-01, for ctui-wm's web
      pages: their buttons and text fields drawn in its "look" with the
      label still text): a placeholder cell can't hold text, and
      `ctui_gfx_kitty_display()` sends pixels every time.
      `ctui_gfx_kitty_put()` places an image the terminal already holds
      (`ctui_gfx_kitty_place_file()`'s) at a cell, scaled, at a z-index
      (`a=p,i,p,c,r,z,C=1`), `ctui_gfx_kitty_unput()` takes one placement
      away (`d=i` with its `p`: the image stays); batched like every kitty
      escape. `CTUI_GFX_KITTY_Z_UNDER_BG` names kitty's INT32_MIN/2: below
      it an image is drawn under cells with a background, so only cells
      left on the default one show it. Tested in `kitty_protocol_test.c`
      (the escapes, what's refused); `tools/check_kitty_protocol.py`
      agrees (521 commands, kitty 0.49.1). Seen in kitty: ctui-wm's
      ctui-web draws a page's controls that way.
- [x] **A control hook in the style** (2026-09-30, for ctui-wm's apps:
      their controls drawn as pixels from its "look", like its panels'):
      the app widgets drew their controls as glyphs with no way in.
      `CTUI_STYLE` gains `control` (+ `control_arg`), a
      `CTUI_CONTROL_DRAW` asked before a form's toggle (3 cells) and
      slider (its bar) and a dialog's progress bar are drawn: a
      `CTUI_CONTROL` (kind, value of max, focused, disabled) over the
      cells the glyphs would take, so clicks and drags don't change.
      Non-zero = drawn; 0 (or no hook, the default) = the glyphs as
      before. Tested in `form_test.c` (what is asked, that a drawn
      slider takes clicks alike, declining per control) and
      `dialog_test.c`.
      Then `ctui_table_column_span()` (table.h, the render's own column
      layout made public): an app drawing a control of its own over a
      cell -- a volume bar in a row -- needs where the cell is.
      Then scrollbars (`widgets/scrollbar.h`): a table or textview
      holding more than it shows gives its last column to one when the
      style has a control hook (without one: nothing changes). The hook
      is asked for `CTUI_CONTROL_SCROLLBAR` (first shown of total, `span`
      showing, down `rows` cells: `CTUI_CONTROL` gained both); declined,
      it is `│` with a `┃` thumb. A drag on the thumb scrolls with it
      (on past the widget's edges until the release), a click beside it
      pages; a table's cursor keeps its line of the view. Wrapped text
      counts rows (every row once per text and width, the rows above the
      view kept up as it moves). `ctui_table_width()`: the columns' share
      for an app drawing over a cell. `CTUI_CONTROL` initializers are
      designated now (the struct grows). Tested in `table_test.c` and
      `textview_test.c`.

- [x] **Frames and input without a terminal** (2026-09-29, for ctui-wm's
      keyboard OLED: widgets drawn into a 128x40 display, later driven
      from a socket): `screen.c` wrote escapes to stdout and `input.c`
      read stdin, so an app could only live in a terminal.
      `ctui_screen_set_sink()` hands a screen's frames to a callback
      instead (cells + the frame it took before; only changed frames; -1
      retries; no terminal writes on resize), and
      `ctui_input_set_source()` swaps stdin for an fd + non-blocking
      `next()` producing events (buffered ones before each wait; fd -1 =
      timers/watches/ticks only; its end ends the loop). The terminal
      stays the default and its path is unchanged. Tests: screen_test
      (the sink: first/unchanged/refused frames, resize, back to the
      terminal), input_test (the source, timers and ticks with it, and
      `ctui_app_run()` with both: no stdout at all).
- [x] **An io watch added mid-dispatch got the old fd's readiness**
      (2026-09-28, found by ctui-wm's ctui-git: a finished `git clone`'s
      done-handler started `git log`, whose stderr pipe got the clone's
      just-closed fd number; the new watch was dispatched in the same
      round with `data->ready` meant for the old fd, and its blocking
      `read()` hung the app -- git log was blocked writing stdout nobody
      read). `ctui_io_dispatch()` now walks only the watches there when
      `select()` ran (newcomers are appended, nothing is swept until the
      dispatch ends), so a newcomer waits for its own readiness. Test:
      input_test `test_io_fd_reuse`.
- [x] **Text attributes** (2026-09-28, for ctui-wm's markdown view):
      `CTUI_CELL` had colours only. It now carries `attr`, bits
      `CTUI_ATTR_BOLD/DIM/ITALIC/UNDERLINE/STRIKE` (0 = plain; the byte
      fits the struct's padding, still 16 bytes). The flush diffs it with
      the colours and, where it changes, starts that run's SGR with a
      reset and the new attributes (`\x1b[0;1;4;31;49m`), so a run costs
      one escape as before; plain cells after styled ones get `0;` only.
      `ctui_widget_putc_cell()`/`puts_cell()` draw with a whole cell as
      the style (any colour mode + attributes); every other put, the
      screen's putc and both clears write attr 0. Tests: screen_test
      (the escapes, an attribute-only change redraws, putc/clear reset),
      widget_test (puts_cell/putc_cell, wide glyphs, clears).
      OSC 8 hyperlinks left for later (a per-cell link id).

- [x] **kitty's replies are read, not typed** (2026-09-28): the input
      parser had no APC branch, so a kitty graphics reply (ESC _ G ...
      ST) would have arrived as Alt+_ and then its text as keys; only
      q=2 everywhere kept replies away, which also hid every refusal.
      `ctui_input_loop()` now reads an APC to its ST and hands a G reply
      to gfx.c, which logs a refusal at E_WRN (the same one repeated only
      as the count doubles) and an OK at E_DBG; the graphics commands go
      out with q=1 (errors only), so kitty's state-dependent refusals (an
      unknown id, a file it may not read, a full cache) show in ctui.log.
- [x] **Kitty escapes from a builder that knows kitty's rules**
      (2026-09-28, ctui-wm's "kitty as the spec"): every graphics escape
      was a hand-written snprintf, and nothing stopped a command kitty
      refuses -- silently, under q=2. `core/kitty.h` has a typed command
      (`CTUI_KITTY_GFX`, a field per key; `CTUI_KITTY_DND` for OSC 72)
      and an encoder that names kitty's refusal instead of emitting:
      flags outside their set, an id and a number together, raw data of
      the wrong size (with kitty's 10/1024 spare bytes), a side past
      10000, a t=f/s name past 2048 bytes (`ctui_gfx_kitty_place_file()`
      allowed 4096) or a shm name without `/`, a virtual placement with a
      parent, a self-parent, INT32_MIN (kitty negates it). gfx.c's probe,
      display (both transports), painted image, delete and place_file go
      through it; keys come out in kitty's order, zeros omitted.
      `tools/check_kitty_protocol.py`: the key tables match kitty's
      `gen/apc_parsers.py`, and 3000 random commands plus every refusal
      through kitty 0.49.1's own parser agree (it found kitty never
      replies to "Image too large": the reply is keyed to a load that
      hasn't started).
- [x] **Column widths from kitty's rules, not libc** (2026-09-28, found
      from ctui-wm): `ctui_utf8_cpwidth()` asked libc `wcwidth()`, which
      disagreed with kitty on ~57k codepoints (glibc 2.42: newer CJK and
      emoji unprintable, emoji-presentation bases like U+261D narrow,
      soft hyphen and format characters 1, Hangul vowel jamo 0; musl's
      tables are older still), each shifting the rest of its row. Now a
      range table generated from the Unicode 17.0.0 data with kitty's
      rules (`core/utf8_props.h`, binary search;
      `tools/gen_utf8_props.py`, `--check` for drift), checked against
      kitty 0.49.1's own `wcwidth` for all 1,114,112 codepoints by
      `tools/check_widths.py` (the only special case: NUL, which kitty's
      table calls 0 but its draw path skips; ctui sends U+FFFD). The
      lazy `setlocale(LC_CTYPE, "C.UTF-8")` went with it. The flush now
      also sends noncharacters (U+FDD0..FDEF, U+xFFFE/xFFFF) as U+FFFD:
      kitty draws nothing for them.
- [x] **Grapheme clusters** (2026-09-28, with the widths): ctui dropped
      zero-width codepoints and laid out the rest one per cell, so a
      flag (two regional indicators) or 👍🏽 (a skin tone modifier is
      itself wide) took 4 columns where kitty draws 2, Hangul jamo and
      Prepend sequences drifted too, and a decomposed é (NFD file names)
      lost its accent. Now strings go through `ctui_utf8_cluster()`:
      UAX #29 segmentation as kitty does it (its properties in the same
      generated table, 980 ranges), the width rules of kitty's
      `draw_combining_char()` (VS16/VS15 on the codepoint before them,
      SARA AM, a cell once wide stays "multicell"), a multi-codepoint
      cluster interned (hash table, never shrinks) and stored in
      `CTUI_CELL.ch` as `CTUI_CELL_CLUSTER | index` -- no struct change,
      equal clusters compare equal. Zero-width codepoints UAX #29 doesn't
      join (ZWSP, soft hyphen, a mid-string Prepend) are dropped rather
      than glued on as kitty would: kitty then pairs regional indicators
      differently after them. Control characters are clusters of their
      own. entry, textview and `ctui_util_wrap()` step by cluster; the
      flush buffer grows when clusters outrun its per-cell budget.
      `tools/check_widths.py` draws what ctui sends through kitty's own
      Screen: all GraphemeBreakTest.txt sequences and 200k random mixes
      of tricky codepoints give kitty's cells exactly ctui's clusters.
      Known limit: clusters don't span separate puts calls (a lone
      regional indicator written next to another is two cells to ctui,
      one flag to kitty).
- [x] **Kitty images painted in place** (2026-09-27, for ctui-wm's
      visualizer and ctui-audio's lanes): `CTUI_GFX_KITTY_IMAGE`
      (`ctui_gfx_kitty_image_new/begin/commit/free`, gfx.h). Every
      `ctui_gfx_kitty_display()` frame deflates the pixels, then
      `shm_open`s, sizes, maps, copies into and unmaps a new segment;
      here the caller paints straight into a mapped shm object and a
      frame is one `link(2)` of it under a fresh name in `/dev/shm`
      (where glibc and musl keep `shm_open()` objects), sent raw as
      `t=s`. kitty reads a `t=s` object in full before it `shm_unlink`s
      the name (kitty/graphics.c, 0.49), so `st_nlink` back to 1 means a
      buffer may be painted again: three rotate, `begin()` returns NULL
      while all are unread (the caller skips the frame), a buffer unread
      for 2 s is taken back, `keep` repaints over the last frame. Falls
      back to one heap buffer + `ctui_gfx_kitty_display()` without `t=s`
      or when `link()` fails; `ctui_gfx_kitty_shm_reap()` also unlinks
      the live images' names. ctui-wm's visualizer on it: 0.75 -> 0.17 %
      of a core while playing (kitty's side unchanged). Tested in
      `kitty_protocol_test.c`, with the test playing the terminal
      (reads by name, unlinks).

- [x] **`ctui_log()` before `ctui_log_init()`** (2026-09-27, found by
      ctui-wm's `check`, which logged from a helper without a compositor
      before starting ctui): it called the logger's `log_entry` through a
      NULL pointer. Now it drops the line and returns 0, as `ctui_logf()`
      already did (its verbosity check reads 0 then). Tested in
      `log_test.c`.

- [x] **Internal globals prefixed** (2026-09-27, found by ctui-wm's
      apps): the three statics `src/core/` shares across its files
      (`ctui_internal.h`) were plain `g_app`, `g_gfx_mode` and
      `g_resize_pending` -- external symbols in every binary linking
      ctui, so an app's own global of the same name (ctui-files had a
      `g_app`) failed to link with a duplicate definition. Now
      `ctui_g_app`, `ctui_g_gfx_mode`, `ctui_g_resize_pending`; no API
      change (nothing outside `src/core/` and the tests names them).
      The old logger functions (`init_logger`, `shutdown_logger`,
      `logger_set_buffered`, `logger.h`) stay unprefixed: public API.

- [x] **OSC input** (2026-09-27, for ctui-wm's file manager, which takes
      and starts drags through kitty's drag and drop protocol, OSC 72):
      `CTUI_OSC_EVENT` (source `"input"`, appended before `DUMMY`) with
      `CTUI_OSC_EVENT_DATA`: the number before the first `;` (`-1` when
      there is none), the body after it (NUL-terminated, static until the
      next input event), its length, and `truncated` past `CTUI_OSC_MAX`
      (16 KiB; the rest is read and dropped). ESC `\` or BEL end one; a
      body that stops arriving within the sequence timeout comes back as
      `CTUI_KEY_NONE`. Before, `ESC ]` decoded as alt+`]` and the body as
      keypresses. Apps write their OSC requests themselves (`write()` to
      stdout, as the kitty graphics code does). Tested in `input_test.c`.

- [x] **Function keys** (2026-09-26, for ctui-wm's file manager: F2
      renames, F7 makes a folder, the keys GUI file managers taught):
      `CTUI_KEY_F1`-`CTUI_KEY_F12`, contiguous (`CTUI_KEY_F1 + n - 1`),
      appended after `BACKTAB`. Decoded from SS3 P-S (F1-F4 bare), CSI
      `1;mP`-`S` (F1-F4 with modifiers; a first param other than 1 stays
      NONE, so a cursor position report can't pass for F3), and CSI
      `11-15`, `17-21`, `23`, `24` `~` (the VT220's numbering, gaps at 16
      and 22), with the usual modifier param. Tested in `input_test.c`.

- [x] **Handing the terminal to a child** (2026-09-26, for ctui-wm's file
      manager, which runs `$EDITOR` in its own terminal when there's no
      desktop to open a tab in): `ctui_suspend()` leaves the alternate
      screen, turns mouse/focus/kitty-keys off (their flags kept) and
      restores the original termios; `ctui_resume()` restores raw mode
      (kept from `ctui_init()`), the alternate screen and those modes, and
      sets `g_resize_pending`, so the loop's next event is a resize: the
      same path a real `SIGWINCH` takes, which reallocates, clears the
      terminal and redraws every cell -- at whatever size the terminal has
      now. `ctui_shutdown()` shares the modes-off sequence. Verified in a
      pty: the gallery's `v` opens its text in `$PAGER`.

- [x] **The log's path** (2026-09-26, for ctui-wm's apps: a file manager's
      cwd is the user's directory, where a `ctui.log` doesn't belong):
      `ctui_log_set_path(path)` before `ctui_init()` picks the file
      `ctui_log_init()` opens; NULL (or never calling it) keeps
      `ctui.log` in the cwd. Tested in `log_test.c`.

- [x] **App widgets** (2026-09-26, for ctui-wm's built-in apps --
      `ctui-files`, `ctui-settings`, `ctui-vms` -- and the text input its
      launcher and prompt popups each carried): six widgets that share
      one theme struct and one shape.
      - `CTUI_STYLE` (`widgets/style.h`): fg, bg, dim, title, selection,
        mark and error colours; every app widget takes `const CTUI_STYLE
        *style`, NULL = `ctui_style_default`, so an app themes them all in
        one place.
      - The shape: each widget's state is a plain struct the app owns; a
        pure `ctui_X_key()` / `ctui_X_mouse()` returns what happened
        (`CTUI_TABLE_MOVED`, `CTUI_FORM_CHANGED`, ...), so an app with
        several panes routes input itself (one handler, the focused
        pane's function); `ctui_X_handle_keypress/_mouse()` wrap them for
        the registry and emit `CTUI_VALUE_CHANGED_EVENT` with the action
        as `value` ("moved", "activate", "changed", ...) and the row/item
        in `enabled`.
      - `CTUI_ENTRY` (`entry.h`): a one-line input over a caller-owned
        buffer, shell keys (words, ctrl+w/u/k/a/e, ctrl/alt+backspace),
        scrolled to the cursor (a block over its glyph), secret mode
        (dots), placeholder; freed bytes are zeroed. Named "entry"
        because `ctui_input_*` is core's read loop. `ctui_entry_draw()`
        embeds it in other widgets (form rows, dialogs).
      - `CTUI_TABLE` (`table.h`): columns (fixed or sharing the rest,
        right-aligned numbers), a header with the sort column's ▴/▾,
        cursor, scroll, marks (space/insert), per-row fg. Rows come from
        a `cell(ctx, row, col, scratch, cap)` callback, called only for
        the rows on screen: a 100 000-entry directory costs a screenful.
        Sorting stays the app's (a header click reports SORT).
      - `CTUI_DIALOG` (`dialog.h`): a centred modal box -- title, wrapped
        text, an optional entry, an optional progress bar, buttons;
        closes on a pick or Esc. Modality is the app's routing (the
        registry can't stop a key).
      - `CTUI_TEXTVIEW` (`textview.h`): read-only text indexed by line
        once; word-wrapped (long words cut) or unwrapped with a sideways
        scroll; tabs to 8, control bytes as '?', CRLF handled; End walks
        up from the last row instead of down from the view.
      - `CTUI_FORM` (`form.h`): settings rows -- heading, entry, toggle,
        choice, slider (click + drag), button; focus skips headings and
        disabled rows; sliders share one bar width so they line up.
      - `CTUI_TABS` (`tabs.h`): a sidebar (vertical, with headings) or a
        tab bar (scrolled to the selection).
      - Core additions they needed: `ctui_util_wrap()` (one word-wrapped
        line of a string: its byte length and where the next starts, no
        copying) and `ctui_widget_puts_n()` (puts of a byte range), both
        generic.
      - `examples_apps/gallery`: all six in one app (sidebar -> form /
        table / text pages, dialogs over the table), routed by one
        handler. Verified in a pty and under ASan/UBSan. Tests:
        `entry_test`, `table_test`, `dialog_test`, `textview_test`,
        `form_test`, `tabs_test`, plus wrap in `util_test` and puts_n in
        `widget_test`.
      - Promoted straight to `src/widgets/` rather than staged: ctui-wm
        already carried two text inputs, and its three apps need the rest
        (PLAN.md phase 12 there).

- [x] **ctui_init() no longer sits out the kitty shm probe** (2026-09-25,
      found timing ctui-wm's Alt+Tab popup: 250 of its ~330 ms from launch
      to first frame were `ctui_init()`): `ctui_gfx_kitty_probe_shm()`
      read until its 250 ms deadline even after kitty's reply had come
      in, so every ctui app on kitty started 250 ms late. It now stops as
      soon as the reply is complete (`ctui_gfx_kitty_apc_complete()`, a
      gray-box helper next to `apc_span()`); a terminal that never
      replies still waits the timeout out. Tests in
      `kitty_protocol_test.c`, the probe itself against a pty playing the
      terminal (instant reply, a reply in two pieces, no reply).

- [x] **Cutting text with an ellipsis** (2026-09-25, for ctui-wm, whose
      widgets each carried the same "cut to width" helper and cut media
      titles, network names etc. mid-word with no sign of it):
      `ctui_widget_puts_cut(widget, comp, row, col, str, width, fg, bg)`
      writes `str` cut to `width` columns; a string that doesn't fit ends
      in "…" (U+2026, one glyph, one column) right after its last visible
      glyph (spaces before the cut dropped: "Doku…", not "Doku …"), never
      splitting a wide glyph. Returns the columns written, so the caller
      can place what follows. Unlike `ctui_util_truncate_str()` it works
      on the way out rather than in place, so a 3-byte "…" never needs
      room in the caller's buffer. Tests in `widget_test.c`.

- [x] **Drag tracking for the mouse** (2026-09-25, for ctui-wm's volume
      and brightness sliders, which should follow click+drag):
      `ctui_mouse_enable()` takes `CTUI_MOUSE_TRACK_DRAG` (xterm's 1002,
      motion reported only while a button is held) next to
      `CTUI_MOUSE_TRACK_CLICKS` (0) and `CTUI_MOUSE_TRACK_ANY` (1, 1003),
      the old values unchanged. The terminal keeps one tracking mode (a
      later `?1002h` replaces an earlier `?1003h`), so the function now
      only ever raises it: a widget asking for clicks or drag after
      another asked for any motion no longer narrows it, and repeat calls
      write nothing. `ctui_shutdown()` also resets 1002. Tests in
      `input_test.c` (the sequences written, a drag report).

- [x] **Modified Enter/Tab/Backspace** (2026-09-24, for ctui-wm's
      launcher, where Enter / shift+Enter / ctrl+Enter do different
      things): the legacy encoding sends `\r` for all three.
      `ctui_kitty_keys_enable()` pushes the kitty keyboard protocol's
      "disambiguate" flag (`CSI > 1 u`, popped by `ctui_shutdown()` with
      `CSI < u`), and the decoder turns `CSI code;mods u` into the event
      the legacy bytes would have given: 13 ENTER, 9 TAB (shift: BACKTAB),
      27 ESC, ctrl+letter its control byte without the CTRL bit, anything
      else a CHAR with mods; kitty's private-use codes (keypad, media keys)
      are `CTUI_KEY_NONE`. Lock-key bits (caps/num lock) are masked off.
      So an app that turns it on keeps working unchanged and only gains
      mods. Checked against kitty 0.48.2's own encoder
      (`encode_key_for_tty`): shift+Enter `CSI 13;2u`, ctrl+Enter
      `CSI 13;5u`, Esc `CSI 27u`, ctrl+c `CSI 99;5u`. Tests in
      `input_test.c`.

- [x] **Multi-row Kitty placeholder images** (2026-09-23, for ctui-wm's
      `art` widget, a picture filling a whole zone):
      `ctui_widget_put_kitty_placeholder()` takes a `rows` argument and
      draws a cols x rows block. `CTUI_CELL` got a `kitty_row` byte
      (image row + 1, fits in the struct's existing padding), and
      `ctui_screen_flush()` writes kitty's row diacritic after such a
      placeholder (`ctui_gfx_kitty_diacritic()`, the first 255 entries of
      kitty's `rowcolumn-diacritics.txt`). No column diacritic: kitty
      counts columns up from the placeholder to the left, so the block's
      left edge has to be visible. One-row calls are byte-identical to
      before. Tests in `widget_test.c` and `screen_test.c`.

- [x] **Kitty images as text cells** (2026-09-23, for ctui-wm's tray,
      window list and dock icons, where icons and labels share a row):
      `ctui_gfx_kitty_place_file()` has kitty load a PNG by path
      (`a=T,U=1,f=100,t=f`, a virtual placement), and
      `ctui_widget_put_kitty_placeholder()` shows it as U+10EEEE cells
      whose 24-bit fg is the image id (kitty's Unicode placeholders).
      Needed a new cell mode, `CTUI_COLOR_MODE_RGB_FG` (truecolor fg,
      basic bg: an RGB cell would force an explicit background under a
      transparent icon), with `ctui_widget_putc_rgb_fg()`. The existing
      `gfx_render`/`ctui_gfx_kitty_display()` path stays for whole-widget
      pixel content; this one needs no after-flush pass or delete
      bookkeeping. One row per image. Verified in kitty 0.48.2 (ctui-wm's
      zones); tests in `screen_test.c`, `widget_test.c`,
      `kitty_protocol_test.c` (the escape's wire format).

- [x] **Focus events** (2026-09-23, for ctui-wm's tray menu popup,
      which closes when the user clicks outside it):
      `ctui_focus_enable()` turns on the terminal's focus reporting
      (DECSET 1004, turned back off by `ctui_shutdown()`), and the
      input decoder turns a bare `CSI I`/`CSI O` into
      `CTUI_FOCUS_EVENT` (source `"input"`, `CTUI_FOCUS_EVENT_DATA.
      focused`). `CSI I` with parameters stays an unknown sequence.
      Verified in kitty 0.48.2: an os-panel (layer-shell surface) gets
      `CSI O` when the user clicks another window. Tests in
      `input_test.c`.

- [x] **ctui-wm prerequisites** (see `~/Projects/ctui-wm/PLAN.md`,
      Phase 1): UTF-8 cells/strings, fd watches + timer-deadline
      wakeups, `quit_on_esc`/`ctui_app_quit()`, SGR mouse +
      `ctui_widget_contains()`, weighted/pinned `CTUI_SPLIT` children,
      and `ctui_event_unregister()`/`ctui_timer_cancel()`/
      `ctui_io_unwatch()`, all safe to call mid-dispatch (tombstone +
      sweep once the outermost dispatch returns). Also fixed along the
      way: multi-byte escape sequences (Delete, PgUp, Home, ctrl+arrow,
      ...) used to be read as exactly two bytes after ESC, leaking their
      tail as stray `CTUI_KEY_CHAR`s, and an unrecognised sequence
      resolved to `CTUI_KEY_ESC`, which quit the app. New tests:
      `tests/utf8_test.c`, `tests/input_test.c` (drives the real
      `select()`/`read()` path through a pipe swapped in for stdin, so
      input decoding is now covered headlessly), plus unregister/cancel/
      weights cases in the event/timer/split tests.
      `tools/pty_harness.py` now decodes UTF-8 by column width (wide
      glyphs take 2 columns) and skips APC/OSC strings, so its `dump`
      grid matches a real terminal for non-ASCII output and Kitty-mode
      apps; `raw` prints UTF-8 instead of U+FFFD per non-ASCII byte.
- [x] `src/ctui.c`/`src/ctui.h` split into `src/core/`, one `.c`/`.h`
      pair per subsystem (`screen`, `compositor`, `widget`, `event`,
      `app`, `group`, `split`, `term`, `input`, `log`, `util`, plus a
      shared `cell.h`). `src/ctui.h` is now a thin aggregator that
      `#include`s every `core/*.h` in dependency order, so apps/widgets
      are unaffected — they still only ever `#include "ctui.h"`.
      Cross-file statics that used to be plain file-scope globals in
      the monolithic `ctui.c` (`g_app`, `g_resize_pending`) now live
      behind `extern` declarations in a private `src/core/
      ctui_internal.h`, included only by `core/*.c` files. Confirmed
      warning-free build (`make all`), all `make test` assertions still
      pass, and a `pty_harness.py` smoke run of `ctui-demo` renders
      identically to before.
- [x] Include guard renamed from `CTUI` to `CTUI_H` (avoid future
      macro/type name collisions).
- [x] Vtable function pointers changed from empty-paren
      (`int (*init)();`) to explicit `(void)`/typed signatures for
      proper argument type-checking.
- [x] Compositor + per-widget clipping landed — widgets write through
      `ctui_widget_putc()`/`ctui_widget_puts()`, which reject writes
      outside a widget's own `w`/`h` or past the compositor's bounds,
      so one widget can no longer scribble into a neighbor's region.
- [x] First reusable widgets, split into `src/widgets/`: `border`
      (filled-block by default, with optional distinct corner glyphs),
      a generalized `label` (centers text both ways), `menu`,
      `status`, and `debug_info` — each its own `.c`/`.h` pair,
      decoupled from the core engine and, after the event-registry
      rework, from each other.
- [x] Two general-purpose string-layout utilities:
      `ctui_util_center_h()` and `ctui_util_truncate_str()`.
- [x] Terminal resize handling: `SIGWINCH` → reallocation → per-widget
      `layout()` re-run → event dispatch, all automatic once a widget
      opts in by providing a `layout()` callback.
- [x] Event system replaced: from "every widget's `on_event()` sees
      every event and decides for itself" to a central
      `(source, type) -> handler` registry.
- [x] `CTUI_SPLIT` sub-compositor utility added, alongside `CTUI_GROUP`.
      Demo's main area now hosts a split with `menu` and `debug_info`
      as children; `menu`'s items are independently toggleable
      (`CTUI_MENU_ITEM.enabled`, styled the same as the selected item),
      and toggling "debug info" opens/closes the split's second pane —
      driven entirely by an event handler reacting to
      `CTUI_VALUE_CHANGED_EVENT_DATA.enabled`, no direct coupling to the
      menu's internals.
- [x] Fixed stale-content bug: a widget that moved, shrank, or got
      hidden between frames (first caught via the split opening/closing)
      would leave its old drawn content behind forever, since nothing
      else ever re-touched those compositor cells. Root cause was
      `ctui_app_render()` never resetting the compositor between
      frames; fixed with `ctui_compositor_clear()`, called once per
      render pass before any widget draws.
- [x] `examples_apps/` added, `demo.c` moved in as `examples_apps/demo/
      main.c`. Two new apps: `clock` (a ticking clock widget, currently
      staged in `examples_apps/clock/widgets/`, not yet promoted to
      `src/widgets/`) and `file_browser` (a scrollable, navigable
      directory listing via a new `CTUI_LIST` widget, same staging
      status, currently in `examples_apps/file_browser/widgets/`) — the
      long-standing "simple clock widget" Next-up item below, done.
- [x] `CTUI_TICK_EVENT` / `ctui_app_run(..., tick_ms)`: apps can now
      redraw on a timer, not just on keypress/resize (needed by `clock`).
      See Architecture above.
- [x] `calculator` example app added (`CTUI_DISPLAY` readout + a keyed
      grid of buttons), with its 4-function engine kept entirely free of
      `ctui.h` — `calc.h`/`calc.c` know nothing about widgets or events;
      `main.c` is a thin translation layer mapping grid presses to
      `CALC_TOKEN`s and copying `CALC_RESULT.text` back into the display.
      The grid itself started as an app-local `CTUI_KEYPAD`, then was
      generalized into `CTUI_GRID` (rows x cols of navigable, keyable
      cells; arrows + Enter, or type a cell's shortcut char directly) and
      promoted straight to `src/widgets/` on request — the only widget so
      far promoted before a second app needed it, rather than through the
      usual staging-in-`examples_apps/*/widgets/`-first path.
- [x] Demo's `"vm stats"` menu placeholder renamed to `"dump palette"` and
      given real behavior: a new app-local widget,
      `examples_apps/demo/widgets/dump_palette.c` (staged, not yet
      promoted — only demo needs it so far), renders every basic ANSI
      color as a filled swatch in the fewest rows (>=2) that evenly divide
      the color count into columns (3x3 for the current 9 colors), each
      swatch's name centered on top in default fg/bg so it stays legible
      regardless of the swatch's own color. Reveals below the menu the
      same way `"debug info"` already did, via a generalized
      `main_split_handle_panel_toggle()` (replacing the old
      `main_split_handle_debug_toggle()`) that lets `"debug info"` and
      `"dump palette"` share the split's one optional second-pane slot —
      toggling one on swaps it into `split->children[1]`; toggling one off
      only closes the pane if it's the one currently occupying that slot.
      Two file-scope pointers (`debug_info_widget`/`dump_palette_widget`)
      let the handler identify which built widget a toggled label
      corresponds to, since it only receives the split widget itself as
      `self` — same single-module-state pattern `ctui.c` already uses for
      `g_app`.
- [x] Headless C testing added: `ctui_init()` split into `ctui_log_init()`
      (logger only) + the existing tty setup, and `ctui_screen_resize()`'s
      `\x1b[2J` terminal-clear guarded behind `isatty(STDOUT_FILENO)` — it
      was unconditional before, which spammed a raw escape sequence into
      stdout whenever `ctui_app_resize()` ran without a real terminal
      behind it (harmless-looking but wrong regardless of testing: any
      non-tty stdout, not just a test run, would have gotten corrupted
      output). `tools/ctui_test.h` + `tests/menu_status_test.c` (real
      `CTUI_MENU`/`CTUI_STATUS` wired through actual event registration,
      7 assertions covering selection, event propagation, and resize) are
      the first use of both. `make test` target added.
- [x] `CTUI_TIMER` core mechanism added (`src/core/timer.c`/`timer.h`):
      `ctui_timer_register()` for independent per-widget periods,
      `ctui_timer_register_synchronized()` to bucket same-duration
      registrations into one shared-deadline group. Wired into
      `ctui_app_init()`/`ctui_app_free()`/`ctui_app_run()`; new
      `CTUI_TIMER_EVENT` added alongside `CTUI_TICK_EVENT` in
      `core/event.h`. New `examples_apps/flicker` app (+ app-local
      `CTUI_FLICKER` widget) demonstrates it: six panes reseeding a
      hashed random fill, three synced at 300ms, two synced at 600ms,
      one independent at 450ms. `tests/timer_test.c` proves the
      grouping/independence with real `nanosleep()`-driven timing.
      Verifying this against `tools/pty_harness.py` surfaced a real,
      pre-existing bug in the harness itself: `drain()`'s inner loop
      reused its caller-supplied `timeout` on every `select()` call
      instead of budgeting total elapsed time, so a target that keeps
      emitting output on a cadence shorter than that timeout (true of
      flicker's staggered sub-second timers, unlike e.g. `clock`'s
      once-a-second cadence with long quiet gaps) could keep `drain()`
      finding fresh data forever and never return. Fixed by giving
      `drain()` its own deadline computed once up front.

- [x] `examples_apps/player` added: a terminal WAV player with a live
      VU-meter level display, playing through ALSA. Design decided up
      front in `examples_apps/player/DESIGN.md` before any code existed
      (three independent stages — decoder, output, process — tee'd off
      the same interleaved-float32 buffer; a single ~20ms `CTUI_TIMER`
      tick drives all three each frame, no playback thread/ring buffer).
      `CTUI_DECODER`/`CTUI_AUDIO_OUTPUT` (`examples_apps/player/audio/`)
      mirror `CTUI_WIDGET`'s render/layout function-pointer dispatch.
      `decoders/wav.c` is a from-scratch canonical-PCM RIFF parser
      (8/16/24/32-bit integer, rejects IEEE float and
      WAVE_FORMAT_EXTENSIBLE) kept entirely free of `ctui.h`, same
      precedent as calculator's `calc.c` — verified standalone against a
      synthetic WAV before anything else was wired to it.
      `outputs/alsa.c`/`outputs/null.c` implement `CTUI_AUDIO_OUTPUT`;
      ALSA is opened `SND_PCM_NONBLOCK` and `main.c` falls back to
      `null_output` (drops frames, keeps the meter/UI alive) if opening
      the real device fails, so the app still runs headless without
      audio hardware. `alsa.c`/`alsa.h` need `_GNU_SOURCE` defined as the
      including `.c` file's first line (before any `#include`) —
      `alsa/asoundlib.h`'s own `struct timespec` fallback collides with
      glibc's under plain `-std=c11` otherwise; same convention already
      used for `_POSIX_C_SOURCE` in `core/term.c`/`core/input.c`/
      `core/timer.c`/`file_browser`'s `main.c`. The viz is a single
      VU-style bar (`examples_apps/player/widgets/meter.c`, app-local —
      nothing else needs it yet), fed each timer tick by an RMS
      computed over the same chunk the decoder handed output, per the
      design's read-only-tap decision (process never touches the
      buffer output plays). File selection reuses `file_browser`'s list
      navigation unchanged; since `player` is a second consumer,
      `CTUI_LIST` (`list.c`/`list.h`) was promoted from
      `examples_apps/file_browser/widgets/` straight to `src/widgets/`
      per `CLAUDE.md`'s promotion rule (`git mv`, no code changes, no
      include-path surgery — `file_browser`'s own `#include
      "widgets/list.h"` now falls back to the stdlib copy automatically).
      New `ctui-player` Makefile target links `-lasound -lm` for that
      target only, every other binary still depends on libc alone.
      Verified via `tools/pty_harness.py`: directory navigation filtered
      to `*.wav` + subdirs, playback start/EOF/stop lifecycle, the
      meter's RMS-driven level and color zones (confirmed via raw ANSI —
      `30;42` while a mid-volume tone played, `30;40` for the unfilled
      remainder), and a live resize mid-layout.

- [x] `CTUI_GFX_ANSI256` support landed (Phases 1-3 of `GFX_DESIGN.md`; Phase 4
      -- per-widget renderer declaration for non-degradable protocols like
      Kitty -- is still just a plan, not needed until a widget exists that
      can't degrade to text). `CTUI_CELL` (`src/core/cell.h`) gained
      `color_mode` (`CTUI_COLOR_MODE_BASIC`/`_256`/`_RGB`) plus `fg_r/g/b`,
      `bg_r/g/b`, all defaulting to `BASIC`/zero so every existing
      `CTUI_COLOR_*` literal and `ctui_widget_putc()` call keeps compiling
      and behaving identically. New `src/core/gfx.c`/`gfx.h`:
      `CTUI_GFX_MODE` is a bit-flag enum (`ANSI16=1<<0` .. `KITTY=1<<3`,
      not sequential indices -- the doc's original draft used sequential
      values, which can't be tested with `&`), and
      `ctui_gfx_detect_caps()` env-sniffs `TERM`/`COLORTERM`/
      `KITTY_WINDOW_ID`, unconditionally setting the `ANSI16` bit rather
      than deriving it (2026-era floor assumption, see `GFX_DESIGN.md`).
      `ctui_init()` gained a `CTUI_GFX_MODE *mode` param -- in/out, not a
      plain value: it hard-fails (logged, `-1`) only if the mandatory
      `ANSI16` floor itself is missing; if the *requested* tier is
      missing, it instead logs a warning and overwrites `*mode` with the
      highest tier the terminal actually supports, then continues, so an
      app asking for something above the floor still starts on a plainer
      terminal rather than refusing to run. Either way the (possibly
      downgraded) result is stored in `g_gfx_mode` (new cross-file
      static, same pattern as `g_app`/`g_resize_pending`). All 7
      `examples_apps/*/main.c` call sites now pass the address of a local
      `CTUI_GFX_MODE` set to `CTUI_GFX_ANSI16` (behaviorally unchanged --
      the floor can only be negotiated *to*, never below, so these 6
      never need to inspect it afterward) except `demo`, which requests
      `CTUI_GFX_ANSI256` as this feature's proving ground and does
      inspect the result. New `ctui_widget_putc_256()`/`puts_256()`
      (same signature as the plain versions -- `fg`/`bg` are already a
      `0-255`-wide `unsigned char`, just reinterpreted as a palette
      index) let a widget opt in; `demo`'s `dump_palette` widget draws a
      256-color-cube ramp (indices 16-231) across its bottom row via
      `putc_256()` whenever it has >= 4 rows *and* `main()`'s negotiated
      `CTUI_GFX_MODE` (passed down as `widget_data`, a `CTUI_GFX_MODE*`)
      still reads `CTUI_GFX_ANSI256` -- so `demo` runs correctly either
      way: full ramp on a 256-color terminal, plain swatches-only on a
      basic one, verified both ways via `pty_harness.py` under
      `TERM=xterm` (negotiates `0x2 -> 0x1`, ramp skipped) and
      `TERM=xterm-256color` (negotiates `0x2` cleanly, ramp drawn).
      `ctui_screen_flush()` now switches on each cell's own `color_mode`
      to emit `38;5;n`/`48;5;n` (256) or the original `30-37`/`40-47`
      (`BASIC`) SGR codes -- driven purely by the cell, not by
      `g_gfx_mode`, so richer color is orthogonal to widget logic exactly
      as designed. Two correctness fixes this surfaced: the shadow-buffer
      diff (`ctui_compare_ctuicell`) and the last-emitted-color tracking
      in `ctui_screen_flush` both had to grow to compare `color_mode`
      (and the rgb fields, when relevant) alongside `fg`/`bg`, or a
      256-mode cell with the same numeric `fg`/`bg` as a prior basic-mode
      cell would wrongly read as "unchanged"/"same color" and never get
      its real escape emitted; and `ctui_compositor_clear()`/
      `ctui_screen_clear()` now reset `color_mode` to `BASIC` every frame
      (previously only `ch`/`fg`/`bg`), otherwise a cell drawn via
      `putc_256()` one frame and plain `putc()` the next at the same
      coordinate would keep misreading the new basic `fg`/`bg` as a
      256-index. Verified via a direct (non-pty) C harness against
      `ctui_screen_flush()`'s actual emitted bytes (confirmed
      `\x1b[38;5;196;48;5;21m` for a `putc_256(fg=196,bg=21)` cell, plain
      cells unchanged, and a second flush with no changes correctly
      emitting nothing but the trailing reset -- proving the diff fix
      works); the floor hard-fail and the requested-tier
      downgrade-instead-of-fail path both verified directly against
      `ctui_init()`'s return code/`*mode` output and `[CTUI:GFX]` log
      lines under different `TERM`/`COLORTERM` combinations; and
      `tools/pty_harness.py` against the real `ctui-demo` binary in both
      directions -- `TERM=xterm-256color` (caps detected, `ANSI256`
      negotiated cleanly, `dump_palette` panel rendered with its ramp)
      and `TERM=xterm` (negotiated down to `ANSI16`, `demo` still starts
      and runs, `dump_palette` correctly omits the ramp) -- with no new
      bounds warnings from the new code across several resizes.
      Truecolor/RGB widget entry points
      (`ctui_widget_putc_rgb()`/`puts_rgb()`) and Phase 4 stay deferred
      until something actually needs them -- see `GFX_DESIGN.md`.
- [x] `CTUI_GFX_TRUECOLOR` widget entry points landed:
      `ctui_widget_putc_rgb()`/`puts_rgb()` (`src/core/widget.c`/`.h`),
      same shape as the `_256` pair but taking `fg_r/g/b`, `bg_r/g/b`
      directly and setting `color_mode = CTUI_COLOR_MODE_RGB` -- the cell
      fields and `ctui_screen_flush()`'s `38;2;r;g;b`/`48;2;r;g;b`
      emission already existed from the ANSI256 pass, so this was purely
      the widget-facing entry point that was deferred at the time.
      `debug_info` (`src/widgets/debug_info.c`) is the proving ground:
      `widget_data` is now optional (`NULL`, unchanged behavior, or a
      `CTUI_GFX_MODE*` -- same convention as `demo`'s `dump_palette`),
      and shows a `"gfx: <tier>"` line plus a `"color_mode: <basic|256|
      rgb>"` line -- the two are deliberately separate lines, not one,
      since `CTUI_GFX_MODE` (terminal capability) and
      `CTUI_COLOR_MODE_*` (per-cell encoding) are different enums (see
      "Resolved open questions" above); `gfx_mode_color_mode()` maps one
      to the other for display. Then, only when the negotiated mode
      reads back `CTUI_GFX_TRUECOLOR` and `self->h >= 6`, a bottom row
      sweeps a full-saturation HSV hue gradient via
      `ctui_widget_putc_rgb()` -- a smooth 24-bit gradient a 256-color
      ramp can only band, so it's a direct visual proof truecolor is
      actually active, not just requested. `demo`'s `main()` now requests
      `CTUI_GFX_TRUECOLOR` (up from `CTUI_GFX_ANSI256`) as the richer
      proving-ground tier, threading `&gfx_mode` into `debug_info` the
      same way it already did for `dump_palette`. This meant
      `dump_palette`'s existing 256-ramp condition (`*gfx_mode ==
      CTUI_GFX_ANSI256`) had to widen to `== CTUI_GFX_ANSI256 ||  ==
      CTUI_GFX_TRUECOLOR`, since `ctui_init()` can now legitimately hand
      back either tier depending on what the terminal actually supports,
      and a truecolor terminal is a 256-color terminal too (per
      `ctui_gfx_detect_caps()`) -- without the widen, `dump_palette`'s
      ramp would have silently stopped rendering on the *best* terminals.
      Verified directly: a non-pty C harness against `ctui_app_render()`
      confirmed the hue-sweep cells carry `color_mode ==
      CTUI_COLOR_MODE_RGB` with a smoothly varying `bg_r/g/b` ramp, and
      against `ctui_screen_flush()`'s actual emitted bytes (40 real
      `\x1b[38;2;r;g;b;48;2;r;g;b m` escapes, one per hue-sweep cell);
      `tools/pty_harness.py` against the real `ctui-demo` binary across
      three `TERM`/`COLORTERM` combinations -- full truecolor (`gfx:
      truecolor` line, `dump_palette` ramp still renders), 256-only
      (`ctui_init()` negotiates down to `0x2`, ramp still renders via the
      widened condition), and a plain terminal (`env -u COLORTERM -u
      KITTY_WINDOW_ID TERM=xterm`, negotiates down to `0x1`, shows `gfx:
      ansi16`, hue sweep correctly omitted, no crash). `dump_palette` got
      the same truecolor row as a follow-up, not just the ramp-condition
      widen: below its existing 256-color ramp, a second bottom row (only
      when the granted tier is `CTUI_GFX_TRUECOLOR` specifically and
      `self->h >= 6`) sweeps the same hue gradient via
      `ctui_widget_putc_rgb()` -- `hue_to_rgb()` duplicated locally in
      `examples_apps/demo/widgets/dump_palette.c` rather than shared,
      since it's a demo-app-local widget, not library code. Verified the
      same way: a non-pty C harness confirmed row 4 is `color_mode ==
      CTUI_COLOR_MODE_256` (the ramp) and row 5 is `CTUI_COLOR_MODE_RGB`
      (the sweep) when truecolor is granted at `self->h == 6`, and that
      the ramp alone shifts down to fill the freed row (no RGB row) when
      only `CTUI_GFX_ANSI256` is granted. Phase 4
      (`supported_gfx_modes`/`ctui_widget_set_gfx_renderer()`) stays
      deferred, same reasoning as before.
- **Kitty graphics protocol landed: the real wire emission plus all of
  GFX Phase 4** (`docs/protocol.md`'s recipe, `GFX_DESIGN.md`'s
  "Non-degradable protocols" section). `CTUI_GFX_KITTY` detection
  already existed (env-sniffing `KITTY_WINDOW_ID`/`TERM=xterm-kitty`);
  what didn't exist yet was anything that could actually *use* it, or
  any mechanism for a widget to declare "I need this specific protocol,
  I have no text to degrade to."
  - `ctui_util_base64_encode()`/`ctui_util_base64_len()`
    (`src/core/util.c`/`.h`): generic RFC 4648 base64, not
    ctui-specific -- Kitty's transmission payload just happens to be the
    first thing that needs it.
  - `ctui_gfx_kitty_display()` (`src/core/gfx.c`/`.h`): builds and
    writes the actual `\x1b_G...\x1b\\` APC escape(s) straight to
    stdout, bypassing `CTUI_CELL` entirely (pixel graphics can't be
    expressed as a colored character cell) -- `a=T,f=32` (transmit +
    display, raw RGBA), `s=`/`v=` pixel dimensions, `c=`/`r=` cell
    scaling, `q=2` (quiet -- ctui never reads APC replies), chunked at
    4096 encoded bytes with `m=1`/`m=0` continuation flags per the
    protocol's own chunking rule (split points are valid anywhere in
    the *encoded* string, not tied to 3-byte raw boundaries). No-ops
    (logged) if stdout isn't a real tty or the image is degenerate.
  - Phase 4 on `CTUI_WIDGET` (`src/core/widget.h`/`.c`):
    `supported_gfx_modes` (defaults to all three text tiers via
    `ctui_widget_make()` -- every existing widget qualifies with zero
    code changes, since text rendering degrades via each cell's own
    `color_mode` regardless of what got negotiated) plus
    `ctui_widget_set_gfx_renderer(widget, mode, render)`, which narrows
    `supported_gfx_modes` to exactly `mode` and registers an alternate
    `render()` for it -- a pixel-graphics widget has no sensible text
    fallback, so there's nothing left to degrade to.
  - `ctui_app_init()` (`src/core/app.c`/`.h`) now returns `int` (was
    `void`) and hard-fails (`-1`, logged) if a widget's declared
    non-text `supported_gfx_modes` don't overlap the negotiated
    `g_gfx_mode` -- masking the three always-satisfiable text-tier bits
    out of the check first is what keeps this a no-op for every
    ordinary widget; it only ever fires for one that opted into
    `ctui_widget_set_gfx_renderer()`. All 7 `examples_apps/*/main.c`
    call sites (plus `tests/*.c`, unaffected since their widgets never
    narrow) updated to check the return, same `!= 0` pattern
    `ctui_init()` already used.
  - `ctui_app_render()`'s dispatch skips a matched gfx widget's
    `render()` entirely (nothing to draw into the compositor); its
    pixels are drawn by a new `render_gfx_widgets()` static helper,
    called from `ctui_app_run()` immediately *after* every
    `ctui_screen_flush()`, never before -- `ctui_screen_flush()`'s
    shadow-buffer diff would otherwise paint blank text cells back over
    whatever pixels were just written, since the widget's (untouched,
    still-default) compositor cells look unchanged frame to frame.
  - Proving-ground: `examples_apps/kitty_demo` (new Makefile target
    `ctui-kitty_demo`), requesting `CTUI_GFX_KITTY` specifically. Its
    one widget, app-local `CTUI_KITTY_IMAGE`
    (`examples_apps/kitty_demo/widgets/`), generates a procedural RGB
    diagonal gradient at runtime (no image-decoding dependency) and
    displays it via `ctui_gfx_kitty_display()`.
  - Verified: `tests/kitty_protocol_test.c` (headless, `make test`) --
    base64 against known RFC 4648 vectors, `ctui_widget_make()`'s
    default `supported_gfx_modes`, `ctui_widget_set_gfx_renderer()`'s
    narrowing, and `ctui_app_init()`'s pass/hard-fail paths (simulated
    by redeclaring the private `g_gfx_mode` extern locally, the same
    gray-box trick `ctui_test.h` already relies on for reading
    `screen->cells` directly -- there's no `ctui_init()` in a headless
    test to set it for real). The actual APC bytes were checked against
    `ctui-kitty_demo` under `tools/pty_harness.py` (env forcing
    `TERM=xterm-kitty KITTY_WINDOW_ID=1`) -- see the next entry below
    for what the harness needed fixed first before that check was
    possible.
- **`tools/pty_harness.py`'s `raw` step fixed for real this pass** (see
  the Kitty graphics protocol entry below for why it was actually
  needed this time, not just nice-to-have). The bug was subtler than the
  earlier "found, not fixed" note here described: it's not that the
  *preceding* step's preamble drains first -- a fast target (any ctui
  app; there's no artificial delay anywhere in the render/flush path)
  routinely finishes writing its *entire* frame before even the *first*
  step's own preamble drain returns, so whichever step happens to run
  first ends up draining, feeding, and clearing the real bytes, and
  every step after it finds nothing left. `dump` "worked" by accident --
  it displays cumulative `grid` state, which the first step's preamble
  had already updated, not anything its own handler drained. Fixed with
  a `history` bytearray that every drain folds into and nothing ever
  clears; `raw` now prints `history` in full (genuinely cumulative, "so
  far" as the step's own doc-comment always claimed) instead of
  whatever scraps a single step's transient `buf` still held. Verified
  against `ctui-kitty_demo`'s real Kitty APC output: reassembled 22
  chunks in sequence, correct `m=1`/`m=0` framing, header keys matching
  what `ctui_gfx_kitty_display()` sent.
- **`CTUI_KITTY_IMAGE` promoted to `src/widgets/` and folded into `demo`
  as a real toggleable panel** -- `demo` is now a second consumer, so
  per `CLAUDE.md`'s promotion rule this is just the file move (`mv
  examples_apps/kitty_demo/widgets/kitty_image.{c,h} src/widgets/`, no
  code changes, matching how `CTUI_LIST` was promoted earlier). The
  integration itself surfaced three problems a single-purpose standalone
  app like `kitty_demo` never hits, all generic to any future
  non-degradable protocol, written up in full as
  `docs/protocol.md`'s new "Integrating a non-degradable protocol into a
  real, multi-widget app" section:
  1. A Phase 4 widget can't be a `CTUI_SPLIT`/`CTUI_GROUP` child --
     `ctui_split_render()`/`ctui_group_render()` call each child's
     `render()` directly, never checking `gfx_render_mode`; only the
     top-level `ctui_app_render()`/`render_gfx_widgets()` loop does that
     dispatch. `demo`'s new `kitty_image_layout()`
     (`examples_apps/demo/main.c`) reproduces the exact box a real 2nd
     `main_split` pane would occupy instead of actually being one.
  2. `render_gfx_widgets()` calls every matching widget's `gfx_render`
     unconditionally, every frame -- there's no existing "skip this
     widget this frame" mechanism the way a split naturally stops calling
     a de-activated child's `render()`. Fixed by convention: `layout()`
     collapses to `w=0, h=0` when not the active panel, and
     `ctui_kitty_image_gfx_render()` (now `src/widgets/kitty_image.c`)
     checks `self->w <= 0 || self->h <= 0` first and skips
     transmitting -- reuses fields every widget already has rather than
     inventing a separate visibility flag.
  3. `demo`'s requested tier changed from `CTUI_GFX_TRUECOLOR` to
     `CTUI_GFX_KITTY` (still degrades the same way on a plain terminal --
     `ctui_init()` only ever negotiates down). The new "kitty image" menu
     item always exists in `data.items[]`, on every terminal, but
     `kitty_image`/`kitty_image_data` are only constructed -- and
     `kitty_image_widget` only set non-NULL, only appended to the
     `widgets[]` array passed to `ctui_app_init()` -- inside an `if
     (gfx_mode == CTUI_GFX_KITTY)` branch in `main()`. This is the load-
     bearing choice: `ctui_app_init()`'s Phase 4 validation never even
     sees the widget on a terminal that can't support it, so there's
     nothing to hard-fail. Picking "kitty image" on such a terminal is a
     plain no-op in `main_split_handle_panel_toggle()`
     (`kitty_image_widget == NULL` short-circuits first) -- status still
     echoes "you picked: kitty image" via the existing generic handler,
     just no panel opens. All three menu items (debug info/dump
     palette/kitty image) are mutually exclusive over the same visual
     slot, same as debug info/dump palette were before this pass.
  Verified: `tools/pty_harness.py` against `ctui-demo` under both a
  plain terminal (negotiates to `0x1`, "kitty image" selectable but a
  no-op, no crash, `debug info`/`dump palette` unaffected) and
  `TERM=xterm-kitty KITTY_WINDOW_ID=1` (negotiates `0x8`; toggling
  "kitty image" produces a real, correctly-chunked Kitty APC transmission
  at the expected cell geometry, `c=48,r=7`; toggling `debug info`
  afterward correctly collapses and stops retransmitting the kitty
  panel, confirmed via the log's `"kitty image" enabled` /`"debug info"
  enabled, splitting main area` sequence).
- **Generalized the fix above instead of leaving it as `demo`-local
  plumbing: `ctui_widget_dispatch_render()`/`ctui_widget_flush_gfx()`
  (`src/core/widget.c`/`.h`) are now the one place render-vs-gfx_render
  gets decided, and every caller that walks widgets uses them.** The
  previous pass's `main_split`/split-child limitation (see just above)
  wasn't really a `demo` problem, it was `ctui_app_render()` being the
  *only* caller that knew about Phase 4 dispatch at all —
  `ctui_split_render()`/`ctui_group_render()` (`src/core/split.c`/
  `group.c`) both called `child->render()`/`w->render()` directly.
  Pulling the decision out into two shared functions and having all
  three renderers call `ctui_widget_dispatch_render(widget, comp)`
  instead of `widget->render(widget, comp)` fixes it at the root: a
  Phase 4 widget now works identically whether it's top-level or nested
  arbitrarily deep in splits/groups, with zero special-casing in the
  caller. `ctui_widget_dispatch_render()` either calls `render()`
  immediately (mismatch or no `gfx_render` registered) or queues the
  widget in a small file-static realloc-grown array (same shape/
  reasoning as `core/timer.c`'s own registries -- simpler than living on
  `CTUI_APP`, and there's only ever one live app per process anyway);
  `ctui_widget_flush_gfx(comp)` fires every queued widget and clears the
  queue, called by `ctui_app_run()` right after each `ctui_screen_flush()`
  (replacing the old `app.c`-local `render_gfx_widgets()`).
  `ctui_app_init()`'s hard-fail validation still only covers *top-level*
  `widgets[]` (a nested widget was never reachable from that array to
  begin with) -- now explicitly documented as the intended behavior
  rather than a gap, since a mismatched nested widget just falls back to
  its own `render()` via the same dispatch path everything else uses.
  This unlocked a real simplification of `demo`'s own integration:
  `kitty_image` is now a genuine `main_split.children[1]` candidate,
  built unconditionally as plain as `debug_info`/`dump_palette` (one
  extra `ctui_widget_set_gfx_renderer()` call), with
  `ctui_kitty_image_render()`'s `"[kitty required]"` text as its real,
  live fallback -- every piece of the previous pass's workaround
  (`kitty_image_layout()` duplicating the split's own division math, the
  `kitty_visible` flag, the `kitty_image_widget == NULL` no-op guard, the
  conditional `if (gfx_mode == CTUI_GFX_KITTY)` construction) is gone.
  Selecting "kitty image" on a non-Kitty terminal now opens the pane and
  shows the placeholder text instead of silently no-opping, a UX
  improvement that fell out of the fix for free.
  **Testing this surfaced an unrelated, pre-existing bug**, latent since
  the original two-candidate (`debug info`/`dump palette`) version of
  `main_split_handle_panel_toggle()`: swapping the shared pane slot
  directly from one open pane to another (`split->count` staying at `2`
  the whole time, only `children[1]`'s identity actually changing) never
  re-ran `ctui_split_layout()`'s binding, since the handler only checked
  whether `count` itself changed. The newly-swapped-in widget's `buf`
  stayed `NULL` (never bound), so its `render()` silently dropped every
  `ctui_widget_putc()` call (logged `E_WRN` "not bound", drew nothing).
  Three candidates instead of two made the "switch without closing
  first" path easy to reach in practice, where two candidates apparently
  never had. Fixed by tracking `pane_changed` explicitly and
  re-laying-out whenever count *or* pane identity changed, not just
  count. Verified via `pty_harness.py`: 20 "putc rejected... not bound"
  warnings in the log for the direct kitty-image→debug-info switch
  before the fix, zero after, and `[CTUI:SPLIT] - ... laid out` /
  `[DEMO:APP] - "debug info" enabled, splitting main area` now correctly
  fire on that transition.
  `make all`/`make test` warning-free throughout (25 assertions).
- **Kitty-placed images now get explicitly deleted when their pane closes.**
  Reported bug: toggling "kitty image" off in `demo` left the raster
  overlay on screen. Root cause: a Kitty-protocol image is a raster
  overlay the terminal keeps showing independent of the text grid, unlike
  a colored character cell — closing/swapping the pane just stopped
  calling `ctui_kitty_image_gfx_render()` (`ctui_split_render()` only
  dispatches `children[0..count-1]`), but nothing ever told the terminal
  to actually remove the placement, so it just stayed there. Added
  `ctui_gfx_kitty_delete()` (`src/core/gfx.c`/`.h`) — sends `a=d,d=I,i=` to
  delete both the placement and the stored image data by id (safe since
  `ctui_gfx_kitty_display()` always retransmits full pixel data on every
  redisplay rather than relying on cached data). Same calling convention
  as `ctui_gfx_kitty_display()`: this function doesn't check
  `g_gfx_mode` itself, the caller does — `demo`'s handler gates it on a
  `kitty_gfx_negotiated` flag captured once after `ctui_init()`, so a
  plain terminal that never actually got an image transmitted doesn't get
  a pointless (if harmless) delete APC either. Verified via
  `pty_harness.py` + log: `[CTUI:GFX] - kitty_delete @ tick ... (id=1)`
  fires exactly once, right before the pane closes, only when
  `CTUI_GFX_KITTY` was actually negotiated.
- **`CTUI_SPLIT` gained a third mode, `CTUI_SPLIT_GRID`, for a variable
  number of simultaneously-visible panes.** Reported bug: `demo`'s
  "debug info"/"dump palette"/"kitty image" menu items are independent
  `CTUI_MENU_ITEM` checkboxes (any subset can be enabled at once), but
  `main_split_handle_panel_toggle()` still only had one shared slot
  (`children[1]`) — enabling a second one while the first was still
  checked silently replaced it instead of showing both, an inconsistency
  between what the menu displayed (multiple checked) and what was
  actually visible (only the most recently toggled one).
  `CTUI_SPLIT_GRID` (`src/core/split.h`/`.c`) is the fix, built as a new
  mode on the existing `CTUI_SPLIT` rather than a parallel type — same
  `children`/`count` shape, so "grow/shrink count later to reveal more
  panes" already meant something for V/H and needed no new concept, just
  a new way to partition self's area: near-square rows × cols
  (`cols = ceil(sqrt(count))`, computed with a small integer loop, no
  `<math.h>`), row-major, recomputed by `ctui_split_layout()` on every
  call exactly like V/H already are. `demo` now has a `panels_grid`
  (`CTUI_SPLIT_GRID`) nested as `main_split`'s second child in place of
  the old single pane; `main_split_handle_panel_toggle()` tracks all
  three panels' enabled state independently (`panels_enabled[]`) and
  rebuilds `panels_grid`'s active `children[0..count-1]` from scratch on
  every change, in menu order — 1 enabled fills the area, 2 sit side by
  side, 3 form a 2×2 grid with one empty cell. Nesting a split inside a
  split needed no new plumbing: `panels_grid_widget`'s own `.layout` is
  set to `ctui_split_layout` directly (per `split.h`'s existing "assign
  this directly as a widget's `layout()`" doc comment), so
  `main_split`'s own `ctui_split_layout()` calling `ctui_widget_init()`
  on it cascades into its own re-partition automatically. Verified via
  `pty_harness.py` + log across enable/disable sequences in both
  orders: `[CTUI:SPLIT] - ... (GRID, N active children, ...)` tracks N
  correctly through 1→2→3→2→1→0, `kitty_delete` still fires at the right
  transition when three-panel kitty gets toggled off, and `main_split`
  correctly collapses back to just the menu (`V, 1 active children`)
  once the last panel is disabled. `make all`/`make test` warning-free
  throughout (25 assertions).
- [x] Two new `core/util.c`/`util.h` geometry helpers: `ctui_util_rescale_i()`
      (clamped linear integer rescale from one range to another — e.g.
      mapping a column index to a 256-color cube index) and
      `ctui_util_inset()`/`ctui_margin_uniform()` (sets a content
      widget's `x/y/w/h` to an outer widget's *current* `x/y/w/h`, inset
      by a `CTUI_MARGIN` on each side). The latter formalizes the
      "border draws its full box, content is a separate, inset widget"
      pattern the demo already did by hand — `demo`'s
      `header_title_layout()` now calls `ctui_util_inset(self,
      header_border_widget, ctui_margin_uniform(1))` instead of
      re-deriving the header's box from scratch, reading `header_border`'s
      already-laid-out geometry off a new file-scope widget pointer
      (same pattern as `debug_info_widget` etc.). `dump_palette`'s
      256-color ramp now builds its per-column index via
      `ctui_util_rescale_i(col, 0, self->w - 1, 16, 231)` instead of
      inline `16 + col * 216 / self->w` math. Both fail (log `E_WRN`,
      leave output untouched) rather than produce a degenerate result —
      `rescale_i` on `in_min == in_max`, `inset` on a margin that
      consumes the whole outer width/height. `tests/util_test.c` covers
      both directly (clamping, midpoint, zero-width degenerate case,
      symmetric/asymmetric margins, rejected-inset leaves geometry
      untouched); `make all`/`make test` warning-free, `pty_harness.py`
      confirms the demo's header title still renders identically.

- **Two perf fixes to the core, found during a review pass with no
  profiler involved — both just misplaced work, not algorithmic
  problems.**
  1. `ctui_logf()` (`src/core/log.c`) was formatting every message
     (`vsnprintf` twice, `malloc`, `free`) *before* `log_entry()`
     (`src/logger.c`) checked whether the verbosity mask would even
     keep it. Harmless in isolation, but `ctui_logf(E_DBG, ...)` sits
     in the actual hot path — once per character in
     `ctui_widget_putc()`/`ctui_screen_putc()`, twice per widget per
     frame in `ctui_app_render()`/`ctui_group_render()`/
     `ctui_split_render()` — so a normal app run (`E_INF|E_WRN|E_ERR`,
     no `E_DBG`; see every `examples_apps/*/main.c`'s `ctui_init()`
     call) was paying full format-and-discard cost on every one of
     those calls for a string nothing ever reads. Fixed by moving the
     identical `verbosity & level` check to the top of `ctui_logf()`,
     ahead of any formatting — same short-circuit `log_entry()`
     already did, just far enough upstream to actually save the work.
  2. `ctui_screen_flush()` (`src/core/screen.c`) `malloc`'d and
     `free`'d its `rows*cols*64`-byte ANSI scratch buffer on *every*
     call — once per rendered frame, the entire time an app runs, for
     memory whose worst-case size never changes between frames.
     Turned into `CTUI_SCREEN`'s own `out`/`out_cap` fields, sized once
     in `screen_alloc()` (both `ctui_screen_create()` and
     `ctui_screen_resize()` go through it, so a resize still resizes
     the scratch buffer correctly) and freed once in
     `ctui_screen_free()`/on the next resize — `ctui_screen_flush()`
     itself no longer allocates anything.
  Neither changes any observable behavior — both are pure
  moved-earlier/made-persistent fixes. Considered, deliberately not
  done: adding a separate log level so `E_DBG` could relax its
  `fflush()`-per-write in `log_entry()`. Grepping call sites confirmed
  `E_DBG` is already the *only* level used for per-primitive tracing
  (`E_INF` is per-frame/per-widget, not per-character; `E_WRN`/`E_ERR`
  are rare anomalies), and it's already opt-in — only `tests/*.c`
  (`E_ALL`) and a deliberate debugging session ever enable it. Turning
  `E_DBG` on already *is* the "I want a reliable, flush-per-line trace
  even if the process crashes mid-run" signal; a new level would just
  restate that. `log_entry()` left as-is.
  Verified: `make`/`make all`/`make test` warning-free, all 40
  assertions across `tests/*.c` still pass. `tools/pty_harness.py`
  against `ctui-demo` at 24x80 and again after a live `resize:40x100`
  (exercises `screen_alloc()`'s resize path for the new `out` buffer)
  renders identically to before the change. Confirmed the fixes
  introduce no new `[CTUI:WIDGET] - putc out of widget bounds`
  warnings by diffing `ctui.log` against an unmodified-`main` run of
  the same steps — the 22 that do show up are a pre-existing,
  unrelated demo-layout warning present on `main` too.
- [x] Follow-up consistency fix from the same review: `ctui_widget_dispatch_render()`'s
      `gfx_pending` registry (`src/core/widget.c`, a realloc-grown
      file-static array, same shape as `core/timer.c`'s own timer
      registries) had no reset counterpart, unlike `timer.c`'s
      `ctui_timer_reset()` right next to it in `ctui_app_init()`/
      `ctui_app_free()`. Not a real leak (`gfx_pending_count` already
      resets to `0` every frame in `ctui_widget_flush_gfx()`, so
      nothing stale is ever read) — just an inconsistency in the
      pattern. Added `ctui_widget_gfx_reset()` (`widget.c`/`.h`),
      doc-commented identically to `ctui_timer_reset()`, called from
      the same two spots in `ctui_app_init()`/`ctui_app_free()` right
      alongside it. Verified: `make`/`make all`/`make test`
      warning-free, all 40 assertions pass; `tools/pty_harness.py`
      against `ctui-kitty_demo` under `TERM=xterm-kitty
      KITTY_WINDOW_ID=1` confirms the reset fires once at init and the
      real Kitty APC transmission still goes out correctly afterward,
      no new "not bound" warnings in the log.

- [x] Test suite expanded to cover every `src/core/` subsystem that had
      no dedicated test yet, plus a `make coverage` target to measure
      it. New: `tests/compositor_test.c`, `tests/event_test.c`,
      `tests/group_test.c`, `tests/split_test.c`, `tests/widget_test.c`,
      `tests/screen_test.c`, `tests/log_test.c`; `tests/util_test.c`
      extended with `ctui_util_center_h()`/`ctui_util_truncate_str()`
      coverage it was previously missing entirely. `tools/coverage.sh`
      (invoked via `make coverage`) builds every `tests/*.c` against a
      `--coverage`-instrumented core+widgets, all sharing one `-o` name
      (`coverage/run`) across builds so gcc emits identical
      `.gcno`/`.gcda` paths for every translation unit and gcov's
      runtime *adds* each run's counts into the existing `.gcda`
      instead of overwriting it — one merged view of what the whole
      suite exercises, not just whichever binary ran last. Chose plain
      `gcov` (ships with gcc) over `lcov`/`gcovr` — neither was
      installed, and a per-file "N% of M lines" table is enough to
      answer "what's untested"; no HTML report needed yet.
      Result: `src/core` line coverage 57.5% → 71.1%. The real find was
      `ctui_screen_flush()` (`src/core/screen.c`) — its shadow-buffer
      diff/color-cache engine (contiguous-run cursor-position skip,
      unchanged-cell skip, BASIC/256/RGB escape emission) was
      **completely unexercised** (`screen.c` at 25.8%): every existing
      test asserted against `screen->cells` directly rather than the
      actual ANSI byte stream `flush()` writes to `STDOUT_FILENO`.
      `tests/screen_test.c` closes this to 95.8% by `dup2()`-ing
      `STDOUT_FILENO` to a pipe for the duration of each
      `ctui_screen_flush()` call (flush writes via a raw `write(2)`,
      not stdio, so this is the only way to capture it headlessly) and
      asserting byte-exact escape sequences. `event.c` (59.4% → 97.1%)
      and `widget.c` (85.7% → 98.1%) picked up their enum-name helpers,
      the "no app registered yet" reject-and-log paths (only reachable
      before any `ctui_app_init()` call in a process, since `g_app` has
      no public way to be unset afterward), and `puts_256()`/
      `puts_rgb()`.
      Deliberately not chased further: `gfx.c`/`term.c`/`input.c`
      sitting at 0% and most of `app.c`'s remaining 36% are
      real-terminal-only code (`ctui_input_loop()`'s byte decoding,
      real `SIGWINCH`, Kitty APC transmission, `ctui_app_run()`'s
      blocking loop) that `tools/ctui_test.h`'s headless harness
      structurally can't reach — see `CLAUDE.md`'s Testing section for
      why that's `tools/pty_harness.py`'s job, not a gap in the C
      suite. `log.c`'s remaining 7 lines are `vsnprintf`/`malloc`
      failure branches, not reachable without fault injection.
      Verified: `make test` — 126 assertions across 11 binaries, all
      passing; `make`/`make all` still warning-free.

- [x] `examples_apps/demo-advanced/` added: same header/main/footer shape as
      `demo`, but requests `CTUI_GFX_TRUECOLOR` outright (rather than
      `CTUI_GFX_KITTY`) so `g_gfx_mode` lands on truecolor on any capable
      terminal instead of whatever the highest tier happens to be, adds a
      new app-local `CTUI_NAVBAR` widget (`widgets/navbar.h/.c`) below the
      header — the same `CTUI_MENU_ITEM` list/toggle contract as `CTUI_MENU`,
      just walked LEFT/RIGHT instead of UP/DOWN and highlighted with a
      truecolor accent plus a full-width hue-sweep rule — and a new
      app-local `CTUI_SPLASH` widget (`widgets/splash.h/.c`) filling the
      main area: a small (29x12) procedurally-generated radial hue "aura",
      nearest-neighbor resampled up to whatever cell area its pane
      currently has via `ctui_util_rescale_i()` walked over both axes, the
      first consumer of that utility for a 2-D image resize rather than a
      single ramp/coordinate. Toggling a navbar item (debug info/dump
      palette/kitty image) splits the main area vertically exactly like the
      original `demo`'s menu-driven panel grid, just with the splash
      staying visible in the top pane instead of a menu. Promoted
      `dump_palette` from `examples_apps/demo/widgets/` to `src/widgets/`
      in the process — this is the second app to need it, which is exactly
      this repo's promotion trigger (see `CLAUDE.md`). Verified via
      `tools/pty_harness.py`: truecolor `48;2;r;g;b` backgrounds confirmed
      in the raw ANSI stream for the splash's aura, navbar LEFT/RIGHT/ENTER
      correctly drives the same split-reveal behavior as the original
      demo's menu (including the `kitty image` panel's existing
      "[kitty required]" text degrade, since this app never negotiates
      `CTUI_GFX_KITTY`), and a resize mid-toggle reflows both the splash
      and the revealed panel grid with zero new `E_WRN` log lines.
      `make`/`make all`/`make test` all warning-free.
- [x] `examples_apps/demo-advanced/` upgraded to request `CTUI_GFX_KITTY`
      (v1 requested `CTUI_GFX_TRUECOLOR` outright — see the entry above),
      same negotiate-down-on-a-plain-terminal contract the original `demo`
      already relies on. `CTUI_SPLASH` (`widgets/splash.h/.c`) now carries a
      real `CTUI_GFX_KITTY` render path via `ctui_widget_set_gfx_renderer()`
      — the same dual text/gfx pattern `src/widgets/kitty_image.c`
      established — transmitting a second, much higher-resolution (256x128)
      pixel buffer through `ctui_gfx_kitty_display()`, independent of the
      small 29x12 buffer still used for the truecolor char-cell degrade.
      Splash's content changed from a plain radial hue-sweep aura to a
      swirling "nebula": the same angle-driven hue sweep now perturbed by a
      3-term sine plasma (both hue and brightness), plus scattered
      single-pixel star sparkles in the pixel buffer (real resolution only
      the Kitty path has enough of for a sparkle to read as a point rather
      than noise). The char-cell version keeps the aura's circular alpha
      mask; the pixel version is unmasked and fills its whole rectangle,
      since a real image doesn't need transparency to avoid looking blocky.
      Verified via `tools/pty_harness.py` with `KITTY_WINDOW_ID`/`TERM`
      forcing the Kitty tier: both the splash (`i=2`) and the `kitty image`
      panel (`i=1`) transmit distinct Kitty APC payloads at the expected
      cell geometry, reflow correctly across a panel toggle and a resize,
      and re-running without `KITTY_WINDOW_ID` still negotiates down to
      truecolor and renders the char-cell nebula (confirmed via `48;2;r;g;b`
      backgrounds in the raw stream) — zero `E_WRN` log lines either way.
      `make`/`make all`/`make test` all warning-free.

- [x] **`CTUI_BORDER` gained a Kitty pixel tier**
      (`src/widgets/border.{h,c}`), the first widget besides the meter/
      splash/kitty_image family to get a real `gfx_render()` — driven by
      `ctui-mus` wanting its always-on-screen header/main/footer borders to
      "pop" under Kitty the same way its viz meter already does. Three
      pieces:
      - `ctui_gfx_ansi16_rgb()` promoted from a private table duplicated in
        `ctui-mus`'s own `meter.c` into `core/gfx.c`/`gfx.h` — the second
        consumer (border's Kitty renderer, needing the same ANSI16-index
        -> approximate-RGB mapping) is this repo's own promotion trigger
        (`CLAUDE.md`).
      - `ctui_border_render()` (the existing text-tier renderer) now
        dispatches on `edge`/`corner`'s own `CTUI_CELL.color_mode`
        (`putc`/`putc_256`/`putc_rgb`) instead of hardcoding the basic-ANSI
        one — previously the only widget in `src/widgets/` that silently
        ignored a cell's own `color_mode` and always drew ANSI16 regardless
        of what a caller built. Fully backward compatible:
        `ctui_border_make()`'s default `color_mode` is still `BASIC` (plain
        zero-fill), so every existing caller's rendering is unchanged;
        this only matters to a caller that explicitly builds a richer
        `edge`/`corner` cell, which none did before this.
      - `ctui_border_kitty_gfx_render()`: a pixel-perfect, ~1px-antialiased
        outline traced around a rounded-rect signed-distance field (Inigo
        Quilez's `roundedBox` formula), interior *and* exterior left at
        alpha 0 so whatever's already drawn underneath (the text-tier
        border, or a separately-positioned inset content widget) shows
        through untouched — this only ever adds an outline, never a filled
        panel. Two new opt-in `CTUI_BORDER` fields drive it: `rounded`
        (square corners if unset) and `dither` (ordered/Bayer-dithered
        two-tone stroke between `stroke_r/g/b` and `accent_r/g/b` instead
        of solid, both seeded from `block_color` by `ctui_border_make()`
        so they're inert unless a caller opts in). `image_id` is derived
        from the *widget's* own pointer identity, not stored on
        `CTUI_BORDER` — needed because a single `CTUI_BORDER` instance
        commonly backs multiple border widgets at once (see
        `examples_apps/demo-advanced`'s shared `border_style`), and each
        needs its own stable, non-colliding Kitty image id.
      - Fallout: `border.c` (now used by essentially every example app)
        started calling `sqrt`/`fmod`, which broke every `Makefile` target
        except `ctui-demo-advanced`/`ctui-player` (the only two that
        already linked `-lm`). Fixed by adding a shared `LDLIBS = -lm` and
        appending `$(LDLIBS)` to every link line, including `test-%`,
        rather than special-casing border's own dependency per target.
      - Verified via `tools/pty_harness.py` under three env combos (plain
        `TERM=xterm`, `TERM=xterm-256color COLORTERM=truecolor`, and
        `KITTY_WINDOW_ID`/`TERM=xterm-kitty`, explicitly unsetting
        `KITTY_WINDOW_ID`/`COLORTERM` for the first two since a real Kitty
        dev shell already exports them ambiently): zero `E_WRN`/`E_ERR` at
        every tier, the `raw` step's captured escapes show the exact
        `38;2;63;81;181`/`38;2;26;35;126` truecolor pair at the truecolor
        tier, and a decoded+reassembled (multi-chunk) Kitty RGBA payload
        at the Kitty tier confirms alpha=0 through the entire interior, a
        genuine antialiased quarter-circle at each rounded corner (printed
        as an ASCII alpha map to eyeball it), and both dither colors
        present along a straight edge. `make`/`make all`/`make test` all
        warning-free.

- [x] **`ctui_gfx_kitty_display()` was moving the terminal cursor as a
      side effect, causing the whole screen to scroll on every redraw.**
      Found immediately after the border Kitty entry above shipped:
      ctui-mus's footer border is the first Kitty image ever placed close
      enough to the terminal's last row to expose it. The Kitty graphics
      protocol's `a=T` display action moves the cursor to just past the
      image by default (`C=0`, as if it had been printed as text) unless
      `C=1` is passed; nothing in `ctui_gfx_kitty_display()`'s escape
      previously set it. An image tall/low enough to push that
      post-display cursor position past the last row forces the terminal
      to scroll to keep the cursor visible — and since every Kitty widget
      retransmits every frame (`ctui_widget_flush_gfx()`, called after
      every `ctui_screen_flush()`), that happened on every redraw,
      reading as continuous upward drift from launch. ctui always
      repositions the cursor explicitly before every write anyway (the
      CUP escape `ctui_gfx_kitty_display()` already emits, and again on
      the next frame's flush), so there was never a reason for the
      image's own placement to move it too. Fixed by adding `C=1` to the
      transmission escape's key list. Latent for every existing Kitty
      widget (meter/splash/kitty_image), just never triggered before
      since none of their placements previously reached the last row.
      Verified via `tools/pty_harness.py`'s `raw` step (`C=1` present in
      the captured escape) plus `make`/`make all`/`make test` warning-free
      in both this repo and `ctui-mus`.

- [x] **Two follow-up fixes after real-terminal use of ctui-mus's new
      Kitty border surfaced them** (high CPU usage, and a visible flicker
      on every redraw):
      - **Logger gained opt-in buffering.** `logger.c`'s `log_entry()`
        called `fflush()` after every single entry, unconditionally. Fine
        for an app that only logs on user input, but ctui-mus's 20ms
        periodic redraw tick (`ctui_periodic_register()`) means a full
        render pass, and therefore a fresh batch of `E_INF` lifecycle log
        lines, fires 50x/sec regardless of whether anything visibly
        changed -- a `write()` syscall per log line per frame, real,
        measurable CPU cost from nothing but log I/O (reported as fans
        spinning up). Added `CTUI_LOGGER.buffered` (default 0, unchanged
        behavior -- every existing app keeps the immediate-flush,
        always-current-on-disk log `CLAUDE.md`'s "grep the log, don't
        guess" workflow assumes) plus `logger_set_buffered()`
        (`src/logger.c`/`.h`) and the public, no-`CTUI_LOGGER*`-needed
        `ctui_log_set_buffered()`/`ctui_log_set_unbuffered()`
        (`core/log.c`/`.h`). `ctui-mus`'s `main()` opts in right after
        `ctui_init()`. Tradeoff documented on the struct field itself: a
        crash before a clean shutdown loses whatever's sitting in the
        unflushed stdio buffer (`shutdown_logger()`'s `fclose()` still
        always flushes on a normal exit).
      - **`CTUI_BORDER`'s Kitty renderer retransmitted its full pixel
        buffer every single frame**, even though its geometry -- and
        therefore its content -- never changes without an actual resize.
        Wasted CPU recomputing the per-pixel SDF every frame, and a
        visible flicker each time the terminal recomposited an identical
        image on top of itself. Fixed with a small pointer-keyed cache in
        `border.c` (same flat-realloc-grown-array shape as
        `core/widget.c`'s own `gfx_pending` queue) of each widget's
        last-transmitted `w`/`h`; `ctui_border_kitty_gfx_render()` now
        returns immediately, before either the SDF computation or
        `ctui_gfx_kitty_display()`, when geometry is unchanged since the
        last call for that exact widget. Keyed by the `CTUI_WIDGET*`
        itself rather than stored on `CTUI_BORDER` for the same reason
        `image_id` already is (a shared `CTUI_BORDER` instance backing
        several border widgets at once).
      - Verified via `tools/pty_harness.py` against the real `ctui-mus`
        binary: a `key:RIGHT/LEFT/RIGHT` sequence with waits in between
        (several redundant 20ms-tick-driven redraws with no actual
        geometry change) shows exactly 2 `kitty_display` log lines total
        (one per border widget's *first* frame), not one per frame; two
        `resize:` steps show exactly 2 more `kitty_display` calls each
        (one retransmit per border widget, at the new geometry) -- 6
        total across two resizes, matching "initial + one per resize,"
        never "one per frame." Zero `E_WRN`/`E_ERR` throughout, and the
        buffered logger's output still lands correctly on disk after a
        normal shutdown. `make`/`make all`/`make test` all warning-free
        in both this repo and `ctui-mus`.

- [x] **GFX_DESIGN.md's Phase 5 (Kitty write batching + payload
      compression) implemented.** Full narrative, real numbers, and the
      residual tradeoff it surfaced live in `GFX_DESIGN.md`'s Phase 5
      section and its "resolved open questions" — summary here:
      - **5a**: every `ctui_gfx_kitty_display()`/`ctui_gfx_kitty_delete()`
        escape fragment now appends to a growable batch buffer
        (`core/gfx.c`) instead of `write()`ing directly; one real
        `write()` per frame now happens in the new `ctui_gfx_kitty_flush()`,
        called from `ctui_widget_flush_gfx()` right after its existing
        `gfx_pending[]` loop. `gfx.kitty_write`'s old profile span split
        into `gfx.kitty_batch_append` (the memcpy-cost appends) and
        `gfx.kitty_batch_flush` (the actual syscall). Verified against a
        real `ctui-mus` run: `gfx.kitty_batch_flush` averaged
        70-140us across every ordinary viz widget, down from the
        pre-batching profiling pass's 880-2350us avg / 112ms max at a
        comparable terminal size.
      - **5b**: new `core/deflate.{h,c}` — a compress-only, hand-rolled
        zlib/DEFLATE encoder (fixed Huffman only, greedy LZ77 hash-chain
        matching, RFC 1950 framing), wired into
        `ctui_gfx_kitty_display()` behind an always-compress-and-compare
        policy (`o=z` only when it actually wins) plus a new runtime
        toggle, `ctui_gfx_kitty_set_compression()` (default on). Verified
        end-to-end against a real Kitty terminal protocol exchange (not
        just headless tests): captured a real `ctui-kitty_demo` APC
        transmission under `pty_harness.py`, reassembled the chunks,
        confirmed `o=z` was present, and round-tripped the payload
        through python3's `zlib.decompress()` back to the exact expected
        RGBA byte count. Typical viz-widget-sized images compressed
        95-98% smaller (e.g. 489984 -> 5399 bytes).
      - **Found only by profiling the real thing, not reasoned out in
        advance**: compressing `border.c`'s full-terminal background
        (~2.4MB raw RGBA at a real terminal size) cost ~14ms of
        GUI-thread CPU — and lowering the hash-chain search depth from
        64 down to 2 barely moved that number, because real image
        content resolves most chain lookups in one or two probes
        regardless of the cap; the actual cost is an O(n) per-byte
        constant that scales linearly with input size (~5.9us/KB) no
        matter how the chain search is tuned. Added
        `CTUI_DEFLATE_MAX_INPUT` (512KB) so `ctui_deflate_compress()`
        declines outright above that size rather than paying a CPU cost
        chain-depth tuning can't bound — falls back to the same raw-
        transmission path every caller already handles for the ratio-
        comparison case. Left genuinely unresolved: skipping compression
        for that same border-sized image pushed a comparable ~14ms cost
        onto `gfx.kitty_batch_flush` instead (the full uncompressed
        payload's one big `write()`), so this specific case is a
        real tradeoff between two GUI-thread costs, not a clean fix —
        see `GFX_DESIGN.md` for why the cap was kept anyway and what
        would actually resolve it (a writer thread, already deferred).
      - Test-strategy question `GFX_DESIGN.md` had explicitly flagged as
        unresolved (verifying DEFLATE output validity with no inflate
        path in `core/`) resolved in favor of shelling out to python3's
        `zlib` module at test time (`tests/deflate_test.c`) — not a new
        class of dependency, since `tools/pty_harness.py` already
        requires `python3` on `PATH`.
      - `make`/`make all`/`make test` all warning-free; `ctui-mus`
        rebuilt and ran correctly against this vendor/ctui with zero
        source changes of its own beyond one stale profile-span-name
        comment (`src/gui/main.c`) — same "transport is invisible to
        widgets" property Phase 4 established.

- [x] **Rough frames-per-second reading, on request following the Phase
      5 profiling work above.** `ctui_app_run()`'s three duplicated
      `ctui_app_render()`/`ctui_screen_flush()`/`ctui_widget_flush_gfx()`
      call sites (`core/app.c`) were folded into one `run_frame()` static
      helper (removes the triplication *and* gives them one shared
      measurement point instead of three to keep in sync), wrapped in a
      `CTUI_PROFILE_SPAN` named `"app.frame"`. `ctui_profile_dump()`
      (`core/profile.c`) now also prints an implied rate (`~N/s`, `1s /
      avg`) alongside every counter's existing avg/min/max — generic for
      any named span, not special-cased to frames, but `"app.frame"`'s
      rate is exactly a rough max-fps-for-this-terminal-size number: run
      an app with a periodic `ctui_profile_dump()` call (`ctui-mus`
      already has one, every ~2s), resize, wait for the next dump,
      compare. Verified against a real `ctui-mus` run under
      `pty_harness.py`: `~6377.9/s` at 100x30 vs. `~2301.3/s` at 200x50,
      scaling in the expected direction. Explicitly a best-case number,
      not a real observed frame rate — it only measures actual render
      work, not however long `ctui_input_loop()` sits idle between
      redraws, so an app that only redraws on change/timer (every ctui
      app so far) reads far below this during normal, non-continuously-
      changing use.

- [x] **GFX_DESIGN.md's Phase 6 (shared-memory Kitty transmission,
      `t=s`) implemented.** `core/gfx.c`'s `ctui_gfx_kitty_display()`
      still builds the same compressed-or-raw payload it always has
      (Phase 5b's compare-and-keep-smaller policy, untouched); what
      changed is how that payload reaches the terminal:
      - **One-shot probe** (`ctui_gfx_kitty_probe_shm()`, called from
        `ctui_init()`/`term.c`, only when `CTUI_GFX_KITTY` was actually
        negotiated): writes a throwaway 1x1 pixel into a POSIX shm
        object, sends a single `a=q` (query -- never displays or
        persists anything), `t=s`, `q=0` (un-suppressed, since this is
        the one call in the whole Kitty path that actually needs a
        reply) escape, and waits up to 250ms
        (`CTUI_KITTY_PROBE_TIMEOUT_MS`) via `poll()`/`clock_gettime()`
        for an `i=1;OK` reply. Result cached in a tri-state
        `g_kitty_shm_supported` (-1 not yet probed / 0 / 1) for the rest
        of the process; every failure mode (`shm_open()` failing
        locally, no reply, a non-OK reply) lands on 0, same as "not a
        real Kitty terminal" -- there's no separate error path to get
        stuck in.
      - **`t=s` transport** (`kitty_display_shm()`, new sibling to the
        renamed `kitty_display_td()`): `shm_open()` + `ftruncate()` +
        `mmap()` the payload directly (no base64, no
        `CTUI_KITTY_CHUNK` chunking loop -- both were purely artifacts
        of `t=d` needing to smuggle bytes through an escape sequence),
        then sends one short control string with only the shm object's
        base64-encoded *name*. Every shm segment gets a unique name
        (pid + a monotonic counter,
        `/ctui-k-<pid>-<seq>`) rather than reusing one across frames, so
        a still-open prior segment (the terminal, not the client, is
        responsible for `shm_unlink()`) can never collide with the next
        frame's `shm_open(O_EXCL)`. Falls back to `kitty_display_td()`
        for that one call (not a permanent `g_kitty_shm_supported`
        flip) on any local shm failure, since a transient local resource
        issue isn't evidence the terminal itself lacks `t=s` support.
      - Zero changes required in any widget (`loudness_meter.c`,
        `oscilloscope.c`, `spectrum_bars.c`, `spectrogram.c`,
        `playlist_gfx.c`, `status_bar.c`, `border.c`, `kitty_image.c`) or
        their Kitty call sites -- same "transport is invisible to the
        caller" property every prior gfx phase held.
      - New headless tests (`tests/kitty_protocol_test.c`): the APC
        reply parser (`ctui_gfx_kitty_reply_is_ok()`, factored out
        specifically so it's testable without a live terminal) against
        synthetic OK/error/wrong-id/truncated/empty replies. `make
        test` and `make all` both stay warning-free.
      - **Verified, under `pty_harness.py` + `TERM=xterm-kitty`**: the
        probe actually runs only when `CTUI_GFX_KITTY` negotiates (a
        plain `TERM=xterm-256color` run never touches this code at all,
        confirmed via the log), times out cleanly in ~250ms against a
        pty that never replies (`pty_harness.py` is not a real Kitty
        terminal and can't answer the probe), correctly falls back to
        `t=d` (confirmed via `ctui.log`: `"kitty shm probe result:
        unsupported, using t=d"` followed by a normal `kitty_display
        (t=d)` transmission, rendering exactly as before this phase),
        and leaves no leftover object under `/dev/shm` afterward.
      - **Verified against a real Kitty terminal**: `ctui-mus` run
        fullscreen on a real Kitty terminal (4K display). `ctui.log`
        shows the `a=q` probe getting a genuine 11-byte `i=1;OK` reply
        (`"kitty shm probe result: supported (t=s)"`),
        `g_kitty_shm_supported` latching to 1 for the session, and every
        subsequent `kitty_display (t=s)` call transmitting real payloads
        -- including several individual images over 2MB
        (`payload=2140160` at 608x880px) -- with zero
        `shm_open()`/`ftruncate()`/`mmap()` failures logged across the
        whole run. Visuals reported flawless at 60+FPS perceived, well
        inside `app.frame`'s ~220/s measured raw render throughput at
        that session's terminal size. This was the one item
        `GFX_DESIGN.md`'s Phase 6 explicitly flagged as unresolvable
        without a real Kitty terminal -- it's now closed.

## Known issues / deliberately deferred

- **Per-byte `putc` of UTF-8 text no longer works by accident.** Since
  cells became codepoints, `ctui_widget_putc(..., str[i], ...)` over a
  UTF-8 string turns each byte of a multi-byte glyph into U+FFFD (a
  sign-extended `char` isn't a codepoint). Before, the raw bytes happened
  to reach the terminal in order and reassemble, at the price of
  misaligning the rest of the row. Walk the string with
  `ctui_utf8_decode()` or just use `puts`. Known caller: ctui-mus's
  `src/gui/widgets/header.c` (only visible with a non-ASCII
  `header_title`), to fix when its vendored ctui is bumped past this.
  Checked 2026-09-23 by running ctui-mus against both ctui versions
  under `tools/pty_harness.py`: identical output otherwise, and its
  UTF-8 file names are now correctly aligned (they were shifted a
  column per multi-byte glyph before).
- **`CTUI_LABEL`/`CTUI_CLOCK` clip over-wide text** to what fits,
  centered. Before, `ctui_util_center_h()` rejected it and the row
  stayed blank (seen with ctui-mus's cwd label on a long path).

- **A full-terminal-sized Kitty image (e.g. `border.c`'s background) has
  no cheap path left in Phase 5.** Compressing it costs ~14ms of
  GUI-thread CPU (`CTUI_DEFLATE_MAX_INPUT` now declines it instead);
  skipping compression for it instead pushes a comparable ~14ms onto the
  one batched `write()` (`gfx.kitty_batch_flush`) when the terminal (or,
  in the measurement so far, `pty_harness.py`'s own reader) doesn't drain
  it instantly. Neither side of that tradeoff is a real fix — both still
  block the one thread also handling input and the rest of that frame's
  render. Only actually matters on startup/resize today (`border.c`'s
  own geometry cache already skips retransmitting this image every
  frame), so it hasn't been observed as a live-playback stutter, but it's
  the concrete case that would justify a writer thread if one ever gets
  built. See `GFX_DESIGN.md`'s Phase 5 "resolved open questions" for the
  full numbers.
- **`src/core` coverage gaps left by design, not oversight**: `gfx.c`/
  `term.c`/`input.c` (0%) and most of `ctui_app_run()` in `app.c`
  require a real terminal (`ctui_input_loop()`'s byte-level decoding,
  genuine `SIGWINCH`, Kitty APC transmission) that `tools/ctui_test.h`'s
  headless harness can't provide — `tools/pty_harness.py` is the
  intended tool for that layer, not more C-side tests. `log.c`'s last
  few lines are `vsnprintf`/`malloc` failure branches, unreachable
  without fault injection. Run `make coverage` for the current
  per-file breakdown.

- **`player` stutters every few seconds on longer real-world WAV files**
  (reported against an FL Studio export; a full clean stop-then-restart,
  not pitch tearing/glitching mid-sample, and it catches up ~100ms
  later). Not yet reproduced with the short synthetic test tones used
  during initial verification, so root cause is unconfirmed — leading
  suspects are the single-threaded 20ms timer tick occasionally missing
  its deadline (main loop busy elsewhere that tick) or an ALSA
  underrun/`-EPIPE` recovery cycle in `alsa_write()`. DESIGN.md flagged
  this exact tradeoff up front ("Revisit only if underruns actually show
  up in testing — don't preemptively build the threaded version"); this
  is that signal, but not chased down yet. Next step would be logging
  `alsa_write()`'s returned frame count and `playback_tick()`'s own call
  interval to see which side is actually missing its deadline.
- **`ctui_screen_flush` buffer sizing is fragile.** `snprintf` returns
  the length it *would* write, not what it actually wrote if the
  destination is too small — `len` isn't guarded against this, so an
  undersized `cap` would silently overrun `out` rather than truncate
  safely. Current 24-bytes/cell budget is fine for realistic terminal
  sizes; no guardrail exists if that assumption ever breaks.
- **No malloc/calloc/realloc NULL checks** in `ctui_screen_create`,
  `ctui_compositor_create`, or the event handler registry's realloc
  growth (`ctui_logf`'s own `malloc` is the one place that *is*
  checked). Accepted risk for now — small allocations, unlikely to hit
  OOM in practice.
- **Event `source` is still a flat string namespace under
  `CTUI_EVENT_SCOPE_GLOBAL`.** Fixed for an emitter that opts into
  `CTUI_EVENT_SCOPE_BUBBLE` (sets `.origin = self`) — see
  `EVENT_DESIGN.md` and the "Event bubbling" Architecture entry above —
  but `GLOBAL` itself is unchanged, so two instances sharing a source
  string still collide for any listener that hasn't opted in.
- ~~`CTUI_EVENT_SCOPE` is vestigial.~~ **Fixed** — `CTUI_EVENT_SCOPE_
  BUBBLE` now exists alongside `_GLOBAL`; see `EVENT_DESIGN.md`.
- **`CTUI_WIDGET_REDRAW` is declared (and named, in
  `ctui_eventtype_name()`) but never emitted.** A reserved event type
  with no producer yet. (`CTUI_FOCUS_EVENT` has one now: terminal focus
  reports, see Fixed.)
- ~~No handler unregistration.~~ **Fixed** — `ctui_event_unregister()`.
- ~~No timer unregistration either.~~ **Fixed** — `ctui_timer_cancel()`.
- ~~`CTUI_SPLIT` only divides evenly~~ **Fixed** — `CTUI_SPLIT.weights`
  (pinned + proportional sizes). Original note kept for context:
  **`CTUI_SPLIT` only divides evenly, no per-child weights/ratios.** On
  a short terminal, the demo's 2-pane split (menu + debug_info, each
  wanting 7 rows) gets capped to whatever the main area's inner height
  actually has and split 50/50 — which can clip the menu's last item
  (silently rejected by `ctui_widget_putc()`'s existing bounds check,
  not a crash, just a visual gap). A weighted split would let
  `debug_info`'s smaller 3-line content claim less space than `menu`'s
  7 lines instead of splitting blind down the middle.

## Next up

- **The GPU backend's next steps** (VK_DESIGN.md "Where it stands"): the
  CPU baseline of ctui-mus `-w` playing with its look on (the user
  measures: nothing here can press play in the window); then step 5,
  plots drawn from data and evaluated per presented frame (smooth at
  240 Hz on a 50 Hz app tick); then a rasterised font for the atlas;
  then syNESthesia onto `src/vk/`. Loose ends: ctui-wm drops its
  xdg/png.c for `look/png_read.c` at its next bump (done 2026-11-10);
  vk_test's hash checked on lavapipe (2026-11-10: the same three
  hashes, 53 passed).

- **Where the AA primitives could go next** (`ctui_look_paint_polyline()`
  / `_disc()`; surveyed 2026-11-23 outside ctui-daw, to be checked
  against actual usage before any of it is done). ctui-wm first needs
  its `ctui/` bump (it vendors b972126, before both): that alone makes
  ctui-top's graphs AA, since they're GRAPH controls (`graph_line()`'s
  y in quarter px since 2026-11-25). Strong fits:
  - ctui: the KNOB (`paint_knob()`:
    cap rings as discs, pointer as a polyline, groove/sweep as a thick
    arc polyline -- but the bevel's lit/unlit halves split per pixel on
    the diagonal, which one disc call can't).
  - ctui-mus `oscilloscope.c` kitty trace: nearest-of-256 samples as
    stepped column spans (its 2 px thickens downward only) -> one
    polyline, clipped to the well; already a `CTUI_LOOK_CANVAS`.
  - ctui-wm `src/widgets/weather.c` temperature line (spans; one
    polyline per NaN-free run, drawn twice: dim clipped to past hours,
    warm the rest; `weather_test.c` pins its pixels);
    `apps/photo/ui/curves.c` (curve and diagonal; already a canvas);
    `plugins/river/frame_draw.c` traffic lights -- **its own copy of the
    same box-filter AA** (`coverage`/`seg_dist`), XRGB buffer
    (`paint_frame` already round-trips RGBA), its px centres at +0.5;
    tray icons in `apps/mail/ui/watcher.c` / `apps/feeds/ui/watcher.c`
    (hard `d2` circles and rings, ARGB: a swizzle).

  Possible: ctui-wm viz wave (per-row gradient colour: polyline, then
  recolour the touched rows; 30 fps, bench it); photo overlays (brush
  ring as white+black discs; marching ants would be a polyline a dash);
  the CHECK tick and RADIO for looks with soft edges (`filter.alpha ==
  0`), win95 staying pixel-sharp; a spectrum envelope in ctui-mus (a new
  feature). Not fits: bars, meters, histograms, heatmaps, the audio
  lane's min/max envelope, svgdec (cairo), photosel (its own AA on a
  mask), web's stand-in (its filter cuts alpha), border.c (its own SDF
  rounded rect). Cost to watch: the polyline callocs a bounding-box mask
  every call -- about a whole oscilloscope well at 50 fps; a kept mask
  if it shows.

- **C23, deferred** (`docs/c23.md`): a bump is near-free but has to move
  every vendoring repo's Makefile at once; what it would buy (unnamed
  parameters, `#embed` for the vk font) and the C11-safe parts already
  done (`ctui_logf()`'s format attribute, vk.c's `free_sized` clash).

- ~~Promote `CTUI_CLOCK` to `src/widgets/`~~ — done: ctui-wm is the
  second app (its zones' `clock` widget). Gained an optional strftime
  `format` field on the way (NULL keeps `%H:%M:%S`).
- `player`'s `CTUI_METER` (currently staged in
  `examples_apps/player/widgets/`) is a similar promotion candidate once
  a second app wants a level meter/viz.
- FLAC decoder for `player`, once the WAV decoder + `CTUI_DECODER`
  interface have proven themselves further — deferred from v1 by design,
  see `examples_apps/player/DESIGN.md`.
- ~~Weighted/unequal `CTUI_SPLIT` panes~~ — done (`CTUI_SPLIT.weights`).
- ~~Per-instance event identity~~ — done via `CTUI_EVENT_SCOPE_BUBBLE`
  (`.origin = self`); see `EVENT_DESIGN.md`. Focus for raw input events
  (`CTUI_KEYPRESS_EVENT` has no origin widget without a focus concept)
  is still deferred — that's a separate design (`EVENT_DESIGN.md`'s
  Deferred section).
- True run-length diffing in `ctui_screen_flush` (skip ahead over runs
  of unchanged cells, not just per-cell compare).
