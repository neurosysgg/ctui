/* Exercises ctui_input_loop() end to end without a terminal: STDIN_FILENO
 * is swapped for a pipe, so the real select()/read() path runs against
 * whatever raw bytes the test writes into the other end -- the exact
 * bytes a terminal would send. Covers key decoding (CSI + modifiers, SS3,
 * alt+key, UTF-8, unknown sequences), SGR mouse reports (and the
 * tracking modes ctui_mouse_enable() asks for), fd watches,
 * timer-deadline wakeups, CTUI_TICK_EVENT, and ctui_app_run()'s
 * quit_on_esc/ctui_app_quit() handling. Termios is never touched (pipes
 * have none), so ctui_init() isn't needed. */

/* clock_gettime() is POSIX, not C11 -- see core/term.c */
#define _POSIX_C_SOURCE 200809L

#include "ctui.h"

#include "ctui_test.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_stdin_w = -1;

static void feed(const char *bytes) {
  write(g_stdin_w, bytes, strlen(bytes));
}

static CTUI_KEYPRESS_EVENT_DATA *next_key(CTUI_EVENT *ev) {
  if (!ctui_input_loop(ev, 0) || ev->type != CTUI_KEYPRESS_EVENT) {
    return NULL;
  }
  return ev->event_data;
}

static void test_keys(void) {
  CTUI_EVENT ev;
  CTUI_KEYPRESS_EVENT_DATA *kp;

  feed("a");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'a' &&
                       kp->mods == 0,
                   "a plain byte is CTUI_KEY_CHAR with no modifiers");

  feed("\xc3\xa9");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 0xE9,
                   "a 2-byte UTF-8 keypress decodes to one codepoint event, "
                   "not two byte events");

  feed("\x1b[A");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_UP && kp->mods == 0,
                   "CSI A is UP");

  feed("\x1b[1;5C");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_RIGHT &&
                       kp->mods == CTUI_MOD_CTRL,
                   "CSI 1;5C is ctrl+RIGHT (modifier param 5 = 1 + ctrl)");
  feed("\x1b[97;9u\x1b[1;13A");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'a' &&
                       kp->mods == CTUI_MOD_SUPER,
                   "CSI 97;9u is super+a (9 = 1 + super's 8)");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_UP &&
                       kp->mods == (CTUI_MOD_SUPER | CTUI_MOD_CTRL),
                   "CSI 1;13A is ctrl+super+UP");

  feed("\x1b[3~");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_DELETE,
                   "CSI 3~ is DELETE -- previously its '~' leaked out as a "
                   "stray CHAR");

  feed("\x1b[5~\x1b[6~\x1b[H\x1b[4~\x1b[Z");
  CTUI_KEYTYPE want[] = {CTUI_KEY_PGUP, CTUI_KEY_PGDN, CTUI_KEY_HOME,
                         CTUI_KEY_END, CTUI_KEY_BACKTAB};
  int all = 1;
  for (int i = 0; i < 5; i++) {
    kp = next_key(&ev);
    all = all && kp && kp->type == want[i];
  }
  CTUI_TEST_ASSERT(all, "PGUP/PGDN/HOME/END/BACKTAB decode from back-to-back "
                        "sequences in one read");

  feed("\x1bOP\x1bOS\x1b[15~\x1b[18~\x1b[21~\x1b[24~\x1b[12~");
  CTUI_KEYTYPE fkeys[] = {CTUI_KEY_F1,  CTUI_KEY_F4,  CTUI_KEY_F5,
                          CTUI_KEY_F7,  CTUI_KEY_F10, CTUI_KEY_F12,
                          CTUI_KEY_F2};
  all = 1;
  for (int i = 0; i < 7; i++) {
    kp = next_key(&ev);
    all = all && kp && kp->type == fkeys[i] && kp->mods == 0;
  }
  CTUI_TEST_ASSERT(all, "F1-F12: SS3 P-S, CSI 11-24~ with the VT220's gaps");

  feed("\x1b[1;2Q\x1b[2;5R\x1b[18;2~");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_F2 && kp->mods == CTUI_MOD_SHIFT,
                   "CSI 1;2Q is shift+F2");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_NONE,
                   "CSI 2;5R is no F3 (only a first param of 1 is)");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_F7 && kp->mods == CTUI_MOD_SHIFT,
                   "CSI 18;2~ is shift+F7");
  CTUI_TEST_ASSERT(!strcmp(ctui_keytype_name(CTUI_KEY_F10), "F10"),
                   "F10's name");

  feed("\x1bOB");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_DOWN,
                   "SS3 B (application cursor mode) is DOWN");

  feed("\x1bx");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'x' &&
                       kp->mods == CTUI_MOD_ALT,
                   "ESC followed immediately by a byte is alt+that key");

  feed("\x1b[99X");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_NONE,
                   "an unknown CSI resolves to NONE, never ESC (which would "
                   "quit a default app)");
  feed("z");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'z',
                   "...and was consumed whole: the next event is the next "
                   "real key, not the unknown sequence's tail");

  feed("\x1b");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_ESC,
                   "a lone ESC (nothing follows within the sequence timeout) "
                   "is ESC");
}

