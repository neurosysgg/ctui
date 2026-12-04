/* A window of an app's own on Windows: win32.h. */
#include "win32.h"

#include "core/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WIN32_LEAN_AND_MEAN
#define UNICODE /* the W calls' names, IDC_* as wide */
#include <windows.h>

/* input events waiting for ctui_wl_next(), a ring (wl's size) */
#define QUEUE 256u

typedef struct {
  CTUI_EVENT ev;
  union {
    CTUI_KEYPRESS_EVENT_DATA key;
    CTUI_MOUSE_EVENT_DATA mouse;
    CTUI_FOCUS_EVENT_DATA focus;
  } d;
} QEV;

struct CTUI_WL_DPY {
  CTUI_WL *wl;
  int focus_events;
};

struct CTUI_WL {
  CTUI_WL_DPY dpy;
  HWND hwnd;
  QEV queue[QUEUE];
  unsigned head, count;
  QEV cur;
  /* the client area in real pixels; changed since ctui_wl_size() */
  int pw, ph, resized;
  int dpi;
  /* the cells (buffer pixels) and where they start */
  int cw, ch, cx0, cy0;
  /* the pointer: its cell and pixel, the buttons held (bit per button),
   * the wheel's part notch */
  int row, col, px, py;
  unsigned held;
  int wheel;
  int tracking;
  HCURSOR cursor;
  /* the frame the app's (asked), its edges' band (logical px) */
  int own, band;
  unsigned states;
  int closed;
  /* a key's press made its event already: the char Windows' translation
   * makes of it isn't another */
  int eat_char;
  WCHAR high; /* a surrogate pair's first half */
  void *user;
};

/* --- the process --- */

typedef BOOL(WINAPI *SET_DPI_CONTEXT)(HANDLE);
typedef UINT(WINAPI *DPI_FOR_WINDOW)(HWND);
typedef BOOL(WINAPI *ADJUST_FOR_DPI)(RECT *, DWORD, BOOL, DWORD, UINT);
typedef int(WINAPI *METRICS_FOR_DPI)(int, UINT);
static DPI_FOR_WINDOW dpi_for_window;
static ADJUST_FOR_DPI adjust_for_dpi;
static METRICS_FOR_DPI metrics_for_dpi;
static ATOM window_class;

static const WCHAR CLASS_NAME[] = L"ctui";

static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

/* per-monitor DPI awareness (Windows 10 1703's) and the class, once;
 * Windows 10's calls looked up, the program running without them */
static int process_init(void) {
  if (window_class) {
    return 1;
  }
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (user32) {
    SET_DPI_CONTEXT set = (SET_DPI_CONTEXT)(void *)GetProcAddress(
        user32, "SetProcessDpiAwarenessContext");
    if (set) {
      /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
      set((HANDLE)(intptr_t)-4);
    }
    dpi_for_window =
        (DPI_FOR_WINDOW)(void *)GetProcAddress(user32, "GetDpiForWindow");
    adjust_for_dpi = (ADJUST_FOR_DPI)(void *)GetProcAddress(
        user32, "AdjustWindowRectExForDpi");
    metrics_for_dpi = (METRICS_FOR_DPI)(void *)GetProcAddress(
        user32, "GetSystemMetricsForDpi");
  }
  WNDCLASSEXW wc = {
      .cbSize = sizeof wc,
      .lpfnWndProc = proc,
      .hInstance = GetModuleHandleW(NULL),
      .hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1)),
      .hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH),
      .lpszClassName = CLASS_NAME,
  };
  window_class = RegisterClassExW(&wc);
  return window_class != 0;
}

void *ctui_win32_instance(void) { return GetModuleHandleW(NULL); }
void *ctui_win32_hwnd(CTUI_WL *wl) { return wl->hwnd; }

/* UTF-8 to UTF-16, malloc'd (NULL: not UTF-8) */
static WCHAR *wide(const char *s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  WCHAR *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
  if (w && !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) {
    free(w);
    w = NULL;
  }
  return w;
}

/* --- the timer --- */

