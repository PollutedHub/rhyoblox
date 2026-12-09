// Deferred queue and event-loop inversion.
//
// emscripten_async_call() and a worker's mailbox notification both file work
// here; callbacks are invoked through the instance's funcref table, never by
// hardcoded index.  The host pump runs every callback and rAF turn on a root
// fibre: a main-thread futex wait then parks that fibre and lets the host keep
// turning the event loop until weblox_atomic_pump() resumes it.  A callback
// already on a fibre is serviced inline, since mco_resume is only legal from
// the native host stack.
#include "deferred.h"
#include "abort_debug.h"
#include "asm_const.h"
#include "atomics.h"
#include "fibers.h"
#include "guest.h"
#include "webtransport.h"
#ifdef WEBLOX_USE_HTTP
#include "http.h"
#endif

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFERRED_LIMIT 4096
#define PUMP_LIMIT 32
#define LIVE_ROOT_LIMIT 64
#define MAILBOX_FN 0xFFFFFFFFu

typedef struct deferred_item {
  u32 fn;
  u32 arg;
} deferred_item;

static deferred_item g_queue[DEFERRED_LIMIT];
static unsigned g_head, g_tail;

// A worker's `emscripten_async_call` belongs to that worker's event loop, the
// way `setTimeout` does in a Web Worker.  Filing it in the main ring made the
// engine's connect kickoff (fn=138142, measured 2026-12-04, called by worker
// 61484496) run on main, so its WasmRna connection was created on the wrong
// thread and the callbacks never reached the worker.
#define WORKER_ASYNC_LIMIT 64
static _Thread_local deferred_item g_worker_async[WORKER_ASYNC_LIMIT];
static _Thread_local unsigned g_wa_head, g_wa_tail;

static void worker_async_push(u32 fn, u32 arg) {
  unsigned next = (g_wa_tail + 1) % WORKER_ASYNC_LIMIT;
  if (next == g_wa_head) {
    fprintf(stderr, "[def] worker queue full, dropping fn=%u\n", fn);
    return;
  }
  g_worker_async[g_wa_tail].fn = fn;
  g_worker_async[g_wa_tail].arg = arg;
  g_wa_tail = next;
}
static SDL_Mutex* g_lock;
static int g_def_log_cached = -1;
static int g_funcref_log_cached = -1;
// Browsers call rAF every frame regardless of schedule_main_loop.  Keep the
// flag set so the guest always gets a turn.
static volatile int g_scheduled = 1;
// WebClient.js `schedule_main_loop` runs a MessageChannel loop with a 1 ms
// floor between `main_loop_iteration` turns.  A host loop that runs as fast as
// the CPU allows calls the engine thousands of times per second instead of
// once per millisecond, which changes frame pacing and starves worker threads.
static Uint64 g_last_turn_ns;
/* Optional frame cap (--fps-cap / --background-fps): the shortest time
 * between two engine turns.  0 keeps the page's own pacing (a turn at most
 * every 1 ms, the engine schedules its frames itself). */
static Uint64 g_turn_interval_ns;
static Uint64 g_next_turn_ns;

void weblox_deferred_set_turn_interval_ns(unsigned long long ns) {
  if (ns != g_turn_interval_ns) g_next_turn_ns = 0;
  g_turn_interval_ns = ns;
}
// The browser only starts rAF turns after the page has configured the client.
// Running main_loop_iteration re-entrantly from a mailbox await inside
// wasm_call_ctors hits abort_js because the engine is not initialised yet.
static volatile int g_turns_ready;

typedef enum {
  ROOT_CALLBACK = 0,
  ROOT_TURN = 1
} root_kind;

// A callback that parks at a futex wait is not done with its C stack.  Keep
// its root handle (and the context passed to the root body) alive until the
// root finishes; reap them on every pump.
typedef struct {
  void* handle;
  void* arg;
  root_kind kind;
} live_root;

static live_root g_live_roots[LIVE_ROOT_LIMIT];

