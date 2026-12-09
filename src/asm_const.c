// Emscripten EM_ASM dispatch, ported from v3-wasm2c/glue.c and the proven C++
// host (cpp/asm_const.cpp).  The keys are page-side closure IDs, not wasm
// indices; we implement the ones with an observable effect on client control
// flow (join/exit/crash hooks, timing, RNG, audio sample rate) and log the rest
// once each.  All guest reads go through guest.h - no hardcoded addresses.

/* clock_gettime() is POSIX, not ISO C; ask for it before any system header. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "asm_const.h"
#include "status.h"
#include "window.h"
#include "guest.h"
#include "abort_debug.h"
#include "deferred.h"
#include "fibers.h"
#include "web_audio.h"
#include "webgpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* SDL3 is a required dependency and already provides the portability layer:
   SDL_GetTicksNS is monotonic on every platform, so no clock_gettime /
   QueryPerformanceCounter pair is needed here. */
#include <SDL3/SDL.h>



enum { A_I32 = 'i', A_F32 = 'f', A_F64 = 'd', A_I64 = 'j', A_PTR = 'p' };

typedef struct {
  char kind;
  union {
    u32 i;
    u64 j;
    double d;
    u32 p;
  } v;
} Arg;

#define ARG_MAX 8

/* ---------------------------------------------------------------- clock -- */

static int g_clock_ready;
static Uint64 g_start_ns;

void weblox_asm_const_init(void) {
  if (g_clock_ready) return;
  g_clock_ready = 1;
  g_start_ns = SDL_GetTicksNS();
}

/* performance.now(): milliseconds since process start, monotonic. */
static double now_ms(void) {
  if (!g_clock_ready) weblox_asm_const_init();
  return (double)(SDL_GetTicksNS() - g_start_ns) / 1000000.0;
}

/* getRandomValue: OS entropy where available, C11 rand() as fallback. */
static u32 random_u32(void) {
  /* SDL_rand_bits is seeded from the OS on first use on every platform. */
  return (u32)SDL_rand_bits();
}

/* --------------------------------------------------------------- decoding -- */

/* The signature is a C string in guest memory.  As in yt() in the JS glue,
 * integers and pointers advance 4 bytes; i64/f64 advance 8 and keep the
 * cursor 8-byte aligned. */
static int decode(u32 sigp, u32 buf, Arg* out) {
  const char* sig = guest_str(sigp);
  int n = 0;
  u32 off = 0;
  for (const char* c = sig; *c && n < ARG_MAX; ++c) {
    int wide = (*c == A_I64 || *c == A_F64);
    if (wide && (off & 7)) off += 4;
    Arg a;
    memset(&a, 0, sizeof a);
    a.kind = *c;
    u64 addr = (u64)buf + off;
    const unsigned char* p =
        addr <= UINT32_MAX ? guest_ptr((u32)addr, wide ? 8 : 4) : NULL;
    if (p) {
      switch (*c) {
        case A_I32: memcpy(&a.v.i, p, 4); break;
        case A_F32: {
          float f;
          memcpy(&f, p, sizeof f);
          a.v.d = (double)f;
          break;
        }
        case A_F64: memcpy(&a.v.d, p, 8); break;
        case A_I64: memcpy(&a.v.j, p, 8); break;
        default:    memcpy(&a.v.p, p, 4); break;
      }
    }
    out[n++] = a;
    off += wide ? 8 : 4;
  }
  return n;
}

static double arg_number(const Arg* a) {
  switch (a->kind) {
    case A_F32:
    case A_F64: return a->v.d;
    case A_I64: return (double)a->v.j;
    default:    return (double)(s32)a->v.i;
  }
}

static int arg_int(const Arg* a) { return (int)(s32)a->v.i; }

static const char* arg_string(const Arg* a) { return guest_str(a->v.p); }

static void emit(const char* name, const Arg* a, int n) {
  fprintf(stderr, "[asm] %s(", name);
  for (int i = 0; i < n; ++i) {
    if (a[i].kind == A_PTR) {
      fprintf(stderr, "\"%s\"", arg_string(&a[i]));
    } else if (a[i].kind == A_I64 || a[i].kind == A_F64 ||
               a[i].kind == A_F32) {
      fprintf(stderr, "%.17g", arg_number(&a[i]));
    } else {
      fprintf(stderr, "%d", arg_int(&a[i]));
    }
    if (i + 1 < n) fprintf(stderr, ", ");
  }
  fprintf(stderr, ")\n");
}