intptr_t ctui_win32_timer_new(void) {
  HANDLE t = CreateWaitableTimerW(NULL, FALSE, NULL);
  return t ? (intptr_t)t : -1;
}

void ctui_win32_timer_at(intptr_t t, uint64_t due_ns) {
  if (!due_ns) {
    CancelWaitableTimer((HANDLE)t);
    return;
  }
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  uint64_t now = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
  /* relative, in 100 ns (negative); -1: at once */
  LARGE_INTEGER rel;
  rel.QuadPart = due_ns > now ? -(LONGLONG)((due_ns - now + 99) / 100) : -1;
  SetWaitableTimer((HANDLE)t, &rel, 0, NULL, NULL, FALSE);
}

void ctui_win32_timer_free(intptr_t t) {
  if (t != -1) {
    CloseHandle((HANDLE)t);
  }
}

/* --- the queue --- */

static void push(CTUI_WL *wl, const QEV *q) {
  if (wl->count == QUEUE) {
    ctui_logf(E_WRN, "[CTUI:WIN32] - input queue full: event dropped\n");
    return;
  }
  wl->queue[(wl->head + wl->count) % QUEUE] = *q;
  wl->count++;
}

int ctui_wl_next(CTUI_WL *wl, CTUI_EVENT *ev) {
  if (!wl->count) {
    return 0;
  }
  wl->cur = wl->queue[wl->head];
  wl->head = (wl->head + 1) % QUEUE;
  wl->count--;
  *ev = wl->cur.ev;
  ev->event_data = &wl->cur.d;
  return 1;
}

int ctui_wl_queued(const CTUI_WL *wl) { return wl->count > 0; }

int ctui_wl_dispatch(CTUI_WL *wl) {
  (void)wl;
  MSG m;
  while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
    if (m.message == WM_QUIT) {
      return -1;
    }
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  return 0;
}

/* --- keys --- */

static unsigned mods_now(void) {
  unsigned m = 0;
  if (GetKeyState(VK_SHIFT) & 0x8000) {
    m |= CTUI_MOD_SHIFT;
  }
  if (GetKeyState(VK_CONTROL) & 0x8000) {
    m |= CTUI_MOD_CTRL;
  }
  if (GetKeyState(VK_MENU) & 0x8000) {
    m |= CTUI_MOD_ALT;
  }
  if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) {
    m |= CTUI_MOD_SUPER;
  }
  return m;
}

/* the key's unshifted char on a US PC-101 layout, by its scancode (set
 * 1): kitty's base layout key */
static uint32_t us_char(unsigned scan) {
  static const char row1[] = "1234567890-="; /* 0x02.. */
  static const char row2[] = "qwertyuiop[]"; /* 0x10.. */
  static const char row3[] = "asdfghjkl;'`"; /* 0x1e.. */
  static const char row4[] = "\\zxcvbnm,./"; /* 0x2b.. */
  if (scan >= 0x02 && scan < 0x02 + 12) {
    return (unsigned char)row1[scan - 0x02];
  }
  if (scan >= 0x10 && scan < 0x10 + 12) {
    return (unsigned char)row2[scan - 0x10];
  }
  if (scan >= 0x1e && scan < 0x1e + 12) {
    return (unsigned char)row3[scan - 0x1e];
  }
  if (scan >= 0x2b && scan < 0x2b + 11) {
    return (unsigned char)row4[scan - 0x2b];
  }
  return scan == 0x39 ? ' ' : 0;
}

static void key_push(CTUI_WL *wl, CTUI_KEYTYPE type, uint32_t ch, unsigned mods,
                     unsigned scan) {
  QEV q;
  memset(&q, 0, sizeof q);
  q.ev.type = CTUI_KEYPRESS_EVENT;
  q.ev.scope = CTUI_EVENT_SCOPE_GLOBAL;
  q.ev.ev_source = "input";
  q.d.key.type = type;
  q.d.key.ch = ch;
  q.d.key.mods = mods;
  uint32_t b = type == CTUI_KEY_CHAR ? us_char(scan) : 0;
  q.d.key.base = b >= 0x20 && b != 0x7f && b != ch ? b : 0;
  push(wl, &q);
}