static CTUI_MOUSE_EVENT_DATA *next_mouse(CTUI_EVENT *ev) {
  if (!ctui_input_loop(ev, 0) || ev->type != CTUI_MOUSE_EVENT) {
    return NULL;
  }
  return ev->event_data;
}

static void test_focus(void) {
  CTUI_EVENT ev;
  feed("\x1b[O");
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) && ev.type == CTUI_FOCUS_EVENT &&
                       !((CTUI_FOCUS_EVENT_DATA *)ev.event_data)->focused,
                   "CSI O is a focus-out event");
  feed("\x1b[I");
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) && ev.type == CTUI_FOCUS_EVENT &&
                       ((CTUI_FOCUS_EVENT_DATA *)ev.event_data)->focused,
                   "CSI I is a focus-in event");
  feed("\x1b[1;5I");
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) && ev.type == CTUI_KEYPRESS_EVENT &&
                       ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->type ==
                           CTUI_KEY_NONE,
                   "an I final with parameters isn't a focus report");
}

/* kitty keyboard protocol reports (ctui_kitty_keys_enable()) */
static CTUI_OSC_EVENT_DATA *next_osc(CTUI_EVENT *ev) {
  if (!ctui_input_loop(ev, 0) || ev->type != CTUI_OSC_EVENT) {
    return NULL;
  }
  return ev->event_data;
}

static void test_osc(void) {
  CTUI_EVENT ev;
  CTUI_OSC_EVENT_DATA *o;

  feed("\x1b]72;t=M:x=3:y=1;text/uri-list text/plain\x1b\\");
  o = next_osc(&ev);
  CTUI_TEST_ASSERT(o && o->code == 72 &&
                       !strcmp(o->text, "t=M:x=3:y=1;text/uri-list text/plain") &&
                       o->len == strlen(o->text) && !o->truncated &&
                       !strcmp(ev.ev_source, "input"),
                   "OSC ... ST: its number and the body after the first ';'");

  feed("\x1b]52;c;aGk=\x07x");
  o = next_osc(&ev);
  CTUI_TEST_ASSERT(o && o->code == 52 && !strcmp(o->text, "c;aGk="),
                   "BEL ends one too");
  CTUI_KEYPRESS_EVENT_DATA *kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'x',
                   "... and the next byte is a key again, not part of it");

  feed("\x1b]72\x1b\\");
  o = next_osc(&ev);
  CTUI_TEST_ASSERT(o && o->code == 72 && !o->text[0],
                   "a number and nothing else: an empty body");

  feed("\x1b]x;y\x07");
  o = next_osc(&ev);
  CTUI_TEST_ASSERT(o && o->code == -1 && !strcmp(o->text, "x;y"),
                   "no number: code -1, the whole body");

  static char big[CTUI_OSC_MAX + 200];
  memcpy(big, "\x1b]72;", 5);
  memset(big + 5, 'A', CTUI_OSC_MAX + 100);
  memcpy(big + 5 + CTUI_OSC_MAX + 100, "\x1b\\", 3);
  feed(big);
  o = next_osc(&ev);
  CTUI_TEST_ASSERT(o && o->code == 72 && o->truncated &&
                       o->len == CTUI_OSC_MAX - 3,
                   "longer than CTUI_OSC_MAX: its start, marked truncated "
                   "(len %zu)",
                   o ? o->len : 0);
  feed("z");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'z', "the rest was read and dropped");

  /* a kitty graphics reply (APC): logged, never keys */
  feed("\x1b_Gi=7;ENOENT:Put command refers to non-existent image\x1b\\q");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_NONE,
                   "a kitty reply (ESC _ G ... ST) is no key (it was "
                   "Alt+_ and then its text as keys)");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'q',
                   "... and the key after it is one again");
}