#define SEEN_MAX 128
static u32 g_seen[SEEN_MAX];
static int g_seen_count;

static void unknown(u32 key, int argc) {
  for (int i = 0; i < g_seen_count; ++i)
    if (g_seen[i] == key) return;
  if (g_seen_count < SEEN_MAX) g_seen[g_seen_count++] = key;
  fprintf(stderr, "[asmc] key=%u argc=%d\n", key, argc);
}

/* ----------------------------------------------------------------- dispatch -- */

static double eval_args(u32 key, const Arg* a, int n) {
  /* The key is an index into the `Gr` closure table in WebClient.js for the
   * pinned build, not a wasm index, and the table changes every client build.
   * The 1ef keys below are 55 entries, 9,098,847-9,120,436; the live
   * aef21dbbee1e453e table is 59 entries, 9,165,958-9,187,167 (added at the
   * end of this switch).  The 1ef keys never fire on aef, so performance.now()
   * and the loading-status hook silently returned 0 until the aef cases were
   * added.  Re-extract on every engine update; a wrong key is silent (it
   * falls through to unknown() and returns 0). See
   * docs/ENGINE-SOURCE.md, "The asm-const keys are the Gr closure table". */
  switch (key) {
    /* clock / environment */
    case 9099687: return now_ms();                  /* performance.now() */
    case 9099790: return 0.0;                       /* wasmPreInitTime */
    case 9098847: return 0.0;                       /* navigator.webdriver */
    case 9098887:                                   /* main() entered */
      fprintf(stderr, "[asm] main entered\n");
      return 0.0;
    case 9119603: return 0.0;                       /* HaveOffsetConverter */
    case 9120436: return (double)random_u32();      /* getRandomValue */
    case 9119660:                                   /* install random helper */
      emit("random_init", a, n);
      return 0.0;

    /* engine -> page hooks */
    case 9099118: {                                 /* loading status */
      fprintf(stderr, "[asm] loading %s source=%d msg=\"%s\" err=%d status=%d\n",
              (n > 0 && a[0].v.i) ? "FAILURE" : "status",
              n > 1 ? arg_int(&a[1]) : -1,
              n > 2 ? guest_str(a[2].v.p) : "",
              n > 3 ? arg_int(&a[3]) : -1,
              n > 4 ? arg_int(&a[4]) : -1);
#ifdef WEBLOX_IMPORT_TRACE
      weblox_import_trace_dump();
#endif
      return 0.0;
    }
    case 9099717:                                   /* join failed */
      fprintf(stderr, "[asm] JOIN FAILED statusCode=%d\n",
              n ? arg_int(&a[0]) : -1);
      return 0.0;
    case 9099518:                                   /* teleport failed */
      fprintf(stderr, "[asm] TELEPORT FAILED statusCode=%d\n",
              n ? arg_int(&a[0]) : -1);
      return 0.0;
    case 9111863:                                   /* crash report hook */
      fprintf(stderr, "[asm] CRASH type=\"%s\" msg=\"%s\"\n",
              n > 0 ? guest_str(a[0].v.p) : "",
              n > 1 ? guest_str(a[1].v.p) : "");
      return 0.0;
    case 9099832:                                   /* onExperienceJoined */
      fprintf(stderr, "[asm] EXPERIENCE JOINED\n");
      /* joined the server; the world is still loading behind the page's
       * loading screen until "loading screen removed" says in-game */
      if (strcmp(weblox_status_state(), "in-game") != 0) weblox_status_set_state("joined");
      return 0.0;
    case 9099052:                                   /* onExperienceLeft */
      fprintf(stderr, "[asm] EXPERIENCE LEFT\n");
      weblox_status_set_state("left");
      return 0.0;
    case 9099595:                                   /* loading screen removed */
      fprintf(stderr, "[asm] loading screen removed\n");
      weblox_status_set_state("in-game");
      return 0.0;
    case 9099902:                                   /* leave */
    case 9099404:                                   /* native exit */
    case 9099461:                                   /* native exit */
      /* The page navigates away (Leave Game / the engine's own exit); there
       * is nothing left to show, so end the client like closing the tab.
       * Only with --exit-on-leave (WEBLOX_EXIT_ON_LEAVE). */
      fprintf(stderr, "[asm] exit (%u)\n", key);
      if (getenv("WEBLOX_EXIT_ON_LEAVE")) {
        weblox_status_set_state("left");
        weblox_status_set_exit(0, "left the game");
        weblox_window_request_close();
      }
      return 0.0;
    case 9119097:                                   /* CORS header warning */
      fprintf(stderr, "[asm] cors: non-allowlisted header %s\n",
              n ? guest_str(a[0].v.p) : "");
      return 0.0;
    case 9111537:                                   /* fullscreen toggle */
      fprintf(stderr, "[asm] fullscreen toggle requested\n");
      return 0.0;

    /* FMOD: the mixer lives in an AudioWorklet we do not have; the driver
     * only needs a plausible sample rate and "no worklet".  The 1ef audio
     * closures are the 9112xxx-9118xxx range; f807's 868xxxx keys are gone. */
    case 9115514:
    case 9117655:
    case 9118217: return 48000.0;                   /* sample rate */
    case 9185137: {                                /* ScriptProcessor handoff */
      if (n < 4) return 0.0;
      u32 ptr = a[0].v.p, frames = a[2].v.i, channels = a[3].v.i;
      if (channels < 1 || channels > 2) channels = 2;
      weblox_audio_write((const unsigned char*)weblox_mem_base(), ptr, frames,
                         channels);
      return 0.0;
    }
    case 9111979: return 0.0;                       /* DSP size override */
    case 9112441:
    case 9112730:
    case 9113734:
    case 9113952:
    case 9114224:
    case 9114286:
    case 9114701:
    case 9115094:
    case 9115715:
    case 9115926:
    case 9116344:
    case 9116868:
    case 9117251:
    case 9117293:
    case 9117579:
    case 9117632:
    case 9117856:
    case 9117920:
    case 9118195:
    case 9118423: return 0.0;

    /* webview / tab prompts, WebGPU probes and page-only settings: no
     * observable effect in the native host. */
    case 9099953:
    case 9102932:
    case 9103046:
    case 9103637:
    case 9104828:
    case 9106623:
    case 9107053:
    case 9118661:
    case 9118718:
    case 9118945:
    case 9119019:
    case 9119194: return 0.0;

    /* aef21dbbee1e453e (0.749): the page closure table from the working
     * Deno host's WebClient.js (59 entries, 9,165,958-9,187,167).  The 1ef
     * keys above never fire on this engine; these are the keys it actually
     * calls.  performance.now() and the loading-status hook are load-bearing
     * (the engine calls 9166919 and 9166367); the rest only need a plausible
     * return value. */
    case 9166075: return 0.0;                        /* __wasmPreInitTime */
    case 9166653: return 0.0;                        /* navigator.webdriver */
    case 9166919: return now_ms();                    /* performance.now() */
    case 9166367:                                    /* engine loading status */
      fprintf(stderr, "[asm] loading %s source=%s msg=\"%s\" err=%d status=%d\n",
              (n > 0 && a[0].v.i) ? "FAILURE" : "status",
              n > 1 ? (a[1].v.i == 1 ? "join" :
                       a[1].v.i == 2 ? "teleport" : "gui-service") : "?",
              n > 2 ? guest_str(a[2].v.p) : "",
              n > 3 ? arg_int(&a[3]) : -1,
              n > 4 ? arg_int(&a[4]) : -1);
      if (n > 0 && a[0].v.i) {
        /* A join/teleport failure the page would show as an error screen:
         * keep the message for the launcher (status file exit_reason). */
        char why[256];
        snprintf(why, sizeof why, "%s failed: %s (error %d)",
                 n > 1 && a[1].v.i == 2 ? "teleport" : "join",
                 n > 2 ? guest_str(a[2].v.p) : "", n > 3 ? arg_int(&a[3]) : -1);
        weblox_status_set_state("join-failed");
        weblox_status_set_exit(-1, why);
      } else if (!strcmp(weblox_status_state(), "starting")) {
        weblox_status_set_state("loading");
      }
      return 0.0;
    case 9166949:
      fprintf(stderr, "[asm] EXPERIENCE JOINED\n");
      /* joined the server; the world is still loading behind the page's
       * loading screen until "loading screen removed" says in-game */
      if (strcmp(weblox_status_state(), "in-game") != 0) weblox_status_set_state("joined");
      return 0.0;
    case 9186568:
      /* `Gr[9186568]` is
       * `console.warn("[wasm-cors] engine sent non-allowlisted request
       * header: " + S(e))`.  The engine's HTTP worker calls it once per
       * fetch record that carries such a header, immediately before its
       * `emscripten_start_fetch` burst, so it is the earliest visible
       * sign that a worker is building requests at all. */
      fprintf(stderr, "[asm] cors: non-allowlisted header %s\n",
              n ? guest_str(a[0].v.p) : "");
      return 0.0;
    case 9166117:
      fprintf(stderr, "[asm] EXPERIENCE LEFT\n");
      weblox_status_set_state("left");
      return 0.0;
    case 9166183:
      fprintf(stderr, "[asm] loading screen removed\n");
      weblox_status_set_state("in-game");
      return 0.0;
    case 9167019:
      fprintf(stderr, "[asm] main entered\n");
      return 0.0;
    case 9166693: return 0.0;                        /* clear session marker */
    case 9165958:
    case 9166015:
    case 9166275:
    case 9166785:
    case 9166842:
    case 9167184:
    case 9167235:
      /* The page leaves (Leave Game, or the engine's own exit): nothing is
       * left to show, so end like closing the tab.  Only with --exit-on-leave
       * (WEBLOX_EXIT_ON_LEAVE); by default it logs and runs on as before. */
      fprintf(stderr, "[asm] exit request (%u)\n", key);
      if (getenv("WEBLOX_EXIT_ON_LEAVE")) {
        weblox_status_set_state("left");
        weblox_status_set_exit(0, "left the game");
        weblox_window_request_close();
      }
      return 0.0;
    case 9187131: return (double)random_u32();       /* getRandomValue */
    case 9187167: return 0.0;                        /* install random helper */
    case 9186665: return 0.0;                        /* wasmOffsetConverter probe */
    /* The page answers 9186433 from `d.preinitializedWebGPUDevice ? 1 : 0`
     * (WebClient.js).  Reporting 0 here made the engine log "Mode 4 failed:
     * WebGPU browser device was not initialized" and skip the WebGPU renderer
     * even though Dawn had a device. */
    case 9186433: return webgpu_ready() ? 1.0 : 0.0;
    case 9185073:                                   /* ScriptProcessor(e, r) */
      if (n >= 2) weblox_audio_set_ready(a[1].v.i);
      return 0.0;
    case 9185819:                                   /* connect + onaudioprocess */
      weblox_audio_set_ready(0);
      return 0.0;
    case 9185412:                                   /* AudioContext + cwrap */
      weblox_audio_set_ready(0);
      return 48000.0;
    case 9185618:
    case 9181895: return 48000.0;                    /* audio sample rate */

    default:
      if (key >= 9165958u && key <= 9187167u) return 0.0;
      unknown(key, n);
      return 0.0;
  }
}