/* a char Windows' translation made, with mods held, as wl.c's
 * ctui_wl_key_event() gives it: the char says shift; a control byte says
 * ctrl (and keeps shift, telling ctrl+shift+C from ctrl+C); AltGr's
 * chars (ctrl+alt held) are the char alone */
static void char_push(CTUI_WL *wl, uint32_t ch, unsigned mods, unsigned scan) {
  int control = ch < 0x20 || ch == 0x7f;
  if (!control && (mods & CTUI_MOD_CTRL) && (mods & CTUI_MOD_ALT)) {
    mods &= ~(unsigned)(CTUI_MOD_CTRL | CTUI_MOD_ALT);
  }
  if (!control || !(mods & CTUI_MOD_CTRL)) {
    mods &= ~(unsigned)CTUI_MOD_SHIFT;
  }
  if (control) {
    mods &= ~(unsigned)CTUI_MOD_CTRL;
  }
  key_push(wl, CTUI_KEY_CHAR, ch, mods, scan);
}

/* a char message for this key already in the queue (TranslateMessage
 * posted it before the press was dispatched) */
static int char_follows(HWND hwnd) {
  MSG m;
  return PeekMessageW(&m, hwnd, WM_CHAR, WM_DEADCHAR, PM_NOREMOVE) ||
         PeekMessageW(&m, hwnd, WM_SYSCHAR, WM_SYSDEADCHAR, PM_NOREMOVE);
}

/* a key's press: the keys with no char, and the chords Windows' translation
 * gives none (ctrl+1, ctrl+alt+x) as their char with the mods; 1 when it
 * made an event */
static int key_down(CTUI_WL *wl, WPARAM vk, LPARAM lp) {
  unsigned mods = mods_now();
  unsigned scan = (unsigned)(lp >> 16) & 0xff;
  CTUI_KEYTYPE type = CTUI_KEY_CHAR;
  uint32_t ch = 0;
  switch (vk) {
  case VK_UP:
    type = CTUI_KEY_UP;
    break;
  case VK_DOWN:
    type = CTUI_KEY_DOWN;
    break;
  case VK_LEFT:
    type = CTUI_KEY_LEFT;
    break;
  case VK_RIGHT:
    type = CTUI_KEY_RIGHT;
    break;
  case VK_HOME:
    type = CTUI_KEY_HOME;
    break;
  case VK_END:
    type = CTUI_KEY_END;
    break;
  case VK_PRIOR:
    type = CTUI_KEY_PGUP;
    break;
  case VK_NEXT:
    type = CTUI_KEY_PGDN;
    break;
  case VK_INSERT:
    type = CTUI_KEY_INSERT;
    break;
  case VK_DELETE:
    type = CTUI_KEY_DELETE;
    break;
  case VK_RETURN:
    type = CTUI_KEY_ENTER;
    break;
  case VK_ESCAPE:
    type = CTUI_KEY_ESC;
    break;
  case VK_TAB:
    if (mods & CTUI_MOD_SHIFT) {
      type = CTUI_KEY_BACKTAB;
      mods &= ~(unsigned)CTUI_MOD_SHIFT;
    } else {
      type = CTUI_KEY_TAB;
    }
    break;
  case VK_BACK:
    ch = 0x7f;
    break;
  default:
    if (vk >= VK_F1 && vk <= VK_F12) {
      type = (CTUI_KEYTYPE)(CTUI_KEY_F1 + (int)(vk - VK_F1));
      break;
    }
    if (!(mods & (CTUI_MOD_CTRL | CTUI_MOD_ALT)) || char_follows(wl->hwnd)) {
      return 0; /* its char comes as one */
    }
    {
      /* the char the key makes with shift alone (the chord's ctrl and alt
       * aside), the keyboard's state untouched (flag 4: no dead key
       * spent) */
      BYTE ks[256] = {0};
      if (mods & CTUI_MOD_SHIFT) {
        ks[VK_SHIFT] = 0x80;
      }
      WCHAR buf[4];
      int n = ToUnicode((UINT)vk, scan, ks, buf, 4, 4);
      if (n != 1 || buf[0] < 0x20 || buf[0] == 0x7f) {
        return 0;
      }
      ch = buf[0];
      mods &= ~(unsigned)CTUI_MOD_SHIFT;
    }
    break;
  }
  key_push(wl, type, ch, mods, scan);
  return 1;
}