static void test_csi_u(void) {
  CTUI_EVENT ev;
  CTUI_KEYPRESS_EVENT_DATA *kp;

  feed("\x1b[13;2u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_ENTER &&
                       kp->mods == CTUI_MOD_SHIFT,
                   "CSI 13;2u is shift+ENTER");
  feed("\x1b[13;5u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_ENTER &&
                       kp->mods == CTUI_MOD_CTRL,
                   "CSI 13;5u is ctrl+ENTER");
  feed("\x1b[13;133u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_ENTER &&
                       kp->mods == CTUI_MOD_CTRL,
                   "num lock's bit (128) doesn't leak into mods");
  feed("\x1b[27u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_ESC && kp->mods == 0,
                   "CSI 27u is ESC");
  feed("\x1b[9;2u\x1b[9;5u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_BACKTAB && kp->mods == 0,
                   "CSI 9;2u is BACKTAB, like legacy shift+tab");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_TAB &&
                       kp->mods == CTUI_MOD_CTRL,
                   "CSI 9;5u is ctrl+TAB");
  feed("\x1b[99;5u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 0x03 &&
                       kp->mods == 0,
                   "CSI 99;5u (ctrl+c) is the control byte 0x03, no CTRL "
                   "bit -- the same event as legacy");
  feed("\x1b[120;3u\x1b[127;5u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 'x' &&
                       kp->mods == CTUI_MOD_ALT,
                   "CSI 120;3u is alt+x");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 0x7f &&
                       kp->mods == CTUI_MOD_CTRL,
                   "CSI 127;5u is ctrl+backspace");
  feed("\x1b[57399u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_NONE,
                   "a kitty functional code (keypad 0) is ignored");
}

/* ctui_kitty_keys_enable_events()'s reports: event types, shifted keys */
static void test_key_events(void) {
  CTUI_EVENT ev;
  CTUI_KEYPRESS_EVENT_DATA *kp;

  feed("\x1b[97u\x1b[97;1:2u\x1b[97;1:3u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'a' && !kp->repeat, "a pressed");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'a' && kp->repeat, "a repeated: a press");
  CTUI_TEST_ASSERT(
      ctui_input_loop(&ev, 0) && ev.type == CTUI_KEYRELEASE_EVENT &&
          ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->ch == 'a' &&
          ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->type == CTUI_KEY_CHAR,
      "a let go: a release of its own type");
  feed("\x1b[97:65;2u\x1b[49:33;2:3u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'A' && kp->mods == 0,
                   "shift+a with its shifted key: A, no shift (legacy's)");
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) &&
                       ev.type == CTUI_KEYRELEASE_EVENT &&
                       ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->ch == '!',
                   "shift+1 let go: a release of !");
  feed("\x1b[121::122u\x1b[121:89:122;2u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'y' && kp->base == 'z',
                   "QWERTZ's y: base z, US's place");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'Y' && kp->base == 'z',
                   "... shifted: Y, base z");
  feed("\x1b[97u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->base == 0, "the same place: base 0");
  feed("\x1b[97:65;6u\x1b[97;6u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 0x01 && kp->mods == CTUI_MOD_SHIFT,
                   "ctrl+shift+a: the control byte, shift kept");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 0x01 && kp->mods == CTUI_MOD_SHIFT,
                   "... the same without its shifted key");
  feed("\x1b[49:33;6u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == '!' && kp->mods == CTUI_MOD_CTRL,
                   "ctrl+shift+1: still its shifted key, ctrl");
  feed("\x1b[1;1:3A\x1b[13;1:3u\x1b[127u");
  CTUI_TEST_ASSERT(
      ctui_input_loop(&ev, 0) && ev.type == CTUI_KEYRELEASE_EVENT &&
          ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->type == CTUI_KEY_UP,
      "up let go");
  CTUI_TEST_ASSERT(
      ctui_input_loop(&ev, 0) && ev.type == CTUI_KEYRELEASE_EVENT &&
          ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->type == CTUI_KEY_ENTER,
      "enter let go");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_CHAR && kp->ch == 0x7f,
                   "backspace as an escape code: its legacy byte");
  feed("\x1b[57441;2u\x1b[57441;1:3u");
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->type == CTUI_KEY_NONE, "a lone shift: nothing");
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) && ev.type == CTUI_KEYRELEASE_EVENT,
                   "... and its release");
}

