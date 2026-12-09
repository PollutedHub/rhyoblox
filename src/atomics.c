// Shared-memory atomics implemented with SDL3 mutexes and conditions.
//
// Worker threads block on the condition variable: nobody else can run on their
// stack, so an Atomics.wait is an ordinary blocking wait there.  The main
// thread cannot block: another task on the same thread may own a lock it needs
// and the guest event loop must keep turning.  A main-thread JSPI wait therefore
// parks the calling fibre and returns to the host pump; the waiter is woken by
// Atomics.notify, by a deadline, or by the guest word changing.
#include "atomics.h"
#include "deferred.h"
#include "fibers.h"
#include "guest.h"

#include <SDL3/SDL.h>

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct waiter {
  struct waiter* next;
  wasm_rt_shared_memory_t* memory;
  u32 address;
  SDL_Condition* ready;
  int signaled;
} waiter;

// A parked main-thread fibre.  `fiber` is an opaque handle from fibers.c and
// only ever resumed from the host stack by weblox_atomic_pump().
#define JS_SYNTHETIC_DELAY_NS (50ull * SDL_NS_PER_MS)
// Only counter-style JSPI words are completed synthetically.  Emscripten's
// mailbox word carries the 0x80000000 "ready" bit and is driven by the mailbox
// import; waking it here would corrupt the mailbox protocol.
#define JS_SYNTHETIC_MAX_WANT 16u

typedef struct js_waiter {
  struct js_waiter* next;
  wasm_rt_shared_memory_t* memory;
  u32 address;
  u32 expected;
  u64 deadline;      /* SDL ticks, 0 = infinite */
  u64 armed_at;      /* SDL ticks when an infinite wait was parked */
  void* fiber;
  u32 park_key;
  int used;
} js_waiter;

typedef struct ready_item {
  struct ready_item* next;
  void* fiber;
  u32 code;
} ready_item;

static SDL_Mutex* g_lock;
static waiter* g_waiters;
static js_waiter* g_js_waiters;
static ready_item* g_ready_head;
static ready_item* g_ready_tail;
// Bounded fallback: a lost guest writer must not turn every boot wait into an
// endless synthetic counter loop.
static unsigned g_synthetic_wakes;
// Diagnostics: main-thread waits that blocked the host loop, and parks.
static unsigned long long g_main_waits, g_main_block_ns, g_main_nested, g_main_parks;
void weblox_atomic_main_stats(unsigned long long* waits,
                              unsigned long long* blocked_ns,
                              unsigned long long* nested_callbacks,
                              unsigned long long* parks) {
  if (waits) *waits = __atomic_load_n(&g_main_waits, __ATOMIC_RELAXED);
  if (blocked_ns) *blocked_ns = __atomic_load_n(&g_main_block_ns, __ATOMIC_RELAXED);
  if (nested_callbacks) *nested_callbacks = __atomic_load_n(&g_main_nested, __ATOMIC_RELAXED);
  if (parks) *parks = __atomic_load_n(&g_main_parks, __ATOMIC_RELAXED);
}

int weblox_atomic_init(void) {
  if (!g_lock) g_lock = SDL_CreateMutex();
  if (!g_lock) return 0;
  if (!SDL_WasInit(SDL_INIT_EVENTS)) SDL_InitSubSystem(SDL_INIT_EVENTS);
  return 1;
}

void weblox_atomic_free(void) {
  SDL_DestroyMutex(g_lock);
  g_lock = NULL;
  g_waiters = NULL;
  while (g_js_waiters) {
    js_waiter* next = g_js_waiters->next;
    free(g_js_waiters);
    g_js_waiters = next;
  }
  while (g_ready_head) {
    ready_item* next = g_ready_head->next;
    free(g_ready_head);
    g_ready_head = next;
  }
  g_ready_tail = NULL;
}

