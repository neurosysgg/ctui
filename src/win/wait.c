/* ctui_input_loop()'s wait on Windows (wait.h): windows.h kept out
 * of input.c, whose names it would clash with. */
#include "wait.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int ctui_wait_win(intptr_t src, const intptr_t *watch, int n, long timeout_ms,
                  intptr_t *which) {
  HANDLE h[MAXIMUM_WAIT_OBJECTS - 1];
  int count = 0;
  if (src != -1) {
    h[count++] = (HANDLE)src;
  }
  for (int i = 0; i < n && count < MAXIMUM_WAIT_OBJECTS - 1; i++) {
    h[count++] = (HANDLE)watch[i];
  }
  const DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
  /* MWMO_INPUTAVAILABLE: messages already in the queue count, not only
   * those come since it was last looked at */
  const DWORD r = MsgWaitForMultipleObjectsEx((DWORD)count, h, ms, QS_ALLINPUT,
                                              MWMO_INPUTAVAILABLE);
  if (r == WAIT_TIMEOUT) {
    return 0;
  }
  if (r == WAIT_OBJECT_0 + (DWORD)count) {
    return 1; /* the thread's messages: the window's */
  }
  if (r < WAIT_OBJECT_0 + (DWORD)count) {
    const int i = (int)(r - WAIT_OBJECT_0);
    if (src != -1 && i == 0) {
      return 1;
    }
    *which = (intptr_t)h[i];
    return 2;
  }
  return -1;
}