static void key_char(CTUI_WL *wl, WPARAM wp, LPARAM lp) {
  if (wl->eat_char) {
    wl->eat_char = 0;
    return;
  }
  WCHAR c = (WCHAR)wp;
  uint32_t ch = c;
  if (c >= 0xd800 && c < 0xdc00) {
    wl->high = c;
    return;
  }
  if (c >= 0xdc00 && c < 0xe000) {
    if (!wl->high) {
      return;
    }
    ch = 0x10000u + (((uint32_t)wl->high - 0xd800u) << 10) +
         ((uint32_t)c - 0xdc00u);
  }
  wl->high = 0;
  char_push(wl, ch, mods_now(), (unsigned)(lp >> 16) & 0xff);
}

/* --- the pointer --- */

static int scale120_of(const CTUI_WL *wl) { return wl->dpi * 120 / 96; }

static void mouse_push(CTUI_WL *wl, CTUI_MOUSE_ACTION action, int button) {
  QEV q;
  memset(&q, 0, sizeof q);
  q.ev.type = CTUI_MOUSE_EVENT;
  q.ev.scope = CTUI_EVENT_SCOPE_GLOBAL;
  q.ev.ev_source = "input";
  q.d.mouse.action = action;
  q.d.mouse.button = button;
  q.d.mouse.row = wl->row;
  q.d.mouse.col = wl->col;
  q.d.mouse.px = wl->px;
  q.d.mouse.py = wl->py;
  q.d.mouse.mods = mods_now();
  push(wl, &q);
}

static int held_button(const CTUI_WL *wl) {
  for (int b = 0; b < 8; b++) {
    if (wl->held & (1u << b)) {
      return b;
    }
  }
  return -1;
}

/* where the pointer is (client pixels); 1 when that's another cell */
static int moved(CTUI_WL *wl, int x, int y) {
  /* from the cells' origin, as a terminal reports them past its padding;
   * in the inset, the first cell's edge */
  int fx = x - wl->cx0, fy = y - wl->cy0;
  wl->px = fx > 0 ? fx : 0;
  wl->py = fy > 0 ? fy : 0;
  int col = wl->cw > 0 ? wl->px / wl->cw : 0;
  int row = wl->ch > 0 ? wl->py / wl->ch : 0;
  int changed = col != wl->col || row != wl->row;
  wl->col = col;
  wl->row = row;
  return changed;
}

static void button(CTUI_WL *wl, int b, int down) {
  if (down && !wl->held) {
    SetCapture(wl->hwnd); /* a drag out of the window stays ours */
  }
  wl->held = down ? wl->held | 1u << b : wl->held & ~(1u << b);
  if (!down && !wl->held) {
    ReleaseCapture();
  }
  mouse_push(wl, down ? CTUI_MOUSE_PRESS : CTUI_MOUSE_RELEASE, b);
}