static int wc_def_log(void) {
  if (g_def_log_cached < 0) g_def_log_cached = getenv("WC_DEF_LOG") != NULL;
  return g_def_log_cached;
}
static int wc_funcref_log(void) {
  if (g_funcref_log_cached < 0)
    g_funcref_log_cached = getenv("WC_FUNCREF_LOG") != NULL;
  return g_funcref_log_cached;
}
void weblox_deferred_enable_turns(void) { g_turns_ready = 1; }

int weblox_deferred_turns_enabled(void) { return g_turns_ready != 0; }

// Emscripten leaves holes in the indirect function table for lazily
// initialised functions.  The proven C++ host fills them with the first
// populated funcref before the static constructors run; otherwise an early
// call_indirect traps in initialize().
void weblox_deferred_fill_funcrefs(w2c_WebClient* inst) {
  if (!inst) return;
  wasm_rt_funcref_table_t* table = &inst->w2c_0x5F_indirect_function_table;
  if (!table->data || table->size <= 1 || !table->data[1].func) return;
  const wasm_rt_funcref_t fill = table->data[1];
  u64 holes = 0;
  /* Index 0 is the wasm null funcref.  Filling it turns a null callback into
   * a wrong-signature call: the engine's `call_indirect` then reaches
   * func_types_eq_slowpath with expected type t0 and traps.  Leave it null
   * so a genuine null call still traps as a null call, not as a type error. */
  for (u64 i = 1; i < table->size; ++i) {
    if (!table->data[i].func) {
      if (holes < 8 && wc_funcref_log())
        fprintf(stderr, "[def] funcref hole %llu (filled with type %p)\n",
                (unsigned long long)i, (void*)fill.func_type);
      table->data[i] = fill;
      ++holes;
    }
  }
  if (holes && wc_funcref_log())
    fprintf(stderr, "[def] funcref holes=%llu size=%llu\n",
            (unsigned long long)holes, (unsigned long long)table->size);
  (void)holes;
}

int weblox_deferred_init(void) {
  if (!g_lock) g_lock = SDL_CreateMutex();
  return g_lock != NULL;
}

static void queue_push(u32 fn, u32 arg) {
  if (!weblox_deferred_init()) return;
  SDL_LockMutex(g_lock);
  unsigned next = (g_tail + 1) % DEFERRED_LIMIT;
  if (next != g_head) {
    g_queue[g_tail].fn = fn;
    g_queue[g_tail].arg = arg;
    g_tail = next;
  } else {
    fprintf(stderr, "[def] queue full, dropping fn=%u\n", fn);
  }
  SDL_UnlockMutex(g_lock);
}

// Peek only for logging: the pump is the sole consumer, so the head is stable
// while it decides which root to launch.
static int queue_peek(deferred_item* item) {
  if (!g_lock) return 0;
  SDL_LockMutex(g_lock);
  int have = g_head != g_tail;
  if (have && item) *item = g_queue[g_head];
  SDL_UnlockMutex(g_lock);
  return have;
}

void w2c_env_emscripten_async_call(struct w2c_env* env, u32 fn, u32 arg,
                                   u32 timeout_ms) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_emscripten_async_call", (u64)(uintptr_t)env, (u64)fn, (u64)arg, (u64)timeout_ms);
  (void)env;
  (void)timeout_ms;
  {
    w2c_WebClient* inst = weblox_fiber_instance();
    if (wc_def_log())
      fprintf(stderr, "[def] async_call fn=%u arg=%u timeout=%u main=%d ptr=%u\n",
              fn, arg, timeout_ms, weblox_fiber_on_main_thread(),
              inst ? w2c_WebClient_pthread_self(inst) : 0);
  }
  if (weblox_fiber_on_main_thread())
    queue_push(fn, arg);
  else
    worker_async_push(fn, arg);
}

void w2c_env_schedule_main_loop(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_schedule_main_loop", (u64)(uintptr_t)env);
  (void)env;
  g_scheduled = 1;
}

void weblox_deferred_mailbox(void) { queue_push(MAILBOX_FN, 0); }