static void test_mouse(void) {
  CTUI_EVENT ev;
  CTUI_MOUSE_EVENT_DATA *md;

  feed("\x1b[<0;10;5M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_PRESS && md->button == 0 &&
                       md->row == 4 && md->col == 9,
                   "SGR press: left button, 1-based x/y become 0-based "
                   "col/row");

  feed("\x1b[<2;10;5m");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_RELEASE && md->button == 2,
                   "SGR lowercase m is a release, keeping its button");

  feed("\x1b[<65;1;1M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_SCROLL_DOWN,
                   "button code 65 is wheel down");

  feed("\x1b[<66;1;1M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(!md, "66 (wheel left) is nothing to an app that didn't "
                        "ask for fine scroll");
  ctui_mouse_scroll_fine();
  feed("\x1b[<66;1;1M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_SCROLL &&
                       md->scroll_x == -CTUI_SCROLL_CLICK && md->scroll_y == 0,
                   "asked: 66 a click left as a CTUI_MOUSE_SCROLL");
  feed("\x1b[<71;1;1M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_SCROLL &&
                       md->scroll_x == CTUI_SCROLL_CLICK &&
                       md->mods == CTUI_MOD_SHIFT,
                   "67 + 4 (shift): a click right, shift held");
  feed("\x1b[<64;1;1M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_SCROLL_UP &&
                       md->scroll_x == 0,
                   "64 still wheel up, as a whole click, nothing across");

  feed("\x1b[<51;3;3M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_MOTION &&
                       md->button == -1 && md->mods == CTUI_MOD_CTRL,
                   "32 (motion) + 3 (no button) + 16 (ctrl) is buttonless "
                   "ctrl-motion");

  feed("\x1b[<32;7;2M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_MOTION &&
                       md->button == 0 && md->col == 6 && md->row == 1,
                   "32 (motion) + 0: a drag with the left button held");

  feed("\x1b[<128;4;4M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_PRESS &&
                       md->button == CTUI_MOUSE_BUTTON_BACK && md->col == 3,
                   "128 is the back button (button 8), not a left click");

  feed("\x1b[<129;4;4m");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_RELEASE &&
                       md->button == CTUI_MOUSE_BUTTON_FORWARD,
                   "129 is the forward button (button 9), released");

  feed("\x1b[<147;4;4M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_PRESS && md->button == 6 &&
                       md->mods == CTUI_MOD_CTRL,
                   "131 + 16 (ctrl): button 11 as 6, with its modifier");

  feed("\x1b[<160;4;4M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_MOTION &&
                       md->button == CTUI_MOUSE_BUTTON_BACK,
                   "160 (128 + 32): a drag with the back button held");

  CTUI_WIDGET w = ctui_widget_make(8, 3, 4, 2, NULL, NULL, NULL);
  CTUI_TEST_ASSERT(ctui_widget_contains(&w, 4, 9) &&
                       !ctui_widget_contains(&w, 5, 9) &&
                       !ctui_widget_contains(&w, 4, 12),
                   "ctui_widget_contains() hit-tests absolute cells against "
                   "x/y/w/h, exclusive on the far edges");
}

/* what ctui_mouse_enable(track) writes to the terminal (stdout, caught
 * in a pipe) */
static int g_track;
static void enable_with_track(void) { ctui_mouse_enable(g_track); }

/* what fn writes to the terminal (stdout, caught in a pipe) */
static const char *mouse_enable_writes_fn(void (*fn)(void)) {
  static char buf[256];
  int p[2];
  pipe(p);
  fflush(stdout);
  int saved = dup(STDOUT_FILENO);
  dup2(p[1], STDOUT_FILENO);
  close(p[1]);
  fn();
  fflush(stdout);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  ssize_t n = read(p[0], buf, sizeof buf - 1);
  buf[n > 0 ? n : 0] = '\0';
  close(p[0]);
  return buf;
}

static const char *mouse_enable_writes(int track) {
  g_track = track;
  return mouse_enable_writes_fn(enable_with_track);
}

/* the terminal has one tracking mode: ctui_mouse_enable() only raises it */
static void test_mouse_modes(void) {
  CTUI_TEST_ASSERT(strcmp(mouse_enable_writes(CTUI_MOUSE_TRACK_CLICKS),
                          "\x1b[?1000h\x1b[?1006h") == 0,
                   "clicks: 1000 + SGR");
  CTUI_TEST_ASSERT(strcmp(mouse_enable_writes(CTUI_MOUSE_TRACK_DRAG),
                          "\x1b[?1000h\x1b[?1002h\x1b[?1006h") == 0,
                   "drag raises it to 1002 (button-event tracking)");
  CTUI_TEST_ASSERT(!*mouse_enable_writes(CTUI_MOUSE_TRACK_CLICKS),
                   "asking for clicks again doesn't drop the drag");
  CTUI_TEST_ASSERT(strcmp(mouse_enable_writes(CTUI_MOUSE_TRACK_ANY),
                          "\x1b[?1000h\x1b[?1003h\x1b[?1006h") == 0,
                   "any motion raises it to 1003");
  CTUI_TEST_ASSERT(!*mouse_enable_writes(CTUI_MOUSE_TRACK_DRAG),
                   "a later drag doesn't narrow 1003 back to 1002");
}

/* SGR-Pixels (ctui_mouse_pixels_enable()): x/y are pixels, row/col the
 * cell under them; a leave report is nothing */
