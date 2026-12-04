#ifndef CTUI_WIN_WAIT_H
#define CTUI_WIN_WAIT_H

/* Windows: what ctui_input_loop() waits on in select()'s place -- the
 * input source's handle (-1: none), the io watches' handles (io.h) and
 * the thread's window messages, at most timeout_ms (-1: no limit).
 * 0 timed out; 1 the source's handle or a message (its next() pumps
 * them); 2 a watch's, its handle into *which; -1 the wait failed.
 * Core-internal. */

#include <stdint.h>

int ctui_wait_win(intptr_t src, const intptr_t *watch, int n, long timeout_ms,
                  intptr_t *which);

#endif