static LPCWSTR cursor_of(const char *name) {
  static const struct {
    const char *css;
    LPCWSTR idc;
  } map[] = {
      {"pointer", IDC_HAND},         {"text", IDC_IBEAM},
      {"vertical-text", IDC_IBEAM},  {"wait", IDC_WAIT},
      {"progress", IDC_APPSTARTING}, {"crosshair", IDC_CROSS},
      {"cell", IDC_CROSS},           {"help", IDC_HELP},
      {"not-allowed", IDC_NO},       {"no-drop", IDC_NO},
      {"move", IDC_SIZEALL},         {"all-scroll", IDC_SIZEALL},
      {"grab", IDC_SIZEALL},         {"grabbing", IDC_SIZEALL},
      {"ew-resize", IDC_SIZEWE},     {"e-resize", IDC_SIZEWE},
      {"w-resize", IDC_SIZEWE},      {"col-resize", IDC_SIZEWE},
      {"ns-resize", IDC_SIZENS},     {"n-resize", IDC_SIZENS},
      {"s-resize", IDC_SIZENS},      {"row-resize", IDC_SIZENS},
      {"nesw-resize", IDC_SIZENESW}, {"ne-resize", IDC_SIZENESW},
      {"sw-resize", IDC_SIZENESW},   {"nwse-resize", IDC_SIZENWSE},
      {"nw-resize", IDC_SIZENWSE},   {"se-resize", IDC_SIZENWSE},
  };
  for (size_t i = 0; name && i < sizeof map / sizeof *map; i++) {
    if (strcmp(name, map[i].css) == 0) {
      return map[i].idc;
    }
  }
  return IDC_ARROW;
}

void ctui_wl_pointer_shape(CTUI_WL *wl, const char *name) {
  wl->cursor = LoadCursorW(NULL, cursor_of(name));
  POINT p;
  RECT r;
  if (GetCursorPos(&p) && ScreenToClient(wl->hwnd, &p) &&
      GetClientRect(wl->hwnd, &r) && PtInRect(&r, p)) {
    SetCursor(wl->cursor);
  }
}

/* --- the frame --- */

/* the frame's thickness Windows keeps past the screen when maximized */
static int frame_px(const CTUI_WL *wl) {
  if (metrics_for_dpi) {
    return metrics_for_dpi(SM_CXFRAME, (UINT)wl->dpi) +
           metrics_for_dpi(SM_CXPADDEDBORDER, (UINT)wl->dpi);
  }
  return GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
}

static LRESULT hit(CTUI_WL *wl, LPARAM lp) {
  POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
  RECT r;
  ScreenToClient(wl->hwnd, &p);
  GetClientRect(wl->hwnd, &r);
  if (IsZoomed(wl->hwnd) || wl->band <= 0) {
    return HTCLIENT;
  }
  int b = wl->band * wl->dpi / 96;
  int top = p.y < b, bottom = p.y >= r.bottom - b;
  int left = p.x < b, right = p.x >= r.right - b;
  if (top) {
    return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
  }
  if (bottom) {
    return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
  }
  return left ? HTLEFT : right ? HTRIGHT : HTCLIENT;
}

static void states_update(CTUI_WL *wl) {
  unsigned s = wl->states & ~(unsigned)CTUI_WL_MAXIMIZED;
  wl->states = IsZoomed(wl->hwnd) ? s | CTUI_WL_MAXIMIZED : s;
}

static void focus_push(CTUI_WL *wl, int on) {
  wl->states = on ? wl->states | CTUI_WL_ACTIVATED
                  : wl->states & ~(unsigned)CTUI_WL_ACTIVATED;
  if (!wl->dpy.focus_events) {
    return;
  }
  QEV q;
  memset(&q, 0, sizeof q);
  q.ev.type = CTUI_FOCUS_EVENT;
  q.ev.scope = CTUI_EVENT_SCOPE_GLOBAL;
  q.ev.ev_source = "input";
  q.d.focus.focused = on;
  push(wl, &q);
}