static void test_mouse_pixels(void) {
  CTUI_EVENT ev;
  CTUI_MOUSE_EVENT_DATA *md;

  feed("\x1b[<0;10;5M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->px == -1 && md->py == -1,
                   "cell reports carry no pixel (-1)");

  ctui_cell_px_set(10, 20);
  CTUI_TEST_ASSERT(strcmp(mouse_enable_writes_fn(ctui_mouse_pixels_enable),
                          "\x1b[?1016h") == 0,
                   "with the mouse on, asking for pixels writes 1016");
  feed("\x1b[<0;0;0M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_PRESS && md->px == 0 &&
                       md->py == 0 && md->col == 0 && md->row == 0,
                   "pixel 0,0 (kitty's are 0-based) is no longer malformed");
  feed("\x1b[<32;127;45M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->action == CTUI_MOUSE_MOTION && md->px == 127 &&
                       md->py == 45 && md->col == 12 && md->row == 2,
                   "a drag at 127,45 px is cell 12,2 at 10x20 px cells");
  feed("\x1b[<32;-3;-21M");
  md = next_mouse(&ev);
  CTUI_TEST_ASSERT(md && md->px == -3 && md->py == -21 && md->col == -1 &&
                       md->row == -2,
                   "dragged out past the left/top: negative pixels, cells "
                   "rounded down");
  feed("\x1b[<288;5;5M");
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) && ev.type == CTUI_KEYPRESS_EVENT &&
                       ((CTUI_KEYPRESS_EVENT_DATA *)ev.event_data)->type ==
                           CTUI_KEY_NONE,
                   "kitty's leave report (256 + 32) resolves to nothing, not "
                   "a left drag");
  ctui_cell_px_set(0, 0);
}

static int g_io_calls = 0;
static int g_io_fd = -1;
static CTUI_IO_WATCH *g_io_watch = NULL;

static int on_readable(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  CTUI_IO_EVENT_DATA *data = ev->event_data;
  char buf[16];
  read(data->fd, buf, sizeof buf);
  g_io_calls++;
  g_io_fd = data->fd;
  ctui_io_unwatch(g_io_watch);
  return 1;
}

static void test_io_watch(void) {
  int p[2];
  pipe(p);
  g_io_watch = ctui_io_watch(p[0], CTUI_IO_READ, NULL, on_readable);
  write(p[1], "x", 1);

  CTUI_EVENT ev;
  int got = ctui_input_loop(&ev, 0);
  CTUI_TEST_ASSERT(got && ev.type == CTUI_IO_EVENT &&
                       ((CTUI_IO_EVENT_DATA *)ev.event_data)->fd == p[0],
                   "a watched fd becoming readable wakes the loop as a "
                   "CTUI_IO_EVENT naming that fd");
  CTUI_TEST_ASSERT(ctui_io_dispatch(&ev) == 1 && g_io_calls == 1 &&
                       g_io_fd == p[0],
                   "dispatch runs the watch's own handler, returning its "
                   "changed flag");

  write(p[1], "y", 1);
  feed("k");
  CTUI_KEYPRESS_EVENT_DATA *kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'k' && g_io_calls == 1,
                   "after unwatching from inside its own handler, the fd is "
                   "no longer selected even though it's readable again");

  CTUI_TEST_ASSERT(ctui_io_watch(-1, CTUI_IO_READ, NULL, on_readable) ==
                           NULL &&
                       ctui_io_watch(p[0], 0, NULL, on_readable) == NULL,
                   "negative fds and empty event masks are rejected");
  close(p[0]);
  close(p[1]);
}

/* a handler that ends its pipe and starts another: the new pipe gets the
 * closed one's fd number, and its watch must not inherit the readiness
 * select() reported for the old one (a blocking read there hangs) */
static int g_reuse_fd = -1, g_reuse_new[2] = {-1, -1}, g_newcomer_calls = 0;
static CTUI_IO_WATCH *g_reuse_watch, *g_newcomer_watch;

static int on_newcomer(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  g_newcomer_calls++;
  return 1;
}

static int on_reuse(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  ctui_io_unwatch(g_reuse_watch);
  close(g_reuse_fd);
  pipe(g_reuse_new);
  g_newcomer_watch =
      ctui_io_watch(g_reuse_new[0], CTUI_IO_READ, NULL, on_newcomer);
  return 1;
}

static void test_io_fd_reuse(void) {
  int p[2];
  pipe(p);
  g_reuse_fd = p[0];
  g_reuse_watch = ctui_io_watch(p[0], CTUI_IO_READ, NULL, on_reuse);
  close(p[1]); /* EOF: readable */

  CTUI_EVENT ev;
  int got = ctui_input_loop(&ev, 0);
  CTUI_TEST_ASSERT(got && ev.type == CTUI_IO_EVENT &&
                       ctui_io_dispatch(&ev) == 1,
                   "the ending pipe's handler ran");
  CTUI_TEST_ASSERT(g_reuse_new[0] == p[0] && g_newcomer_calls == 0,
                   "a watch added during dispatch on the same fd number "
                   "isn't dispatched with the old fd's readiness");

  write(g_reuse_new[1], "z", 1);
  got = ctui_input_loop(&ev, 0);
  CTUI_TEST_ASSERT(got && ev.type == CTUI_IO_EVENT &&
                       ctui_io_dispatch(&ev) == 1 && g_newcomer_calls == 1,
                   "it fires on its own readiness in the next round");
  ctui_io_unwatch(g_newcomer_watch);
  close(g_reuse_new[0]);
  close(g_reuse_new[1]);
}

