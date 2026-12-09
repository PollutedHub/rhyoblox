// Emscripten worker threads: one wasm2c instance per pthread, sharing g_mem.
//
// TLS/table/globals are per worker just as they are per Web Worker in the
// browser.  The only guest fields read are the pthread struct's stack top,
// stack size and "started" flag; all wasm work still goes through generated
// exports and imports.
#include "weblox_thread.h"
#include "deferred.h"
#include "abort_debug.h"
#include "fibers.h"
#include "guest.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <stdlib.h>

typedef struct worker {
  w2c_WebClient inst;
  u32 pthread_ptr;
  u32 start;
  u32 arg;
  int number;           /* 1-based creation order, as in "[pthread] thread #N" */
  const char* role;     /* what the engine uses this thread for, if known */
  // The page's `__pthread_create_js` is a suspending import: the caller's
  // promise resolves only once the new worker has loaded the module and run
  // its `cmd:2` init.  Ours returns before the thread exists at all, so the
  // engine can go on to use a thread that has not started yet.
  SDL_Semaphore* ready;
} worker;

static u32 read_guest_u32(u32 address) {
  unsigned char* p = guest_ptr(address, 4);
  u32 value = 0;
  if (p) memcpy(&value, p, 4);
  return value;
}

static u32 g_pending_main_ptr;
static SDL_AtomicInt g_thread_seq;

/* Start-routine table indices of the engine's threads, as measured on
 * version-aef21dbbee1e453e (docs/FINDINGS.md): they change with every engine
 * build, so an unknown index is simply reported as "worker". */
static const char* thread_role(u32 start) {
  switch (start) {
    case 531: return "job-pool";
    case 138141: return "network-rna";
    case 153932: return "http-fetch";
    case 153721: return "engine-service";
    default: return "worker";
  }
}
static int g_pending_main_init;

// Worker threads still running.  A returned start routine does not let the
// engine forget the thread: it may still post a mailbox turn to that TCB
// (measured on the HTTP worker), so the instance must stay alive.  Main uses
// this count to skip freeing the shared memory under a live pump.
static SDL_AtomicInt g_workers_live;

int weblox_threads_live(void) { return SDL_GetAtomicInt(&g_workers_live); }

static void guarded_call(w2c_WebClient* inst, void (*fn)(w2c_WebClient*)) {
  weblox_runtime_state saved;
  weblox_runtime_capture(&saved);
  wasm_rt_trap_t trap = wasm_rt_impl_try();
  if (trap == WASM_RT_TRAP_NONE) {
    fn(inst);
  } else {
    fprintf(stderr, "[thread] wasm trap: %s\n", wasm_rt_strerror(trap));
  }
  weblox_runtime_restore(&saved);
}

/* canBlock for the main thread.  WebClient.js `us` (the page's
 * _emscripten_init_main_thread_js) passes `r`, which is true only if a
 * synchronous Atomics.wait succeeds - and on a page's main thread it throws -
 * so Chrome runs the engine's main thread with canBlock=0:
 *   function us(e){...var r=!je;try{Atomics.wait(m,0,0,0),r=!0}catch{}
 *                  sn(e,!fe,1,r,262144,!1),U.threadInitTLS()}
 * The host used to pass 1.  The engine then waited on main with a raw
 * memory.atomic.wait, which the host can only service by running other
 * callbacks nested inside that wait - a re-entry Chrome never does - instead
 * of its own main-thread paths (emscripten's busy-wait for pthread locks,
 * __asyncjs__rbxFutexWaitMainJspi for JSPI waits).  That nesting is the
 * suspected source of `RSL - panic: 4472ae0-Event,10`, which hits the main
 * thread (2026-12-09: after 721 s in game, tid f362c0 = main).
 * WEBLOX_MAIN_CAN_BLOCK=1 restores the old value. */
static void thread_init_fn(w2c_WebClient* inst) {
  const char* e = getenv("WEBLOX_MAIN_CAN_BLOCK");
  const u32 can_block = (e && *e == '1') ? 1u : 0u;
  fprintf(stderr, "[thread] main canBlock=%u%s\n", can_block,
          can_block ? " (WEBLOX_MAIN_CAN_BLOCK)" : " (as in Chrome)");
  w2c_WebClient_0x5Femscripten_thread_init(inst, g_pending_main_ptr, 1u, 1u,
                                            can_block, 262144u, 0u);
}