static double eval(u32 key, u32 sigp, u32 argbuf) {
  Arg a[ARG_MAX];
  int n = argbuf ? decode(sigp, argbuf, a) : 0;
  return eval_args(key, a, n);
}

/* -------------------------------------------- worker -> main JS calls -- */
/* `_emscripten_receive_on_main_thread_js` is how the engine runs a page-side
 * closure on the main thread from a worker (or from the mailbox drain).
 * WebClient.js implements it as `ms`:
 *
 *   function ms(index, func, callerThread, argBytes, argsPtr, cbFn, cbArg) {
 *     // every argument is two 8-byte slots: an i64 tag, then the value;
 *     // tag != 0 means an integer, tag == 0 means an f64.
 *     var f = func ? Gr[func] : U_[index];
 *     var r = f(...args);
 *     if (cbFn) r.then(v => run_js_on_main_thread_done(cbFn, cbArg, v));
 *     return r;
 *   }
 *
 * `func` is a key in the same `Gr` closure table that asm_const dispatch
 * already implements, and `U_` is the page's 48-entry table of pthread/browser
 * helpers (`kr`, `_proc_exit`, `pthread_create`, websocket, canvas, ...).
 * The old stub returned 0 and dropped every proxied call; that is why the
 * engine's HTTP worker never reached `emscripten_start_fetch` (measured
 * 2026-12-04: no `[http]` line from the engine in 30-40 s runs). */