// A `target == self` post is a mailbox turn for the posting thread.  Main has
// the deferred ring; a worker's turn belongs to its own instance, so it is
// marked here and drained at the worker's next safe point.  Filing it in the
// main ring made check_mailbox run against main's instance instead.
static _Thread_local int g_local_mailbox_pending;

void weblox_deferred_mailbox_local(void) {
  if (weblox_fiber_on_main_thread()) {
    weblox_deferred_mailbox();
    return;
  }
  g_local_mailbox_pending = 1;
}

void weblox_worker_service(w2c_WebClient* inst) {
  if (!inst) inst = weblox_fiber_instance();
  if (!inst || weblox_fiber_on_main_thread()) return;
  static _Thread_local int in_service;
  if (in_service) return;
  in_service = 1;
  g_local_mailbox_pending = 0;
  weblox_runtime_state saved;
  weblox_runtime_capture(&saved);
  wasm_rt_trap_t trap = wasm_rt_impl_try();
  if (trap == WASM_RT_TRAP_NONE) {
    w2c_WebClient_0x5Femscripten_check_mailbox(inst);
#ifdef WEBLOX_USE_HTTP
    /* A worker's fetch completion is queued on the worker's own thread and
     * must run there, against the worker's instance, exactly as a Web Worker
     * drains its own XHR tasks. */
    weblox_http_pump(inst);
#endif
    weblox_wt_dispatch_pending();
    wasm_rt_funcref_table_t* table = &inst->w2c_0x5F_indirect_function_table;
    for (int i = 0; i < 8 && g_wa_head != g_wa_tail; ++i) {
      deferred_item item = g_worker_async[g_wa_head];
      g_wa_head = (g_wa_head + 1) % WORKER_ASYNC_LIMIT;
      if (item.fn < table->size && table->data[item.fn].func) {
        wasm_rt_funcref_t* ref = &table->data[item.fn];
        if (wc_def_log())
          fprintf(stderr, "[def] worker run fn=%u ptr=%u\n", item.fn,
                  w2c_WebClient_pthread_self(inst));
        ((void (*)(void*, u32))ref->func)(ref->module_instance, item.arg);
      }
    }
  }
  weblox_runtime_restore(&saved);
  in_service = 0;
}

void weblox_worker_pump_mailbox(void) {
  // Main-thread work is driven by the host loop; only workers need this.
  if (weblox_fiber_on_main_thread()) return;
  static __thread int in_pump;
  if (in_pump) return;
  in_pump = 1;
  weblox_worker_service(weblox_fiber_instance());
  in_pump = 0;
}

int weblox_deferred_service(w2c_WebClient* inst, wasm_rt_trap_t* trap) {
  if (!inst) return 0;
  if (!weblox_deferred_init()) return 0;
  if (trap) *trap = WASM_RT_TRAP_NONE;

  deferred_item item;
  SDL_LockMutex(g_lock);
  if (g_head == g_tail) {
    SDL_UnlockMutex(g_lock);
    return 0;
  }
  item = g_queue[g_head];
  g_head = (g_head + 1) % DEFERRED_LIMIT;
  SDL_UnlockMutex(g_lock);
  if (wc_def_log()) fprintf(stderr, "[def] service fn=%u arg=%u\n", item.fn, item.arg);

  weblox_runtime_state saved;
  weblox_runtime_capture(&saved);
  wasm_rt_trap_t caught = wasm_rt_impl_try();
  if (caught == WASM_RT_TRAP_NONE) {
    if (item.fn == MAILBOX_FN) {
      // A worker's sync-on-main asm const is queued ahead of the guest
      // mailbox; running it first matches the page's mailbox turn.
      weblox_asm_const_run_pending();
      w2c_WebClient_0x5Femscripten_check_mailbox(inst);
    } else if (item.fn < inst->w2c_0x5F_indirect_function_table.size) {
      wasm_rt_funcref_t* entry =
          &inst->w2c_0x5F_indirect_function_table.data[item.fn];
      if (entry->func)
        ((void (*)(void*, u32))entry->func)(entry->module_instance, item.arg);
    } else {
      fprintf(stderr, "[def] bad funcref index %u\n", item.fn);
    }
  }
  weblox_runtime_restore(&saved);
  if (caught != WASM_RT_TRAP_NONE) {
    fprintf(stderr, "[def] callback trapped: %s\n",
            wasm_rt_strerror(caught));
    if (trap) *trap = caught;
    return 0;
  }
  return 1;
}