static void tls_init_fn(w2c_WebClient* inst) {
  w2c_WebClient_0x5Femscripten_tls_init(inst);
}

void weblox_thread_maybe_init_main(w2c_WebClient* inst) {
  if (!g_pending_main_init || !inst) return;
  g_pending_main_init = 0;
  guarded_call(inst, thread_init_fn);
  guarded_call(inst, tls_init_fn);
  fprintf(stderr, "[thread] main init deferred to instance=%p\n",
          (void*)inst);
}

// The worker's wasm entry runs on its own root fibre.  That gives this thread
// its own continuation registry: create/transfer keys filed by the entry and
// by any fibre it creates resolve here and never in the main thread's table.
static void worker_entry_fn(void* arg) {
  worker* w = (worker*)arg;
  wasm_rt_funcref_table_t* table = &w->inst.w2c_0x5F_indirect_function_table;
  if (w->start < table->size && table->data[w->start].func) {
    wasm_rt_funcref_t* entry = &table->data[w->start];
    fprintf(stderr, "[thread] start root ptr=%u start=%u key=%u rel=%td\n",
            w->pthread_ptr, w->start, weblox_fiber_current_key(),
            (ptrdiff_t)((uintptr_t)entry->func -
                        (uintptr_t)&w2c_env_emscripten_asm_const_int));
    ((void (*)(void*, u32))entry->func)(entry->module_instance, w->arg);
    fprintf(stderr, "[thread] start routine returned ptr=%u start=%u\n",
            w->pthread_ptr, w->start);
  } else {
    fprintf(stderr, "[thread] bad start index %u\n", w->start);
  }
}