// An unaligned atomic is a trap, exactly as V8 reports it: Chrome rejects
// `i64.atomic.load` with align=3, so the engine never performs one there.  The
// host ignored these from 2026-12-03 to 2026-12-05, which turned a located
// fault into a delayed Rust panic elsewhere (see README Findings); the
// address and width are printed first, then the trap unwinds normally.
static void check_range(const wasm_rt_shared_memory_t* memory, u32 address,
                        unsigned width) {
  if (!memory) wasm_rt_trap(WASM_RT_TRAP_OOB);
  if ((u64)address + width > memory->size) wasm_rt_trap(WASM_RT_TRAP_OOB);
  if (address % width) {
    fprintf(stderr, "[atom] unaligned addr=%u width=%u main=%d\n", address,
            width, weblox_fiber_on_main_thread());
    wasm_rt_trap(WASM_RT_TRAP_UNALIGNED);
  }
}

static u64 load_word(const unsigned char* bytes, unsigned width) {
  if (width == 4)
    return __atomic_load_n((const u32*)(const void*)bytes, __ATOMIC_SEQ_CST);
  return __atomic_load_n((const u64*)(const void*)bytes, __ATOMIC_SEQ_CST);
}

// g_lock is held by the caller.  Ready items are drained by the host pump with
// the lock released, because resuming a fibre runs wasm that may notify again.
static int ready_push(void* fiber, u32 code) {
  ready_item* item = calloc(1, sizeof *item);
  if (!item) return 0;
  item->fiber = fiber;
  item->code = code;
  if (g_ready_tail)
    g_ready_tail->next = item;
  else
    g_ready_head = item;
  g_ready_tail = item;
  return 1;
}

static u32 wait_for_value(wasm_rt_shared_memory_t* memory, u32 address,
                          u64 expected, s64 timeout_ns, unsigned width,
                          int service_callbacks) {
  check_range(memory, address, width);
  unsigned char* bytes = guest_ptr(address, width);
  if (!bytes) wasm_rt_trap(WASM_RT_TRAP_OOB);
  if (!weblox_atomic_init()) wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
  if (!weblox_fiber_on_main_thread() &&
      (getenv("WC_ATOM_LOG") || getenv("WC_TLS_LOG"))) {
    w2c_WebClient* inst = weblox_fiber_instance();
    fprintf(stderr,
            "[futex] worker ptr=%u addr=%u want=%llu timeout=%lld\n",
            inst ? w2c_WebClient_pthread_self(inst) : 0, address,
            (unsigned long long)expected, (long long)timeout_ns);
  }

  const int infinite = timeout_ns < 0;
  const u64 began = SDL_GetTicksNS();
  u64 deadline = infinite ? 0 : began + (u64)timeout_ns;
  SDL_LockMutex(g_lock);
  u64 current = load_word(bytes, width);
  if (current != expected || timeout_ns == 0) {
    SDL_UnlockMutex(g_lock);
    return current != expected ? 1u : 2u;
  }
  const int main_block = weblox_fiber_on_main_thread();
  if (main_block) {
    static int told;
    if (!told) {
      told = 1;
      fprintf(stderr, "[atom] main thread blocked in a wait (addr=%u width=%u); "
              "callbacks run nested until it returns\n", address, width);
    }
  }

  waiter wait;
  memset(&wait, 0, sizeof wait);
  wait.memory = memory;
  wait.address = address;
  wait.ready = SDL_CreateCondition();
  if (!wait.ready) {
    SDL_UnlockMutex(g_lock);
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
  }
  waiter** link = &g_waiters;
  while (*link) link = &(*link)->next;
  *link = &wait;

  int interrupted = 0;
  int changed = 0;
  wasm_rt_trap_t callback_trap = WASM_RT_TRAP_NONE;
  while (!wait.signaled) {
    // The guest word is the authority: a wasm store plus a mailbox post can
    // change it without ever reaching `weblox_atomic_notify` here (the
    // mailbox import only wakes the JS target).  The parked-fibre path in
    // weblox_atomic_pump() already watches the word; the blocking path has to
    // as well, or a main-thread wait on the mailbox word (want=0x8000000a)
    // stays parked until an unrelated 14-second timeout and the engine's
    // join/RPC turns are delayed by that much.
    if (load_word(bytes, width) != expected) {
      changed = 1;
      break;
    }
    if (service_callbacks) {
      SDL_UnlockMutex(g_lock);
      if (weblox_fiber_on_main_thread()) {
        SDL_PumpEvents();
        interrupted = SDL_HasEvent(SDL_EVENT_QUIT) ||
                      SDL_HasEvent(SDL_EVENT_WINDOW_CLOSE_REQUESTED);
        if (!interrupted) {
          w2c_WebClient* inst = weblox_fiber_instance();
          for (int i = 0; i < 64; ++i) {
            if (!weblox_deferred_service(inst, &callback_trap)) break;
            __atomic_add_fetch(&g_main_nested, 1, __ATOMIC_RELAXED);
            if (callback_trap != WASM_RT_TRAP_NONE) break;
          }
        }
      } else {
        weblox_worker_service(weblox_fiber_instance());
      }
      SDL_LockMutex(g_lock);
      if (interrupted || wait.signaled ||
          callback_trap != WASM_RT_TRAP_NONE)
        break;
    }

    if (infinite && !service_callbacks) {
      SDL_WaitCondition(wait.ready, g_lock);
    } else {
      u64 now = SDL_GetTicksNS();
      if (!infinite && now >= deadline) break;
      u64 ms = service_callbacks
                   ? 4u
                   : (infinite ? 10u
                               : (deadline - now + SDL_NS_PER_MS - 1) /
                                     SDL_NS_PER_MS);
      if (ms == 0) ms = 1;
      SDL_WaitConditionTimeout(wait.ready, g_lock,
                               (Sint32)SDL_min(ms, (u64)INT_MAX));
    }
  }

  link = &g_waiters;
  while (*link && *link != &wait) link = &(*link)->next;
  if (*link) *link = wait.next;
  SDL_UnlockMutex(g_lock);
  SDL_DestroyCondition(wait.ready);
  if (main_block) {
    __atomic_add_fetch(&g_main_waits, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_main_block_ns, SDL_GetTicksNS() - began, __ATOMIC_RELAXED);
  }

  if (callback_trap != WASM_RT_TRAP_NONE) {
    fprintf(stderr, "[atom] deferred callback trapped: %s\n",
            wasm_rt_strerror(callback_trap));
    wasm_rt_trap(callback_trap);
  }
  if (interrupted) {
    fputs("[atom] event wait interrupted by window close\n", stderr);
    wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);
  }
  if (changed) return 0u;  // woken because the guest word moved
  return wait.signaled ? 0u : 2u;
}