// Root body for one queued callback.  The context is heap allocated by the
// pump so it stays valid if this callback parks and resumes on a later turn.
typedef struct {
  w2c_WebClient* inst;
  u32 fn;
} callback_ctx;

static void callback_root(void* arg) {
  callback_ctx* ctx = (callback_ctx*)arg;
  if (wc_def_log()) fprintf(stderr, "[def] root fn=%u\n", ctx->fn);
  wasm_rt_trap_t trap = WASM_RT_TRAP_NONE;
  if (!weblox_deferred_service(ctx->inst, &trap) &&
      trap != WASM_RT_TRAP_NONE)
    fprintf(stderr, "[def] root fn=%u trapped: %s\n", ctx->fn,
            wasm_rt_strerror(trap));
}

// Root body for the single rAF turn.  root_body() owns the outer WABT guard;
// this inner guard reports the trap without letting a longjmp escape while a
// host lock is held, and the saved runtime state restores the root's guard.
typedef struct {
  w2c_WebClient* inst;
} turn_ctx;

static void turn_root(void* arg) {
  turn_ctx* ctx = (turn_ctx*)arg;
  if (wc_def_log()) fprintf(stderr, "[def] root fn=main_loop_iteration\n");
  weblox_runtime_state saved;
  weblox_runtime_capture(&saved);
  wasm_rt_trap_t caught = wasm_rt_impl_try();
  if (caught == WASM_RT_TRAP_NONE) {
    w2c_WebClient_main_loop_iteration(ctx->inst);
  } else {
    fprintf(stderr, "[def] main_loop_iteration trapped: %s\n",
            wasm_rt_strerror(caught));
  }
  weblox_runtime_restore(&saved);
}

// True when this stack already belongs to a fibre.  Guest/root fibres may only
// mco_yield; starting a root from one would resume a coroutine from a
// coroutine and abandon the caller's stack.
static int on_root(void) {
  return weblox_fiber_on_root() || !weblox_fiber_on_host_stack();
}

static int live_root_count(void) {
  int count = 0;
  for (int i = 0; i < LIVE_ROOT_LIMIT; ++i)
    if (g_live_roots[i].handle) ++count;
  return count;
}

// A parked turn root is still inside main_loop_iteration.  The browser glue
// schedules the next message-channel turn only after that promise resolves, so
// starting another turn here would run two main loops on the same instance;
// measured 2026-12-05 this re-entered the RSL task queue and panicked with
// `4472ae0-Event,10`.  Callback roots may still run while a turn is parked.
static unsigned long long g_turns_deferred;
unsigned long long weblox_deferred_turns_deferred(void) { return g_turns_deferred; }
static int live_turn_root(void) {
  for (int i = 0; i < LIVE_ROOT_LIMIT; ++i)
    if (g_live_roots[i].handle && g_live_roots[i].kind == ROOT_TURN) return 1;
  return 0;
}

static void reap_roots(void) {
  for (int i = 0; i < LIVE_ROOT_LIMIT; ++i) {
    live_root* slot = &g_live_roots[i];
    if (!slot->handle || !weblox_root_done(slot->handle)) continue;
    if (weblox_trace()) fprintf(stderr, "[def] root done kind=%d\n", (int)slot->kind);
    weblox_root_free(slot->handle);
    free(slot->arg);
    memset(slot, 0, sizeof *slot);
  }
}