static int SDLCALL worker_main(void* param) {
  worker* w = (worker*)param;
  SDL_AtomicIncRef(&g_workers_live);
  weblox_fiber_init_worker(&w->inst);
  wasm_rt_init_thread();
  wasm2c_WebClient_instantiate(&w->inst, &g_env, &g_wasi);
  // The generated table has holes for lazily initialised functions.  The main
  // instance fills them before its ctors; a worker can call one of those slots
  // as soon as its start routine runs, so fill them here too.  Running the full
  // ctor export here is wrong: it re-registers this worker as the UI thread.
  {
    extern void weblox_deferred_fill_funcrefs(w2c_WebClient*);
    weblox_deferred_fill_funcrefs(&w->inst);
  }

  // Offsets are relative to the guest pthread struct passed to the import,
  // exactly as in v3-wasm2c/thread.c and cpp/thread_host.cpp.
  const u32 top = read_guest_u32(w->pthread_ptr + 48);
  const u32 bottom = read_guest_u32(w->pthread_ptr + 52);
  if (top && top > bottom) {
    w2c_WebClient_set_stack_limits(&w->inst, top, top - bottom);
    w2c_WebClient_set_stack_ptr(&w->inst, top);
  }
  guest_put_u32(w->pthread_ptr + 112, 1);  // pthread "started" flag
  fprintf(stderr,
          "[thread] #%d %s started: os_tid=%llu pthread=%u start=%u "
          "guest_stack=%x..%x\n",
          w->number, w->role, (unsigned long long)SDL_GetCurrentThreadID(),
          w->pthread_ptr, w->start, top, bottom);

  {
    weblox_runtime_state saved;
    weblox_runtime_capture(&saved);
    wasm_rt_trap_t init_trap = wasm_rt_impl_try();
    if (init_trap != WASM_RT_TRAP_NONE)
      fprintf(stderr, "[thread] worker init trapped: %s\n",
              wasm_rt_strerror(init_trap));
    else {
    // `cmd:2` in WebClient.js calls
    // `sn(ptr,0,0,1,0,0)`: isMainThread=0, isRuntime=0, canWait=1.
    // isRuntime=1 made every worker report itself as the main runtime
    // thread (`emscripten_is_main_runtime_thread()`), which sends the
    // engine's proxying down the inline path.
    w2c_WebClient_0x5Femscripten_thread_init(&w->inst, w->pthread_ptr, 0u, 0u,
                                              1u, 0u, 0u);
    w2c_WebClient_0x5Femscripten_tls_init(&w->inst);
    }
    weblox_runtime_restore(&saved);
  }
  // WC_TLS_LOG: does the guest's own pthread_self() see this worker's TCB?
  // The engine keys its thread dispatch on that value; if it reads the main
  // TCB here, a task meant for this worker is posted to main instead.
  if (getenv("WC_TLS_LOG"))
    fprintf(stderr, "[thread] tls ptr=%u pthread_self=%u inst=%p\n",
            w->pthread_ptr, w2c_WebClient_pthread_self(&w->inst),
            (void*)&w->inst);

  // The page's worker glue arms the worker's mailbox before the start
  // routine: `cmd:2` is `_o(ptr), sn(ptr,0,0,1,0,0), U.threadInitTLS(),
  // Fr(ptr), yr||(Fi(), yr=!0); await mo(start_routine,arg)`, `Fr` is
  // `_emscripten_thread_mailbox_await` and it only arms an
  // `Atomics.waitAsync` on the thread's mailbox word.
  w2c_env_0x5Femscripten_thread_mailbox_await(&g_env, w->pthread_ptr);

  // The same handler runs `_embind_initialize_bindings()` once per
  // worker, before the start routine (`Fi()` in the quote above).  Static constructors run only on the
  // main thread (`gn()` is `!E && __wasm_call_ctors`, and `E` is true in a
  // worker), so the shared C++ stores are already initialised, but embind's
  // registered-type and function tables are per realm.  A worker without
  // this call cannot invoke an embind-registered function, and the engine's
  // HTTP worker never reaches `emscripten_start_fetch`.
  {
    weblox_runtime_state saved;
    weblox_runtime_capture(&saved);
    wasm_rt_trap_t trap = wasm_rt_impl_try();
    if (trap == WASM_RT_TRAP_NONE) {
      w2c_WebClient_0x5Fembind_initialize_bindings(&w->inst);
      fprintf(stderr, "[thread] embind init ptr=%u inst=%p\n",
              w->pthread_ptr, (void*)&w->inst);
    } else
      fprintf(stderr, "[thread] embind init trap: %s\n",
              wasm_rt_strerror(trap));
    weblox_runtime_restore(&saved);
  }

  if (w->ready) SDL_SignalSemaphore(w->ready);
  // WC_MBX_LOG: the engine dispatches to a thread id; compare that id with
  // this worker's TCB and its TCB+104 mailbox pointer.
  if (getenv("WC_MBX_LOG")) weblox_mailbox_probe(&w->inst, "worker-start");

  void* root = weblox_run_on_root(&w->inst, worker_entry_fn, w);
  fprintf(stderr, "[thread] root finished ptr=%u start=%u done=%d live=%d\n",
          w->pthread_ptr, w->start, root ? weblox_root_done(root) : -1,
          weblox_fiber_live_runtime());
  if (!root) {
    fprintf(stderr, "[thread] start root failed ptr=%u start=%u\n",
            w->pthread_ptr, w->start);
  } else if (weblox_root_done(root)) {
    weblox_root_free(root);
    // In the page a worker whose start routine returns ends its JS thread.
    // This host has no such thread to end: the engine still holds the TCB and
    // later posts mailbox turns to it (measured on start=153932, which drives
    // every gamejoin/asset fetch).  Keep the instance and service the mailbox.
    fprintf(stderr,
            "[thread] start root done ptr=%u start=%u live=%d, servicing "
            "mail\n",
            w->pthread_ptr, w->start, weblox_fiber_live_runtime());
    for (;;) {
      weblox_worker_pump_mailbox();
      if (getenv("WC_MBX_LOG")) weblox_mailbox_probe(&w->inst, "serving");
      SDL_Delay(1);
    }
  } else {
    // The page's worker stays alive after `await mo(start_routine,arg)`
    // suspends: its event loop keeps delivering `cmd:4` mailbox turns.  This
    // host used to log the parked root and then free the instance and exit, so
    // the WasmRna worker (start=138141) died right after `Initialized
    // WasmRna` and no later task could reach it.  Keep the thread and the
    // instance alive and drain the worker's mailbox from here.
    fprintf(stderr, "[thread] start root parked ptr=%u start=%u, servicing mail\n",
            w->pthread_ptr, w->start);
    while (!weblox_root_done(root)) {
      weblox_worker_pump_mailbox();
      if (getenv("WC_MBX_LOG")) weblox_mailbox_probe(&w->inst, "parked");
      SDL_Delay(1);
    }
    weblox_root_free(root);
  }

  wasm2c_WebClient_free(&w->inst);
  wasm_rt_free_thread();
  SDL_AtomicDecRef(&g_workers_live);
  free(w);
  return 0;
}