/* One log line per distinct closure key, so a long run stays readable. */
#define RECV_SEEN_MAX 64
static u32 g_recv_seen[RECV_SEEN_MAX];
static int g_recv_count;

static void recv_note(u32 key, int argc) {
  for (int i = 0; i < g_recv_count; ++i)
    if (g_recv_seen[i] == key) return;
  if (g_recv_count < RECV_SEEN_MAX) g_recv_seen[g_recv_count++] = key;
  fprintf(stderr, "[main] js key=%u argc=%d\n", key, argc);
}

/* U_ indices are fixed by the pinned WebClient.js; only the entries with an
 * effect a native host can reproduce are handled here.  Everything else is a
 * browser/UI syscall the engine also issues through its own imports. */
static double recv_thread_op(u32 index, const Arg* a, int n) {
  switch (index) {
    case 1: /* _proc_exit */
      fprintf(stderr, "[main] proc_exit(%d)\n", n ? arg_int(&a[0]) : 0);
      break;
    case 2: /* pthread_create(thread_ptr, attr, start, arg) */
      if (n >= 4) {
        extern u32 w2c_env_0x5F_pthread_create_js(struct w2c_env*, u32, u32, u32, u32);
        extern struct w2c_env g_env;
        return (double)w2c_env_0x5F_pthread_create_js(
            &g_env, a[0].v.i, a[1].v.i, a[2].v.i, a[3].v.i);
      }
      break;
    default:
      break;
  }
  fprintf(stderr, "[main] thread-op index=%u argc=%d\n", index, n);
  return 0.0;
}