// Take ownership of arg whether or not the root could be started.  Returns 1
// when a unit of guest work was started, 0 when the queue/registry was full or
// a root could not be allocated.
static int launch_root(w2c_WebClient* inst, void (*fn)(void*), void* arg,
                       root_kind kind) {
  if (!arg) return 0;
  if (!weblox_fiber_on_host_stack()) {
    fprintf(stderr, "[def] root skipped: already on fibre\n");
    free(arg);
    return 0;
  }
  int live = live_root_count();
  if (live >= LIVE_ROOT_LIMIT) {
    fprintf(stderr, "[def] root saturated live=%d limit=%d\n", live,
            LIVE_ROOT_LIMIT);
    free(arg);
    return 0;
  }
  void* handle = weblox_run_on_root(inst, fn, arg);
  if (!handle) {
    fprintf(stderr, "[def] root create failed\n");
    free(arg);
    return 0;
  }
  if (weblox_root_done(handle)) {
    weblox_root_free(handle);
    free(arg);
    return 1;
  }
  // The root parked: keep its stack and argument alive until it is resumed
  // and finishes.  Capacity was checked above, so a free slot exists.
  for (int i = 0; i < LIVE_ROOT_LIMIT; ++i) {
    if (g_live_roots[i].handle) continue;
    g_live_roots[i].handle = handle;
    g_live_roots[i].arg = arg;
    g_live_roots[i].kind = kind;
    return 1;
  }
  fprintf(stderr, "[def] root registry saturated; handle leaked alive\n");
  return 1;
}

/* Diagnostic: read the calling thread's mailbox struct (TCB+104) and its
 * 12-byte task ring.  `WC_MBX_LOG=1` prints every change; a mailbox that never
 * fills is why a worker's main-thread task can never run. */
void weblox_mailbox_probe(w2c_WebClient* inst, const char* when) {
  if (!inst || !getenv("WC_MBX_LOG")) return;
  const unsigned char* t = guest_ptr(inst->w2c_g3 + 104u, 4);
  u32 mb = 0;
  if (t) memcpy(&mb, t, 4);
  const unsigned char* m = mb ? guest_ptr(mb, 56) : NULL;
  if (!m) {
    fprintf(stderr, "[mbx] %s tcb=%u mb=%u (unreadable)\n", when,
            inst->w2c_g3, mb);
    return;
  }
  u32 head, tail, cap;
  memcpy(&head, m + 44, 4);
  memcpy(&tail, m + 48, 4);
  memcpy(&cap, m + 40, 4);
  if (cap && head < cap) {
    u32 base = 0;
    memcpy(&base, m + 36, 4);
    for (u32 i = head; i != tail && i < cap; i = (i + 1) % cap) {
      const unsigned char* rec = guest_ptr(base + i * 12u, 12);
      if (!rec) break;
      u32 w0, w1, fn;
      memcpy(&w0, rec, 4);
      memcpy(&w1, rec + 4, 4);
      memcpy(&fn, rec + 8, 4);
      fprintf(stderr, "[mbx] %s rec[%u] w0=%u w1=%u fn=%u\n", when, i, w0, w1,
              fn);
    }
  }
  static _Thread_local u32 last_mb, last_head, last_tail;
  if (mb != last_mb) {
    fprintf(stderr, "[mbx] %s tcb=%u mb=%u cap=%u head=%u tail=%u table=%llu\n",
            when, inst->w2c_g3, mb, cap, head, tail,
            (unsigned long long)inst->w2c_0x5F_indirect_function_table.size);
    fprintf(stderr, "[mbx] words:");
    for (int i = 0; i < 14; ++i) {
      u32 w = 0;
      memcpy(&w, m + i * 4, 4);
      fprintf(stderr, " %u", w);
    }
    fprintf(stderr, "\n");
    last_mb = mb;
  } else if (head != last_head || tail != last_tail) {
    fprintf(stderr, "[mbx] %s mb=%u head=%u tail=%u\n", when, mb, head, tail);
  }
  last_head = head;
  last_tail = tail;
}