static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  CTUI_WL *wl = (CTUI_WL *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  if (msg == WM_NCCREATE) {
    wl = ((CREATESTRUCTW *)lp)->lpCreateParams;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)wl);
    wl->hwnd = hwnd;
  }
  if (!wl) {
    return DefWindowProcW(hwnd, msg, wp, lp);
  }
  switch (msg) {
  case WM_CLOSE:
    wl->closed = 1;
    return 0;
  case WM_SIZE:
    states_update(wl);
    if (wp != SIZE_MINIMIZED) {
      int w = LOWORD(lp), h = HIWORD(lp);
      if (w > 0 && h > 0 && (w != wl->pw || h != wl->ph)) {
        wl->pw = w;
        wl->ph = h;
        wl->resized = 1;
      }
    }
    return 0;
  case WM_DPICHANGED: {
    wl->dpi = HIWORD(wp);
    const RECT *r = (const RECT *)lp;
    SetWindowPos(hwnd, NULL, r->left, r->top, r->right - r->left,
                 r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
    wl->resized = 1;
    return 0;
  }
  case WM_ACTIVATE:
    focus_push(wl, LOWORD(wp) != WA_INACTIVE);
    break;
  case WM_KILLFOCUS:
    wl->held = 0;
    break;
  case WM_NCCALCSIZE:
    if (wl->own && wp) {
      /* the client area the whole window; maximized, Windows' frame lies
       * past the screen's edges: inside it */
      if (IsZoomed(hwnd)) {
        NCCALCSIZE_PARAMS *p = (NCCALCSIZE_PARAMS *)lp;
        int f = frame_px(wl);
        p->rgrc[0].left += f;
        p->rgrc[0].top += f;
        p->rgrc[0].right -= f;
        p->rgrc[0].bottom -= f;
      }
      return 0;
    }
    break;
  case WM_NCHITTEST:
    if (wl->own) {
      return hit(wl, lp);
    }
    break;
  case WM_SETCURSOR:
    if (LOWORD(lp) == HTCLIENT) {
      SetCursor(wl->cursor ? wl->cursor : LoadCursorW(NULL, IDC_ARROW));
      return TRUE;
    }
    break;
  case WM_ERASEBKGND:
    return 1;
  case WM_PAINT:
    ValidateRect(hwnd, NULL);
    return 0;
  case WM_MOUSEMOVE: {
    if (!wl->tracking) {
      TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, hwnd, 0};
      wl->tracking = TrackMouseEvent(&t);
    }
    if (moved(wl, (short)LOWORD(lp), (short)HIWORD(lp))) {
      mouse_push(wl, CTUI_MOUSE_MOTION, held_button(wl));
    }
    return 0;
  }
  case WM_MOUSELEAVE:
    wl->tracking = 0;
    return 0;
  case WM_LBUTTONDOWN:
  case WM_LBUTTONUP:
    moved(wl, (short)LOWORD(lp), (short)HIWORD(lp));
    button(wl, 0, msg == WM_LBUTTONDOWN);
    return 0;
  case WM_MBUTTONDOWN:
  case WM_MBUTTONUP:
    moved(wl, (short)LOWORD(lp), (short)HIWORD(lp));
    button(wl, 1, msg == WM_MBUTTONDOWN);
    return 0;
  case WM_RBUTTONDOWN:
  case WM_RBUTTONUP:
    moved(wl, (short)LOWORD(lp), (short)HIWORD(lp));
    button(wl, 2, msg == WM_RBUTTONDOWN);
    return 0;
  case WM_XBUTTONDOWN:
  case WM_XBUTTONUP:
    moved(wl, (short)LOWORD(lp), (short)HIWORD(lp));
    button(wl,
           HIWORD(wp) == XBUTTON1 ? CTUI_MOUSE_BUTTON_BACK
                                  : CTUI_MOUSE_BUTTON_FORWARD,
           msg == WM_XBUTTONDOWN);
    return TRUE;
  case WM_MOUSEWHEEL:
    /* a notch is 120, away from the user positive */
    wl->wheel += (short)HIWORD(wp);
    for (; wl->wheel >= 120; wl->wheel -= 120) {
      mouse_push(wl, CTUI_MOUSE_SCROLL_UP, -1);
    }
    for (; wl->wheel <= -120; wl->wheel += 120) {
      mouse_push(wl, CTUI_MOUSE_SCROLL_DOWN, -1);
    }
    return 0;
  case WM_KEYDOWN:
  case WM_SYSKEYDOWN:
    wl->eat_char = 0;
    if (msg == WM_SYSKEYDOWN && wp == VK_F4 &&
        (GetKeyState(VK_MENU) & 0x8000)) {
      break; /* alt+F4: Windows' close (WM_CLOSE) */
    }
    if (key_down(wl, wp, lp)) {
      /* Enter, Esc, Tab, Backspace, a chord: their chars aren't more */
      wl->eat_char = char_follows(hwnd);
    }
    return 0; /* not DefWindowProc's: alt and F10 would open a menu */
  case WM_KEYUP:
  case WM_SYSKEYUP:
    return 0;
  case WM_CHAR:
  case WM_SYSCHAR:
    key_char(wl, wp, lp);
    return 0;
  case WM_DEADCHAR:
  case WM_SYSDEADCHAR:
    return 0; /* the char it makes comes next */
  default:
    break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

/* the window's size for a client area w x h real pixels, with its frame
 * as it is now */
static void outer(const CTUI_WL *wl, int w, int h, int *ow, int *oh) {
  RECT r = {0, 0, w, h};
  if (!wl->own) {
    DWORD style = (DWORD)GetWindowLongPtrW(wl->hwnd, GWL_STYLE);
    if (adjust_for_dpi) {
      adjust_for_dpi(&r, style, FALSE, 0, (UINT)wl->dpi);
    } else {
      AdjustWindowRectEx(&r, style, FALSE, 0);
    }
  }
  *ow = r.right - r.left;
  *oh = r.bottom - r.top;
}

/* --- the window --- */

CTUI_WL *ctui_wl_open(const char *title, const char *app_id, int w, int h,
                      char *err, unsigned n) {
  (void)app_id;
  if (!process_init()) {
    snprintf(err, n, "no window class (error %lu)", GetLastError());
    return NULL;
  }
  CTUI_WL *wl = calloc(1, sizeof *wl);
  WCHAR *t = wide(title ? title : "");
  if (!wl || !t) {
    free(wl);
    free(t);
    snprintf(err, n, "out of memory");
    return NULL;
  }
  wl->dpy.wl = wl;
  wl->dpi = 96;
  wl->states = CTUI_WL_ACTIVATED;
  wl->cursor = LoadCursorW(NULL, IDC_ARROW);
  HWND hwnd = CreateWindowExW(0, CLASS_NAME, t, WS_OVERLAPPEDWINDOW,
                              CW_USEDEFAULT, CW_USEDEFAULT, w, h, NULL, NULL,
                              GetModuleHandleW(NULL), wl);
  free(t);
  if (!hwnd) {
    snprintf(err, n, "no window (error %lu)", GetLastError());
    free(wl);
    return NULL;
  }
  if (dpi_for_window) {
    wl->dpi = (int)dpi_for_window(hwnd);
  }
  /* w x h logical pixels at the monitor's scale, the frame around them */
  int ow, oh;
  outer(wl, w * wl->dpi / 96, h * wl->dpi / 96, &ow, &oh);
  SetWindowPos(hwnd, NULL, 0, 0, ow, oh,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  RECT r;
  GetClientRect(hwnd, &r);
  wl->pw = r.right > 0 ? r.right : w;
  wl->ph = r.bottom > 0 ? r.bottom : h;
  wl->resized = 0;
  ShowWindow(hwnd, SW_SHOWNORMAL);
  ctui_logf(E_INF, "[CTUI:WIN32] - window %dx%d px at %d dpi @ tick %d\n",
            wl->pw, wl->ph, wl->dpi, ctui_tick_advance());
  return wl;
}

void ctui_wl_close(CTUI_WL *wl) {
  if (!wl) {
    return;
  }
  if (wl->hwnd) {
    SetWindowLongPtrW(wl->hwnd, GWLP_USERDATA, 0);
    DestroyWindow(wl->hwnd);
  }
  free(wl);
}

CTUI_WL_DPY *ctui_wl_dpy(CTUI_WL *wl) { return &wl->dpy; }
struct wl_display *ctui_wl_dpy_display(CTUI_WL_DPY *d) {
  (void)d;
  return NULL;
}
void ctui_wl_dpy_focus_events(CTUI_WL_DPY *d, int on) { d->focus_events = on; }
void ctui_wl_set_user(CTUI_WL *wl, void *user) { wl->user = user; }
void *ctui_wl_user(const CTUI_WL *wl) { return wl->user; }

int ctui_wl_size(CTUI_WL *wl, int *pw, int *ph) {
  *pw = wl->pw;
  *ph = wl->ph;
  int r = wl->resized;
  wl->resized = 0;
  return r;
}

void ctui_wl_logical(const CTUI_WL *wl, int *w, int *h) {
  *w = wl->pw * 96 / wl->dpi;
  *h = wl->ph * 96 / wl->dpi;
}

void ctui_wl_viewport(CTUI_WL *wl) { (void)wl; }
int ctui_wl_scale120(CTUI_WL *wl) { return scale120_of(wl); }

void ctui_wl_cell(CTUI_WL *wl, int cw, int ch) {
  wl->cw = cw;
  wl->ch = ch;
}

void ctui_wl_cell_origin(CTUI_WL *wl, int x, int y) {
  wl->cx0 = x;
  wl->cy0 = y;
}

/* FIFO's present paces the frames: nothing to wait for */
void ctui_wl_frame(CTUI_WL *wl) { (void)wl; }
void ctui_wl_frame_cancel(CTUI_WL *wl) { (void)wl; }
int ctui_wl_frame_waiting(const CTUI_WL *wl) {
  (void)wl;
  return 0;
}
int ctui_wl_flush(CTUI_WL *wl) {
  (void)wl;
  return 0;
}

int ctui_wl_closed(const CTUI_WL *wl) { return wl->closed; }
void ctui_wl_keep(CTUI_WL *wl) { wl->closed = 0; }

void ctui_wl_title(CTUI_WL *wl, const char *title) {
  WCHAR *t = wide(title ? title : "");
  if (t) {
    SetWindowTextW(wl->hwnd, t);
    free(t);
  }
}

void ctui_wl_decorate(CTUI_WL *wl, int own) {
  if (wl->own == own) {
    return;
  }
  /* the client area kept as it is: the window around it what changes */
  RECT r;
  GetClientRect(wl->hwnd, &r);
  wl->own = own;
  int ow, oh;
  outer(wl, r.right, r.bottom, &ow, &oh);
  SetWindowPos(wl->hwnd, NULL, 0, 0, ow, oh,
               SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

int ctui_wl_own_frame(const CTUI_WL *wl) { return wl->own; }
unsigned ctui_wl_states(const CTUI_WL *wl) { return wl->states; }
void ctui_wl_frame_edges(CTUI_WL *wl, int band) { wl->band = band; }

void ctui_wl_move(CTUI_WL *wl) {
  /* Windows' own move (its snapping), from the press being handled: its
   * loop has the release */
  wl->held &= ~1u;
  ReleaseCapture();
  SendMessageW(wl->hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
}

void ctui_wl_resize(CTUI_WL *wl, unsigned edges) {
  static const WPARAM ht[16] = {
      [CTUI_WL_EDGE_TOP] = HTTOP,
      [CTUI_WL_EDGE_BOTTOM] = HTBOTTOM,
      [CTUI_WL_EDGE_LEFT] = HTLEFT,
      [CTUI_WL_EDGE_RIGHT] = HTRIGHT,
      [CTUI_WL_EDGE_TOP | CTUI_WL_EDGE_LEFT] = HTTOPLEFT,
      [CTUI_WL_EDGE_TOP | CTUI_WL_EDGE_RIGHT] = HTTOPRIGHT,
      [CTUI_WL_EDGE_BOTTOM | CTUI_WL_EDGE_LEFT] = HTBOTTOMLEFT,
      [CTUI_WL_EDGE_BOTTOM | CTUI_WL_EDGE_RIGHT] = HTBOTTOMRIGHT,
  };
  if (edges < 16 && ht[edges]) {
    wl->held &= ~1u;
    ReleaseCapture();
    SendMessageW(wl->hwnd, WM_NCLBUTTONDOWN, ht[edges], 0);
  }
}

void ctui_wl_minimize(CTUI_WL *wl) { ShowWindow(wl->hwnd, SW_MINIMIZE); }

void ctui_wl_maximize(CTUI_WL *wl, int on) {
  ShowWindow(wl->hwnd, on ? SW_MAXIMIZE : SW_RESTORE);
}