u32 w2c_env_0x5F_pthread_create_js(struct w2c_env* env, u32 pthread_ptr,
                                   u32 attr, u32 start, u32 arg) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_0x5F_pthread_create_js", (u64)(uintptr_t)env, (u64)pthread_ptr, (u64)attr, (u64)start, (u64)arg);
  (void)env;
  (void)attr;
  /* Diagnostic: the startup guard reads this guest byte before creating the
   * WasmRna thread (the Deno oracle prints the same address at every
   * __pthread_create_js).  Remove once the thread appears in this host. */
  {
    unsigned char* flag = (unsigned char*)guest_ptr(8798260u, 1);
    fprintf(stderr, "[thread] flag8798260=%d\n", flag ? (int)*flag : -1);
    /* WC_FORCE_RNA_FLAG=1 sets the startup gate the Deno oracle has at 1 by
     * its second thread; without it the engine skips WasmRna init and never
     * issues its own gamejoin.  Diagnostic only. */
    if (flag && getenv("WC_FORCE_RNA_FLAG")) *flag = 1;
  }
  worker* w = calloc(1, sizeof *w);
  if (!w) return 11;  // EAGAIN
  w->pthread_ptr = pthread_ptr;
  w->start = start;
  w->arg = arg;
  w->ready = SDL_CreateSemaphore(0);
  w->number = SDL_AddAtomicInt(&g_thread_seq, 1) + 1;
  w->role = thread_role(start);
  /* The OS thread name shows up in crash reports and debuggers. */
  char tname[48];
  snprintf(tname, sizeof tname, "rbx-%s-%d", w->role, w->number);
  SDL_Thread* thread = weblox_create_thread(worker_main, tname, w);
  if (!thread) {
    if (w->ready) SDL_DestroySemaphore(w->ready);
    free(w);
    return 11;
  }
  // Match the page's suspending create: do not return to the engine until the
  // worker has run its init (`cmd:2`).  Bounded so a broken worker cannot
  // hang the caller.
  int started = 0;
  if (w->ready) started = SDL_WaitSemaphoreTimeout(w->ready, 5000);
  SDL_DestroySemaphore(w->ready);
  w->ready = NULL;
  SDL_DetachThread(thread);
  fprintf(stderr, "[thread] spawn ptr=%u start=%u started=%d\n", pthread_ptr,
          start, started);
  return 0;
}

void w2c_env_0x5Femscripten_init_main_thread_js(struct w2c_env* env, u32 ptr) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_0x5Femscripten_init_main_thread_js", (u64)(uintptr_t)env, (u64)ptr);
  (void)env;
  weblox_mailbox_set_main(ptr);
  // The Rust oracle sets the pthread "ready" flag so the guest's mailbox
  // poll loop can start draining posted messages.
  guest_put_u32(ptr + 112, 1);
  // The browser installs the main thread before the module's static
  // constructors run.  By the time this import fires wasm_call_ctors has a
  // live instance (host.cpp publishes it right after instantiate), so perform
  // thread_init/tls_init right here: TLS-backed globals are invalid until
  // then and the engine aborts inside initialize() otherwise.  Keep the
  // deferred path only for hosts that call the import from instantiate().
  if (weblox_instance) {
    extern void weblox_deferred_fill_funcrefs(w2c_WebClient*);
    weblox_deferred_fill_funcrefs(weblox_instance);
    g_pending_main_ptr = ptr;
    guarded_call(weblox_instance, thread_init_fn);
    guarded_call(weblox_instance, tls_init_fn);
    fprintf(stderr, "[thread] main init inline ptr=%u inst=%p\n", ptr,
            (void*)weblox_instance);
    return;
  }
  g_pending_main_ptr = ptr;
  g_pending_main_init = 1;
}

void w2c_env_0x5Femscripten_thread_cleanup(struct w2c_env* env, u32 ptr) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_0x5Femscripten_thread_cleanup", (u64)(uintptr_t)env, (u64)ptr);
  (void)env;
  fprintf(stderr, "[thread] cleanup ptr=%u\n", ptr);
  weblox_mailbox_signal(ptr);
  weblox_mailbox_cleanup(ptr);
}