static int g_timer_fires = 0;
static int on_timer(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  g_timer_fires++;
  return 1;
}

static long ms_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void test_timer_wake_and_tick(void) {
  CTUI_TIMER *t = ctui_timer_register(30, NULL, on_timer);
  CTUI_EVENT ev;
  long start = ms_now();
  int got = ctui_input_loop(&ev, 0);
  long waited = ms_now() - start;
  CTUI_TEST_ASSERT(got && ev.type == CTUI_TIMER_EVENT && waited >= 25 &&
                       waited < 200,
                   "with tick_ms = 0 and no input, the loop still wakes at "
                   "the next timer deadline (waited %ldms for a 30ms timer)",
                   waited);
  CTUI_TEST_ASSERT(ctui_timer_tick() == 1 && g_timer_fires == 1,
                   "the woken loop's ctui_timer_tick() fires the timer");
  ctui_timer_cancel(t);
  CTUI_TEST_ASSERT(ctui_timer_ms_until_due() == -1,
                   "a cancelled timer no longer has a deadline");

  got = ctui_input_loop(&ev, 20);
  CTUI_TEST_ASSERT(got && ev.type == CTUI_TICK_EVENT,
                   "tick_ms > 0 with nothing else pending still produces "
                   "CTUI_TICK_EVENT");
}

static int g_saw_esc = 0;
static int on_key_quit(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  CTUI_KEYPRESS_EVENT_DATA *kp = ev->event_data;
  if (kp->type == CTUI_KEY_ESC) {
    g_saw_esc = 1;
  }
  if (kp->type == CTUI_KEY_CHAR && kp->ch == 'q') {
    ctui_app_quit();
  }
  return 0;
}

/* bytes already sitting in the pipe when the loop starts would decode as
 * one sequence (ESC + q = alt+q), so the 'q' is fed from a timer instead,
 * after the lone ESC has already timed out into its own key */
static int feed_q_later(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  feed("q");
  return 0;
}

static void noop_render(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp) {
  (void)self;
  (void)comp;
}

static void test_quit(CTUI_APP *app, CTUI_WIDGET *w) {
  CTUI_SCREEN *screen = ctui_screen_create(2, 4);
  ctui_event_register("input", CTUI_KEYPRESS_EVENT, w, on_key_quit);
  app->quit_on_esc = 0;

  /* ctui_app_run() flushes frames to stdout; keep them out of the report */
  int saved = dup(STDOUT_FILENO);
  int devnull = open("/dev/null", O_WRONLY);
  dup2(devnull, STDOUT_FILENO);
  feed("\x1b");
  CTUI_TIMER *t = ctui_timer_register(150, NULL, feed_q_later);
  ctui_app_run(app, screen, 0);
  ctui_timer_cancel(t);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  close(devnull);

  CTUI_TEST_ASSERT(g_saw_esc,
                   "with quit_on_esc = 0, ESC reaches handlers like any "
                   "other key instead of ending the run loop");
  CTUI_TEST_ASSERT(1, "ctui_app_quit() from a handler ended ctui_app_run() "
                      "(reaching this line at all)");
  ctui_event_unregister(w);
  ctui_screen_free(screen);
}

/* a modal answer: 'm' opens a nested run (a dialog), 'y' answers it, 'q'
 * quits from wherever it comes */
static CTUI_APP *g_m_app;
static CTUI_SCREEN *g_m_screen;
static volatile int g_m_done;
static int g_m_result = -1, g_m_after = 0, g_m_depth = 0;

static int feed_later(CTUI_WIDGET *self, CTUI_EVENT *ev);
static const char *g_feed_next;

static int on_key_modal(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  CTUI_KEYPRESS_EVENT_DATA *kp = ev->event_data;
  if (kp->type != CTUI_KEY_CHAR) {
    return 0;
  }
  if (kp->ch == 'm') {
    g_m_done = 0;
    g_m_depth++;
    g_m_result = ctui_app_run_until(g_m_app, g_m_screen, 0, &g_m_done);
    g_m_depth--;
    /* the handler goes on after the answer */
    g_m_after = 1;
  } else if (kp->ch == 'y' && g_m_depth > 0) {
    g_m_done = 1;
  } else if (kp->ch == 'q') {
    ctui_app_quit();
  }
  return 0;
}