u32 weblox_atomic_wait32(wasm_rt_shared_memory_t* memory, u32 address,
                         u32 expected, u64 timeout) {
  // Service this thread while blocked: a worker's async callbacks and mailbox
  // turns have to keep running, exactly like the worker's JS event loop.
  return wait_for_value(memory, address, expected, (s64)timeout, 4, 1);
}

u32 weblox_atomic_wait64(wasm_rt_shared_memory_t* memory, u32 address,
                         u64 expected, u64 timeout) {
  return wait_for_value(memory, address, expected, (s64)timeout, 8, 1);
}

// wasm2c runtime hooks.  The generated C passes the shared-memory pointer and
// a u64 address; guest addresses are u32 offsets into that one memory.  These
// are ordinary host functions, not macros over generated code.
u32 wasm_rt_atomic_wait32(void* memory, u64 address, u32 expected,
                          s64 timeout_ns) {
  return weblox_atomic_wait32((wasm_rt_shared_memory_t*)memory, (u32)address,
                              expected, (u64)timeout_ns);
}

u32 wasm_rt_atomic_wait64(void* memory, u64 address, u64 expected,
                          s64 timeout_ns) {
  return weblox_atomic_wait64((wasm_rt_shared_memory_t*)memory, (u32)address,
                              expected, (u64)timeout_ns);
}

u32 wasm_rt_atomic_notify(void* memory, u64 address, u32 count) {
  return weblox_atomic_notify((wasm_rt_shared_memory_t*)memory, (u32)address,
                              count);
}

