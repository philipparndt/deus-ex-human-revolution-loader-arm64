// Stall watchdog: explains a "frozen picture" (the game presents frames, but
// the image no longer changes, e.g. the simulation waits for something). See stall.c.
#pragma once
#include "cpu.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

extern _Atomic bool stall_capturing; // host calls are being recorded (host_dispatch)

// DXH_STALL=<seconds> (default 5 with the Metal renderer, 0 = off). Returns
// whether the renderer should report picture changes.
bool stall_init(void);
bool stall_enabled(void);
// The renderer compared the presented picture with the previous sample.
void stall_picture(bool changed);
// host_dispatch while stall_capturing: one host call of a guest thread.
void stall_capture_call(uint32_t id, const struct guest_regs *r);
// Logs the diagnostic now (also on SIGINFO: kill -INFO <pid>, Ctrl-T in a terminal).
void stall_report(const char *why);