f64 w2c_env_0x5Femscripten_receive_on_main_thread_js(
    struct w2c_env* env, u32 index, u32 func, u32 caller, u32 arg_bytes,
    u32 args_ptr, u32 cb_fn, u32 cb_arg) {
  (void)env;
  (void)caller;
  Arg a[ARG_MAX];
  int n = 0;
  u32 p = args_ptr;
  const u64 end = (u64)args_ptr + arg_bytes;
  while (n < ARG_MAX && p && (u64)p + 16 <= end) {
    const unsigned char* src = guest_ptr(p, 16);
    if (!src) break;
    u64 tag = 0;
    u64 value = 0;
    memcpy(&tag, src, 8);
    memcpy(&value, src + 8, 8);
    memset(&a[n], 0, sizeof a[n]);
    if (tag) {
      a[n].kind = A_I64;
      a[n].v.j = value;
    } else {
      a[n].kind = A_F64;
      memcpy(&a[n].v.d, src + 8, 8);
    }
    ++n;
    p += 16;
  }

  double result = 0.0;
  if (func) {
    if (getenv("WC_RECV_LOG")) recv_note(func, n);
    result = eval_args(func, a, n);
  } else {
    result = recv_thread_op(index, a, n);
  }

  /* The glue resolves a JS promise and reports the value through
   * `_emscripten_run_js_on_main_thread_done`; a native call returns at once,
   * so deliver the same notification inline. */
  if (cb_fn) {
    /* The JS ran inline on the calling thread (often a worker), so report it
     * done on that thread's instance; main's would run on main's guest stack
     * from this thread (2026-12-08). */
    w2c_WebClient* inst = weblox_current_instance();
    if (inst)
      w2c_WebClient_0x5Femscripten_run_js_on_main_thread_done(inst, cb_fn,
                                                              cb_arg, result);
  }
  return result;
}

u32 w2c_env_emscripten_asm_const_int(struct w2c_env* env, u32 key, u32 sig,
                                     u32 buf) {
  if (getenv("WC_ASM_LOG"))
    fprintf(stderr, "[asmc] int key=%u main=%d\n", key,
            weblox_fiber_on_main_thread());
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_emscripten_asm_const_int", (u64)(uintptr_t)env, (u64)key, (u64)sig, (u64)buf);
  (void)env;
  return (u32)eval(key, sig, buf);
}

f64 w2c_env_emscripten_asm_const_double(struct w2c_env* env, u32 key, u32 sig,
                                        u32 buf) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_emscripten_asm_const_double", (u64)(uintptr_t)env, (u64)key, (u64)sig, (u64)buf);
  (void)env;
  return eval(key, sig, buf);
}

/* ------------------------------------ asm consts that must run on main -- */
/* WebClient.js implements both imports through `qn(e,r,n,t)`:
 *
 *   E ? M(0, e, t, ...a) : Gr[e](...a)
 *
 * On a worker (`E`) the closure is proxied to the main thread and the worker
 * suspends until the promise resolves; only on the main thread does it run
 * inline.  Running it inline on the worker instead skips the main-thread
 * context the closure expects and, for the key that starts the network
 * stack, leaves the engine with no `emscripten_start_fetch` at all
 * (measured 2026-12-04: the oracle's first `_emscripten_receive_on_main_thread_js`
 * is the worker's sync-on-main const, immediately followed by the
 * `matchmaking-api/v1/client-status` fetch). */