static CTUI_TIMER *g_feeder;
static int feed_later(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  (void)ev;
  if (g_feed_next && *g_feed_next) {
    char c[2] = {*g_feed_next++, '\0'};
    feed(c);
  }
  return 0;
}

/* ctui_app_run_until(): a run inside a handler until it's answered, the
 * handler going on after; a quit inside it ends both */
static void test_run_until(CTUI_APP *app, CTUI_WIDGET *w) {
  CTUI_SCREEN *screen = ctui_screen_create(2, 4);
  g_m_app = app;
  g_m_screen = screen;
  ctui_event_register("input", CTUI_KEYPRESS_EVENT, w, on_key_modal);
  app->quit_on_esc = 0;
  int saved = dup(STDOUT_FILENO);
  int devnull = open("/dev/null", O_WRONLY);
  dup2(devnull, STDOUT_FILENO);
  /* one key a timer tick apart: m (the dialog), y (answered), q */
  g_feed_next = "myq";
  g_feeder = ctui_timer_register(60, NULL, feed_later);
  ctui_app_run(app, screen, 0);
  dup2(saved, STDOUT_FILENO);
  CTUI_TEST_ASSERT(g_m_result == 1 && g_m_after && g_m_depth == 0,
                   "the nested run returned once answered (%d), the handler "
                   "went on",
                   g_m_result);
  /* quit while it waits: both runs end */
  g_m_result = -1;
  g_m_after = 0;
  g_feed_next = "mq";
  dup2(devnull, STDOUT_FILENO);
  ctui_app_run(app, screen, 0);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  close(devnull);
  ctui_timer_cancel(g_feeder);
  CTUI_TEST_ASSERT(g_m_result == 0 && g_m_after,
                   "a quit inside it: 0, and the outer run ended too");
  ctui_event_unregister(w);
  ctui_screen_free(screen);
}

/* a source of decoded events: each byte in its pipe is one key; 'x' ends
 * it; g_src_buffered keys wait inside it, handed out before any wait */
static int g_src_pipe[2] = {-1, -1};
static int g_src_buffered = 0, g_src_calls_unreadable = 0;

static int src_next(void *ctx, CTUI_EVENT *ev, int readable) {
  (void)ctx;
  static CTUI_KEYPRESS_EVENT_DATA kp;
  char c;
  if (!readable) {
    g_src_calls_unreadable++;
    if (g_src_buffered == 0) {
      return 0;
    }
    g_src_buffered--;
    c = 'b';
  } else if (read(g_src_pipe[0], &c, 1) != 1 || c == 'x') {
    return -1;
  }
  kp = (CTUI_KEYPRESS_EVENT_DATA){.type = CTUI_KEY_CHAR, .ch = (uint32_t)c};
  ev->type = CTUI_KEYPRESS_EVENT;
  ev->ev_source = "input";
  ev->event_data = &kp;
  return 1;
}

static void test_source(void) {
  pipe(g_src_pipe);
  CTUI_INPUT_SOURCE src = {.fd = g_src_pipe[0], .next = src_next};
  ctui_input_set_source(&src);
  CTUI_EVENT ev;
  CTUI_KEYPRESS_EVENT_DATA *kp;

  feed("t");
  write(g_src_pipe[1], "s", 1);
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 's',
                   "with a source set, its event comes out and the "
                   "terminal's byte waits");

  g_src_buffered = 2;
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 'b' && g_src_buffered == 1,
                   "an event the source holds comes out before any wait");
  next_key(&ev);

  CTUI_TIMER *t = ctui_timer_register(20, NULL, on_timer);
  int fires = g_timer_fires;
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) && ev.type == CTUI_TIMER_EVENT &&
                       ctui_timer_tick() == 1 && g_timer_fires == fires + 1,
                   "timers still wake the loop with a source set");
  ctui_timer_cancel(t);

  write(g_src_pipe[1], "x", 1);
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 0) == 0,
                   "a source's end ends the loop (returns 0)");

  CTUI_INPUT_SOURCE none = {.fd = -1, .next = src_next};
  ctui_input_set_source(&none);
  CTUI_TEST_ASSERT(ctui_input_loop(&ev, 30) && ev.type == CTUI_TICK_EVENT,
                   "a source with no fd still gets ticks");

  ctui_input_set_source(NULL);
  kp = next_key(&ev);
  CTUI_TEST_ASSERT(kp && kp->ch == 't',
                   "back on the terminal its waiting byte comes out");
  close(g_src_pipe[0]);
  close(g_src_pipe[1]);
}

/* the whole headless path: frames to a sink, keys from a source, no
 * terminal on either side */