int weblox_deferred_pump(w2c_WebClient* inst) {
  if (!inst) inst = weblox_fiber_instance();
  if (!inst) return 0;
  weblox_fiber_set_instance(inst);
  weblox_thread_maybe_init_main(inst);
  if (weblox_fiber_on_main_thread()) SDL_PumpEvents();

  // A main-thread futex wait parks its root instead of blocking this loop.
  // Resume any woken/expired waiters before running the next engine turn.
  weblox_atomic_pump();
  reap_roots();

  // The Rust oracle drains the mailbox on every turn (its pump_mailbox).
  // Emscripten's message ring lives in guest memory and may be appended
  // without a fresh postmessage notification, so a deferred callback alone
  // can miss it.  Running the guest's check export here is harmless when the
  // queue is empty and keeps proxy calls (HTTP, CORS) flowing.
  if (weblox_fiber_on_main_thread()) {
    weblox_runtime_state saved;
    weblox_runtime_capture(&saved);
    wasm_rt_trap_t caught = wasm_rt_impl_try();
    if (caught == WASM_RT_TRAP_NONE) {
      weblox_asm_const_run_pending();
      weblox_mailbox_probe(inst, "before");
      w2c_WebClient_0x5Femscripten_check_mailbox(inst);
      weblox_mailbox_probe(inst, "after");
    }
    weblox_runtime_restore(&saved);
  }

  int ran = 0;
  // A callback may legitimately queue another one (or re-arm a futex).  Bound
  // the drain so a self-sustaining chain cannot spin the host forever.
  for (int i = 0; i < PUMP_LIMIT; ++i) {
    deferred_item item;
    if (!queue_peek(&item)) break;
    if (on_root()) {
      // Nested pump from a callback/mailbox await: service inline on the
      // current (parkable) root instead of nesting mco_resume.
      fprintf(stderr, "[def] root fn=%u inline\n", item.fn);
      wasm_rt_trap_t trap = WASM_RT_TRAP_NONE;
      if (!weblox_deferred_service(inst, &trap)) break;
      ++ran;
      if (trap != WASM_RT_TRAP_NONE) break;
    } else {
      callback_ctx* ctx = calloc(1, sizeof *ctx);
      if (!ctx) break;
      ctx->inst = inst;
      ctx->fn = item.fn;
      if (!launch_root(inst, callback_root, ctx, ROOT_CALLBACK)) break;
      ++ran;
    }
  }

  if (g_scheduled && g_turns_ready) {
    if (on_root()) {
      // A nested pump must not re-enter an engine turn while its caller is
      // suspended inside one; the outer turn will schedule the next one.
    } else if (live_turn_root()) {
      // The previous turn is parked inside main_loop_iteration.  The browser
      // only schedules the next turn after its promise resolves; launching a
      // second one re-enters the RSL task queue and panics.
      ++g_turns_deferred;
      if (wc_def_log())
        fprintf(stderr, "[def] turn deferred: previous turn still parked\n");
    } else if (g_last_turn_ns &&
               SDL_GetTicksNS() - g_last_turn_ns < 1000000ull) {
      // A turn ran less than a millisecond ago; WebClient.js would still be
      // waiting in its 1 ms timer.  Callbacks and mailbox work above still run.
    } else if (g_turn_interval_ns && g_next_turn_ns &&
               SDL_GetTicksNS() < g_next_turn_ns) {
      // FPS cap: not this turn's slot yet.  Mailbox and callbacks still run.
    } else {
      g_last_turn_ns = SDL_GetTicksNS();
      if (g_turn_interval_ns) {
        /* Keep a steady cadence: the next slot follows the previous one, and
         * a turn that ran long does not make the next one wait a full slot. */
        if (!g_next_turn_ns || g_last_turn_ns - g_next_turn_ns > g_turn_interval_ns)
          g_next_turn_ns = g_last_turn_ns;
        g_next_turn_ns += g_turn_interval_ns;
      }
      turn_ctx* ctx = calloc(1, sizeof *ctx);
      if (ctx) {
        ctx->inst = inst;
        if (launch_root(inst, turn_root, ctx, ROOT_TURN)) ++ran;
      }
    }
  }

  // A resumed root may have made another waiter ready.  Hand it a turn now
  // rather than waiting a whole frame, still on the host stack only.
  weblox_atomic_pump();
  reap_roots();
  return ran;
}