// Main-thread JSPI wait.  The guest stack is parked, so the host event loop
// keeps running while the wait is outstanding.  Return codes match JS: 0 woken,
// 1 not-equal at entry, 2 timed out.
u32 weblox_atomic_wait_js(wasm_rt_shared_memory_t* memory, u32 address,
                          u32 expected, s64 timeout_ns) {
  check_range(memory, address, 4);
  unsigned char* bytes = guest_ptr(address, 4);
  if (!bytes) wasm_rt_trap(WASM_RT_TRAP_OOB);
  if (!weblox_atomic_init()) wasm_rt_trap(WASM_RT_TRAP_UNREACHABLE);

  u64 current = load_word(bytes, 4);
  if (current != expected) return 1u;
  if (timeout_ns == 0) return 2u;

  // Only a fibre can be parked.  A wait reached from a host-stack callback
  // cannot suspend without abandoning that callback's C stack, so block here
  // and keep the deferred queue and the guest mailbox draining while we
  // wait.  Returning "timed out" instead made the engine retry an infinite
  // wait in a tight loop: measured 2026-12-03, 11 consecutive
  // `[futex] wait addr=15955912 want=0x8000000a timeout=inf` lines with no
  // mailbox turn, and the transport was never opened.
  if (weblox_fiber_on_main_thread() && weblox_fiber_on_host_stack())
    return wait_for_value(memory, address, expected, timeout_ns, 4, 1);
  if (!weblox_fiber_on_main_thread())
    return wait_for_value(memory, address, expected, timeout_ns, 4, 1);

  js_waiter wait;
  memset(&wait, 0, sizeof wait);
  wait.memory = memory;
  wait.address = address;
  wait.expected = expected;
  wait.deadline = timeout_ns < 0 ? 0 : SDL_GetTicksNS() + (u64)timeout_ns;
  wait.armed_at = wait.deadline ? 0 : SDL_GetTicksNS();
  wait.fiber = weblox_fiber_current_handle();
  wait.park_key = weblox_fiber_current_key();
  wait.used = 1;
  SDL_LockMutex(g_lock);
  js_waiter** link = &g_js_waiters;
  while (*link) link = &(*link)->next;
  *link = &wait;
  SDL_UnlockMutex(g_lock);
  __atomic_add_fetch(&g_main_parks, 1, __ATOMIC_RELAXED);
  u32 code = weblox_fiber_park();

  // A notify consumes the waiter; a deadline/value wake does too.  In either
  // case remove any leftover entry now that this stack is running again.
  SDL_LockMutex(g_lock);
  wait.park_key = weblox_fiber_last_park_key();
  js_waiter** cursor = &g_js_waiters;
  while (*cursor && *cursor != &wait) cursor = &(*cursor)->next;
  if (*cursor) *cursor = wait.next;
  SDL_UnlockMutex(g_lock);
  if (weblox_trace()) fprintf(stderr,
          "[wait ] park addr=%u want=%u deadline=%llu fiber=%p key=%u\n",
          address, expected, (unsigned long long)wait.deadline, wait.fiber,
          wait.park_key);
  if (weblox_trace()) fprintf(stderr, "[wait ] resume addr=%u want=%u code=%u key=%u\n", address,
          expected, code, wait.park_key);
  return code;
}

u32 weblox_atomic_notify(wasm_rt_shared_memory_t* memory, u32 address,
                         u32 count) {
  check_range(memory, address, 4);
  if (!g_lock) weblox_atomic_init();
  u32 woken = 0;
  SDL_LockMutex(g_lock);
  for (waiter* wait = g_waiters; wait && woken < count; wait = wait->next) {
    if (!wait->signaled && wait->address == address &&
        wait->memory == memory) {
      wait->signaled = 1;
      SDL_SignalCondition(wait->ready);
      ++woken;
    }
  }
  for (js_waiter* wait = g_js_waiters; wait && woken < count;
       wait = wait->next) {
    if (wait->used && wait->address == address && wait->memory == memory) {
      if (ready_push(wait->fiber, 0)) {  // woken by notify
        wait->used = 0;
        if (weblox_trace()) fprintf(stderr,
                "[notify] guest addr=%u want=%u fiber=%p key=%u\n", address,
                wait->expected, wait->fiber,
                weblox_fiber_park_key(wait->fiber));
        ++woken;
      }
    }
  }
  SDL_UnlockMutex(g_lock);
  if (woken)
    if (getenv("WC_ATOM_LOG"))
      fprintf(stderr, "[atom] notify addr=%u woke=%u\n", address, woken);
  return woken;
}