static int g_sink_frames = 0;
static int sink_frame(void *ctx, const CTUI_SCREEN *s) {
  (void)ctx;
  if (s->cells[0].ch == 'q') {
    g_sink_frames++;
  }
  return 0;
}

static uint32_t g_last_ch = ' ';
static void last_render(CTUI_WIDGET *self, CTUI_COMPOSITOR *comp) {
  ctui_widget_putc(self, comp, 0, 0, g_last_ch, CTUI_COLOR_DEFAULT,
                   CTUI_COLOR_DEFAULT);
}

static int on_key_last(CTUI_WIDGET *self, CTUI_EVENT *ev) {
  (void)self;
  CTUI_KEYPRESS_EVENT_DATA *kp = ev->event_data;
  g_last_ch = kp->ch;
  return 1;
}

static void test_headless_run(void) {
  CTUI_WIDGET w = ctui_widget_make(0, 0, 4, 2, NULL, last_render, NULL);
  CTUI_WIDGET *widgets[] = {&w};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 1, 2, 4);
  ctui_event_register("input", CTUI_KEYPRESS_EVENT, &w, on_key_last);

  static const CTUI_SCREEN_SINK sink = {sink_frame};
  CTUI_SCREEN *screen = ctui_screen_create(2, 4);
  ctui_screen_set_sink(screen, &sink, NULL);
  pipe(g_src_pipe);
  CTUI_INPUT_SOURCE src = {.fd = g_src_pipe[0], .next = src_next};
  ctui_input_set_source(&src);
  write(g_src_pipe[1], "qx", 2);

  int saved = dup(STDOUT_FILENO);
  int devnull = open("/dev/null", O_WRONLY);
  dup2(devnull, STDOUT_FILENO);
  ctui_app_run(&app, screen, 0);
  off_t written = lseek(STDOUT_FILENO, 0, SEEK_CUR);
  dup2(saved, STDOUT_FILENO);
  close(saved);
  close(devnull);

  CTUI_TEST_ASSERT(g_sink_frames == 1 && written == 0,
                   "ctui_app_run() with a sink and a source: the key "
                   "reached the widget, its frame reached the sink, nothing "
                   "went to stdout, and the source's end ended the run");
  ctui_input_set_source(NULL);
  close(g_src_pipe[0]);
  close(g_src_pipe[1]);
  ctui_screen_free(screen);
  ctui_app_free(&app);
}

/* stdin at EOF (what a hung-up tty's read() gives too, once its terminal
 * is gone) ends the loop, even with an EINTR left in errno from an
 * earlier interrupted select(): read() leaves errno alone at EOF, and the
 * loop took that for an interrupted read and spun on the dead tty. In a
 * child with an alarm, so the bug fails the test rather than hanging it.
 * Last: stdin's writer is closed for good */
static void test_eof_stale_errno(void) {
  close(g_stdin_w);
  pid_t pid = fork();
  if (pid == 0) {
    alarm(2);
    CTUI_EVENT ev;
    errno = EINTR;
    _exit(ctui_input_loop(&ev, 0) == 0 ? 0 : 1);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  CTUI_TEST_ASSERT(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                   "EOF with a stale EINTR in errno: the loop ends (status "
                   "0x%x)",
                   status);
}

int main(void) {
  ctui_log_init(E_WRN | E_ERR);

  int p[2];
  pipe(p);
  dup2(p[0], STDIN_FILENO);
  close(p[0]);
  g_stdin_w = p[1];

  CTUI_WIDGET w = ctui_widget_make(0, 0, 4, 2, NULL, noop_render, NULL);
  CTUI_WIDGET *widgets[] = {&w};
  CTUI_APP app;
  ctui_app_init(&app, widgets, 1, 2, 4);

  test_keys();
  test_mouse();
  test_mouse_modes();
  test_mouse_pixels();
  test_focus();
  test_csi_u();
  test_key_events();
  test_osc();
  test_io_watch();
  test_io_fd_reuse();
  test_timer_wake_and_tick();
  test_quit(&app, &w);
  test_run_until(&app, &w);
  test_source();

  ctui_app_free(&app);
  test_headless_run();
  test_eof_stale_errno();
  /* the mouse is on (test_mouse_modes) but ctui_init() never ran: a host
   * on a window of its own, a test. Shutdown has no terminal to give
   * back: no escapes, no termios */
  CTUI_TEST_ASSERT(!*mouse_enable_writes_fn(ctui_shutdown),
                   "shutdown without ctui_init() writes nothing");
  CTUI_TEST_ASSERT(!strcmp(mouse_enable_writes(CTUI_MOUSE_TRACK_CLICKS),
                           "\x1b[?1000h\x1b[?1006h"),
                   "and forgets the mouse's mode all the same");
  ctui_log_shutdown();
  return ctui_test_summary();
}