typedef struct main_const {
  struct main_const* next;
  u32 key, sig, buf;
  SDL_Semaphore* done;  /* NULL = fire-and-forget async call */
  u32 result;
} main_const;

static SDL_Mutex* g_main_lock;
static main_const* g_main_head;
static main_const* g_main_tail;

static void main_const_push(main_const* c) {
  if (!g_main_lock) g_main_lock = SDL_CreateMutex();
  if (!g_main_lock) return;
  SDL_LockMutex(g_main_lock);
  if (g_main_tail)
    g_main_tail->next = c;
  else
    g_main_head = c;
  g_main_tail = c;
  SDL_UnlockMutex(g_main_lock);
}

/* Drain on the main thread.  Called from the deferred pump and from the
 * mailbox service path, so a worker's sync call also completes while main is
 * parked in a futex wait that services callbacks. */
void weblox_asm_const_run_pending(void) {
  if (!weblox_fiber_on_main_thread() || !g_main_lock) return;
  for (;;) {
    SDL_LockMutex(g_main_lock);
    main_const* c = g_main_head;
    if (c) {
      g_main_head = c->next;
      if (!g_main_head) g_main_tail = NULL;
    }
    SDL_UnlockMutex(g_main_lock);
    if (!c) break;
    fprintf(stderr, "[asm] main-run key=%u\n", c->key);
    const u32 result = (u32)eval(c->key, c->sig, c->buf);
    if (c->done) {
      c->result = result;
      SDL_SignalSemaphore(c->done);
    } else {
      free(c);
    }
  }
}

/* The sync/async asm-const trace fires on every call (the ScriptProcessor
 * audio handoff key 9185137 alone runs thousands of times a second once a game
 * is joined), flooding the log and pushing the join handshake out of the
 * console scrollback. Gate it behind WC_ASM_LOG; cache the lookup. */
static int asm_log_enabled(void) {
  static int cached = -1;
  if (cached < 0) {
    const char* e = getenv("WC_ASM_LOG");
    cached = (e && *e && strcmp(e, "0") != 0);
  }
  return cached;
}

u32 w2c_env_emscripten_asm_const_int_sync_on_main_thread(struct w2c_env* env,
                                                         u32 key, u32 sig,
                                                         u32 buf) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_emscripten_asm_const_int_sync_on_main_thread", (u64)(uintptr_t)env, (u64)key, (u64)sig, (u64)buf);
  (void)env;
  if (asm_log_enabled())
    fprintf(stderr, "[asm] sync key=%u main=%d\n", key,
            weblox_fiber_on_main_thread());
  if (weblox_fiber_on_main_thread())
    return w2c_env_emscripten_asm_const_int(env, key, sig, buf);
  main_const* c = (main_const*)calloc(1, sizeof *c);
  if (!c) return 0;
  c->key = key;
  c->sig = sig;
  c->buf = buf;
  c->done = SDL_CreateSemaphore(0);
  main_const_push(c);
  weblox_deferred_mailbox();
  u32 result = 0;
  if (c->done) {
    /* The closure reads its arguments from the worker's stack, which the
     * blocked worker keeps alive; the wait is bounded so a main thread that
     * traps cannot wedge the whole client. */
    if (!SDL_WaitSemaphoreTimeout(c->done, 20000))
      fprintf(stderr, "[asm] main-run timeout key=%u\n", key);
    else
      result = c->result;
    SDL_DestroySemaphore(c->done);
  }
  free(c);
  return result;
}

void w2c_env_emscripten_asm_const_async_on_main_thread(struct w2c_env* env,
                                                       u32 key, u32 sig,
                                                       u32 buf) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_emscripten_asm_const_async_on_main_thread", (u64)(uintptr_t)env, (u64)key, (u64)sig, (u64)buf);
  (void)env;
  if (asm_log_enabled())
    fprintf(stderr, "[asm] async key=%u main=%d\n", key,
            weblox_fiber_on_main_thread());
  if (weblox_fiber_on_main_thread()) {
    (void)eval(key, sig, buf);
    return;
  }
  main_const* c = (main_const*)calloc(1, sizeof *c);
  if (!c) return;
  c->key = key;
  c->sig = sig;
  c->buf = buf;
  main_const_push(c);
  weblox_deferred_mailbox();
}