// Wake any blocking waiter parked on `address` without a guest notify.  The
// mailbox import needs this: a worker blocked in `memory.atomic.wait` on its
// mailbox word never runs the guest's check_mailbox, so a post from the main
// thread would sit in the ring forever (measured 2026-12-04: main never
// signalled a worker's mailbox and the HTTP worker never issued a fetch).
void weblox_atomic_wake_addr(u32 address) {
  if (!g_lock) weblox_atomic_init();
  if (!g_lock) return;
  SDL_LockMutex(g_lock);
  for (waiter* wait = g_waiters; wait; wait = wait->next) {
    if (!wait->signaled && wait->address == address) {
      wait->signaled = 1;
      SDL_SignalCondition(wait->ready);
    }
  }
  SDL_UnlockMutex(g_lock);
}

// Called by the host pump after every turn.  Resuming a fibre runs wasm, so
// nothing is resumed from a fibre (fibres may only mco_yield) and nothing is
// resumed while the atomics mutex is held (wasm may notify again).
void weblox_atomic_pump(void) {
  if (!g_lock) return;
  if (!weblox_fiber_on_main_thread() || !weblox_fiber_on_host_stack()) return;

  SDL_LockMutex(g_lock);
  ready_item* ready = g_ready_head;
  g_ready_head = g_ready_tail = NULL;
  SDL_UnlockMutex(g_lock);

  while (ready) {
    ready_item* next = ready->next;
    if (weblox_trace()) fprintf(stderr, "[notify] pump wake fiber=%p key=%u code=%u\n",
            ready->fiber, weblox_fiber_park_key(ready->fiber), ready->code);
    weblox_fiber_resume_parked(ready->fiber, ready->code);
    free(ready);
    ready = next;
  }

  u64 now = SDL_GetTicksNS();
  ready_item* due = NULL;
  ready_item* due_tail = NULL;
  SDL_LockMutex(g_lock);
  for (js_waiter* wait = g_js_waiters; wait; wait = wait->next) {
    if (!wait->used) continue;
    u32 code = 0;
    int wake = 0;
    if (wait->deadline && now >= wait->deadline) {
      code = 2;  // timed out
      wake = 1;
    } else {
      // The published engine has no-op wasm Atomics.notify stubs, so a guest
      // word changed by a worker is the only wake signal for many waits.
      unsigned char* bytes = guest_ptr(wait->address, 4);
      u32 value = bytes ? (u32)load_word(bytes, 4) : wait->expected;
      if (value != wait->expected) {
        code = 0;  // woken by the guest word changing
        wake = 1;
      } else if (!wait->deadline && wait->armed_at &&
                 now - wait->armed_at >= JS_SYNTHETIC_DELAY_NS &&
                 wait->expected < JS_SYNTHETIC_MAX_WANT && bytes &&
                 g_synthetic_wakes < 8) {
        // The guest wake shim raises this counter with
        // `i64.atomic.rmw.add(1<<32)` before notifying.  A worker that owns that
        // path can be lost to a wasm trap; without the increment the guest
        // re-arms the same infinite wait forever.  Reproduce the counter write
        // exactly, then hand the waiter back a successful Atomics.wait result.
        u32 previous = (u32)__atomic_fetch_add((u32*)(void*)bytes, 1,
                                               __ATOMIC_SEQ_CST);
        ++g_synthetic_wakes;
        fprintf(stderr,
                "[notify] synthetic addr=%u want=%u value=%u->%u "
                "fiber=%p key=%u\n",
                wait->address, wait->expected, previous, previous + 1,
                wait->fiber, weblox_fiber_park_key(wait->fiber));
        code = 0;
        wake = 1;
      }
    }
    if (!wake) continue;
    wait->used = 0;
    ready_item* item = calloc(1, sizeof *item);
    if (!item) {
      wait->used = 1;
      continue;
    }
    item->fiber = wait->fiber;
    item->code = code;
    if (due_tail)
      due_tail->next = item;
    else
      due = item;
    due_tail = item;
  }
  SDL_UnlockMutex(g_lock);
  while (due) {
    ready_item* next = due->next;
    if (weblox_trace()) fprintf(stderr, "[notify] pump wake fiber=%p key=%u code=%u\n", due->fiber,
            weblox_fiber_park_key(due->fiber), due->code);
    weblox_fiber_resume_parked(due->fiber, due->code);
    free(due);
    due = next;
  }
}
