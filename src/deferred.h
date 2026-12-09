// Deferred EM_ASYNC-style callbacks and the event-loop inversion.
//
// emscripten_async_call() queues a funcref index/argument pair here; the host
// pump runs every callback and rAF turn on a root fiber so a main-thread futex
// wait can park that stack and be resumed by weblox_atomic_pump().  Callbacks
// already on a fiber are serviced inline; mco_resume stays on the host stack.
#ifndef WEBLOX_DEFERRED_H
#define WEBLOX_DEFERRED_H

#include "host.h"

#include "wasm-rt-impl.h"

int weblox_deferred_init(void);  // idempotent

// Fill lazily initialised funcref holes before calling a wasm export (such as
// FMOD_JS_MixFunction) from the host directly.  Workers already do this.
void weblox_deferred_fill_funcrefs(w2c_WebClient* inst);

// Run one queued callback on the current stack inside a wasm_rt_try guard and
// with the caller's runtime state saved/restored.  On a wasm trap, *trap is
// set and 0 is returned: no longjmp escapes while a caller holds a mutex.
// Returns 1 when a callback ran, 0 when the queue was empty or trapped.
int weblox_deferred_service(w2c_WebClient* inst, wasm_rt_trap_t* trap);

// Run the queue and one scheduled main_loop_iteration.  Returns the number of
// units of work performed.  Intended to be called from main.c's loop.
int weblox_deferred_pump(w2c_WebClient* inst);

// Diagnostic mailbox-ring probe (no-op unless WC_MBX_LOG=1).
void weblox_mailbox_probe(w2c_WebClient* inst, const char* when);


// A worker posted to the main thread's mailbox: drain it on the next pump.
void weblox_deferred_mailbox(void);

// `target == self` mailbox post: defer on main, mark this worker's own turn.
void weblox_deferred_mailbox_local(void);

// Worker-safe-point mailbox drain, called from emscripten_get_now.  A blocking
// worker never reaches the host loop, so posted messages must be checked here.
void weblox_worker_pump_mailbox(void);

// Service a worker's own event loop: mailbox turn, transport callbacks posted
// from the main pump, then `emscripten_async_call` callbacks filed by this
// worker.  Called from a worker's futex wait (every few ms) and from the
// worker harness loop, so a browser-style setTimeout can run on the worker
// that scheduled it instead of on main.
void weblox_worker_service(w2c_WebClient* inst);


// Mailbox registry (implemented in mailbox.c, declared here because there is
// no separate public mailbox header).
int weblox_mailbox_init(void);
void weblox_mailbox_set_main(u32 id);
int weblox_mailbox_signal(u32 id);
void weblox_mailbox_cleanup(u32 id);

// thread.c defers _emscripten_thread_init/_tls_init until a host call knows
// the instance (the import itself runs during instantiate, when it doesn't).
void weblox_thread_maybe_init_main(w2c_WebClient* inst);

// Worker threads that have been created and not yet returned.  Main must not
// free the shared memory while this is nonzero (a live worker's mailbox pump
// still reads it).
int weblox_threads_live(void);

/* Minimum time between engine turns (an FPS cap); 0 = uncapped. */
void weblox_deferred_set_turn_interval_ns(unsigned long long ns);

/* Pump passes that skipped the engine turn because the previous one was
 * still parked (diagnostics). */
unsigned long long weblox_deferred_turns_deferred(void);

#endif
