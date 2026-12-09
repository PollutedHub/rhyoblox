// Shared declarations for the C host.  WC.h is a C header, so no extern "C"
// wrapper (or C++ compatibility shim) is needed anywhere in this project.
#ifndef WEBLOX_HOST_H
#define WEBLOX_HOST_H

#include "WC.h"

/* Phones: Android (__ANDROID__) and iPhone (WEBLOX_IOS, set by CMake for an
 * iOS build).  Both run the page's mobile layout and touch input, and draw
 * with WebGPU only (no GLES context). */
#if defined(__ANDROID__) || defined(WEBLOX_IOS)
#define WEBLOX_MOBILE 1
#endif

extern wasm_rt_shared_memory_t g_mem;
extern struct w2c_env g_env;
extern struct w2c_wasi__snapshot__preview1 g_wasi;
extern w2c_WebClient* weblox_instance;

void* weblox_mem_base(void);

/* The engine instance that belongs to the calling thread.  Every thread
 * (main and each worker) has its own w2c_WebClient: its own shadow-stack
 * pointer, TLS base and allocator thread state.  Host code that calls into
 * the guest - malloc/free above all - must use this one, never the global
 * `weblox_instance` (which is main's) from a worker: that runs on main's
 * guest stack while main is using it and corrupts it (2026-12-08). */
w2c_WebClient* weblox_current_instance(void);

/* WEBLOX_TRACE=1 turns on the per-event plumbing traces (futex waits, fiber
 * park/resume, every fetch, QUIC stream chatter).  They ran at ~240 lines/s
 * into an unbuffered log on the main thread, costing frame time and burying
 * the lines that matter; off by default since 2026-12-08. */
int weblox_trace(void);
uint64_t weblox_mem_size(void);

// WebClient.js starts with lastPointerType = "mouse" and updates it on every
// pointer event; is_mouse_sourced_event() reads that state.  The SDL event pump
// reports the same three sources, so the C host keeps the state here.
enum {
  WEBLOX_POINTER_MOUSE = 0,
  WEBLOX_POINTER_TOUCH = 1,
  WEBLOX_POINTER_PEN = 2
};

void weblox_pointer_source_reset(void);
void weblox_pointer_source_mouse(void);
void weblox_pointer_source_touch(void);
// contact: 1 for down, 0 for up/cancel, -1 for motion/axis/buttons.
void weblox_pointer_source_pen(int contact);

// Append a crash line to weblox-crash.log (WC_CRASH_LOG overrides the path)
// and mirror it to stderr.  A launcher that discards stderr must not be the
// only record of the engine's report_crash strings.
void weblox_crash_log(const char* fmt, ...);

#endif
