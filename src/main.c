// C11 entry point.  The generated engine is plain C, so this host speaks its
// ABI directly: no extern "C" wrappers, no C++ runtime, no compatibility hacks.

#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#if defined(WEBLOX_IOS)
#include <os/proc.h>
#endif
#include "host.h"

#include "asm_const.h"
#include "wasm-rt-impl.h"
#include "crash_report.h"
#include "status.h"
#include "game_tap.h"
#include "prepare.h"
#include "window.h"
#include "gl.h"
#include "vfs.h"
#include "web_audio.h"
#include "webgpu.h"
#include "webtransport.h"
#include "weblox_build_info.h"
#ifdef WEBLOX_HAVE_SDL3
#include "deferred.h"
#include "atomics.h"
#include "fibers.h"
#endif
#ifdef WEBLOX_USE_HTTP
#include "http.h"
#endif

#if defined(__ANDROID__) && defined(WEBLOX_HAVE_SDL3)
/* SDL's Android activity loads librhyoblox.so and calls SDL_main on its own
 * thread; this header renames main() below to it. */
#include <SDL3/SDL_main.h>
#endif
#if defined(WEBLOX_MOBILE)
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(WEBLOX_MOBILE) && defined(WEBLOX_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif
#if defined(WEBLOX_IOS)
#include <sys/mman.h>
#include <pthread.h>
/* The iPhone app owns UIApplicationMain; SDL_main.h would take it over. */
#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_no_audio;
static int g_exit_code;  /* what the process returns: see print_usage */

static int env_flag(const char* name) {
  const char* v = getenv(name);
  return v && *v && strcmp(v, "0") != 0;
}

static int env_int(const char* name, int fallback) {
  const char* v = getenv(name);
  if (!v || !*v) return fallback;
  char* end = NULL;
  const long n = strtol(v, &end, 10);
  return (end != v && !*end && n >= 0 && n <= 1000) ? (int)n : fallback;
}

#ifdef _WIN32
#include <windows.h>
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2 /* K32GetProcessMemoryInfo from kernel32: no psapi.lib */
#endif
#include <psapi.h>
#endif

/* The vendored WABT runtime calls this from the top of wasm_rt_trap (see
 * deps/wabt/wasm-rt-impl.c), while the trapping stack still exists.  The
 * import ring is a rolling window: by the time the host's unwind path prints
 * the trap, the engine has usually called more imports.  The symbol is weak
 * in the runtime, so a prebuilt archive built before this hook existed simply
 * never calls it. */
static volatile long g_trap_count;  /* every wasm trap, for [health] */

void weblox_wasm_trap_notify(int code) {
  static unsigned reports;
#ifdef _WIN32
  InterlockedIncrement(&g_trap_count);
#else
  __atomic_add_fetch(&g_trap_count, 1, __ATOMIC_RELAXED);
#endif
  if (reports >= 16) return;
  ++reports;
  fprintf(stderr, "[trap] code=%d %s\n", code,
          wasm_rt_strerror((wasm_rt_trap_t)code));
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
  /* The runtime is about to longjmp to g_wasm_rt_jmp_buf.  If no live frame
   * installed it (a guard that returned without restoring the caller's
   * buffer), RtlUnwind kills the process with STATUS_BAD_STACK.  Say so
   * first: _JUMP_BUFFER.Rsp (offset 16) must lie between this frame and the
   * thread's stack base, i.e. belong to a frame that is still live. */
  {
    const unsigned char* jb = (const unsigned char*)&g_wasm_rt_jmp_buf.buffer;
    unsigned long long target_rsp = 0;
    memcpy(&target_rsp, jb + 16, sizeof target_rsp);
    const unsigned long long here = (unsigned long long)(uintptr_t)&target_rsp;
    const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
    const unsigned long long base = (unsigned long long)(uintptr_t)tib->StackBase;
    if (!g_wasm_rt_jmp_buf.initialized || target_rsp < here || target_rsp >= base)
      fprintf(stderr,
              "[trap] WARNING: no live trap handler on this thread (target "
              "rsp=0x%llx, here=0x%llx, stack base=0x%llx); the unwind will "
              "fail with 0xC0000028\n",
              target_rsp, here, base);
  }
#endif
#ifdef WEBLOX_IMPORT_TRACE
  extern void weblox_import_trace_dump(void);
  weblox_import_trace_dump();
#endif
  fflush(stderr);
}

/* ---- [health]: one summary line every 10 s ------------------------------
 * Frame pacing, GPU object churn, memory and network totals in one place, so
 * a log shows the trend that led up to a stutter, freeze or crash. */
static long long g_health_gap_max_ns;
static unsigned g_health_frames, g_health_hitches, g_health_freezes;
static long long g_health_gap_sum_ns;

/* Same numbers over the 2 s status-file window. */
static unsigned g_status_frames;
static long long g_status_gap_sum_ns, g_status_gap_max_ns;

static void health_note_frame(long long gap_ns) {
  ++g_status_frames;
  g_status_gap_sum_ns += gap_ns;
  if (gap_ns > g_status_gap_max_ns) g_status_gap_max_ns = gap_ns;
  ++g_health_frames;
  g_health_gap_sum_ns += gap_ns;
  if (gap_ns > g_health_gap_max_ns) g_health_gap_max_ns = gap_ns;
  if (gap_ns > 50000000LL) ++g_health_hitches;    /* > 50 ms: visible hitch */
  if (gap_ns > 250000000LL) ++g_health_freezes;   /* > 250 ms: a freeze */
}

static void health_memory(double* ws_gb, double* commit_gb, double* sys_free_gb) {
  *ws_gb = *commit_gb = *sys_free_gb = -1.0;
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS_EX pmc;
  memset(&pmc, 0, sizeof pmc);
  pmc.cb = sizeof pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc,
                           sizeof pmc)) {
    *ws_gb = (double)pmc.WorkingSetSize / 1073741824.0;
    *commit_gb = (double)pmc.PrivateUsage / 1073741824.0;
  }
  MEMORYSTATUSEX ms;
  memset(&ms, 0, sizeof ms);
  ms.dwLength = sizeof ms;
  if (GlobalMemoryStatusEx(&ms))
    *sys_free_gb = (double)ms.ullAvailPageFile / 1073741824.0;  /* commit left */
#elif defined(__APPLE__)
  /* iOS kills an app by its footprint, and os_proc_available_memory() is how
   * much it may still grow before that happens. */
  task_vm_info_data_t vm;
  mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vm, &n) == KERN_SUCCESS) {
    *ws_gb = (double)vm.phys_footprint / 1073741824.0;
    *commit_gb = (double)vm.resident_size / 1073741824.0;
  }
#if defined(WEBLOX_IOS)
  *sys_free_gb = (double)os_proc_available_memory() / 1073741824.0;
#endif
#else
  FILE* f = fopen("/proc/self/statm", "r");
  if (f) {
    unsigned long long size = 0, resident = 0;
    if (fscanf(f, "%llu %llu", &size, &resident) == 2)
      *ws_gb = (double)resident * 4096.0 / 1073741824.0;
    fclose(f);
  }
#endif
}

#ifdef _WIN32
/* Resident bytes of [base, base+len), sampling one page in `step` (the call
 * is cheap but a 4 GiB range has a million pages). */
static double resident_mb(const unsigned char* base, size_t len, size_t step) {
  enum { CHUNK = 8192 };
  static PSAPI_WORKING_SET_EX_INFORMATION q[CHUNK];
  const size_t page = 4096, pages = len / page;
  size_t sampled = 0, valid = 0;
  for (size_t i = 0; i < pages;) {
    size_t n = 0;
    for (; n < CHUNK && i < pages; ++n, i += step)
      q[n].VirtualAddress = (PVOID)(base + i * page);
    if (!QueryWorkingSetEx(GetCurrentProcess(), q, (DWORD)(n * sizeof *q))) return -1;
    for (size_t k = 0; k < n; ++k) valid += q[k].VirtualAttributes.Valid;
    sampled += n;
  }
  return sampled ? (double)valid * (double)len / (double)sampled / 1048576.0 : 0;
}
#endif

/* [mem] every 60 s: where the working set is - the guest heap (the engine's
 * own memory), the program's code, the per-thread function tables - and the
 * rest (GPU driver, Dawn, stacks, host buffers). */
static void mem_report(void) {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS_EX pmc;
  memset(&pmc, 0, sizeof pmc);
  pmc.cb = sizeof pmc;
  if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof pmc)) return;
  const double ws = (double)pmc.WorkingSetSize / 1048576.0;
  const double guest = resident_mb((const unsigned char*)g_mem.data, (size_t)g_mem.size, 16);
  double code = 0;
  HMODULE self = GetModuleHandleA(NULL);
  if (self) {
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)self;
    const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)((const unsigned char*)self + dos->e_lfanew);
    code = resident_mb((const unsigned char*)self, nt->OptionalHeader.SizeOfImage, 4);
  }
  double tables = 0;
#ifdef WEBLOX_HAVE_SDL3
  w2c_WebClient* inst = weblox_current_instance();
  if (inst)
    tables = (double)inst->w2c_0x5F_indirect_function_table.size *
             (double)sizeof(wasm_rt_funcref_t) * (double)(weblox_threads_live() + 1) / 1048576.0;
#endif
  fprintf(stderr, "[mem] ws=%.0fMB: guest heap %.0fMB, program code %.0fMB, "
                  "function tables %.0fMB, other %.0fMB (GPU driver, Dawn, stacks, host)\n",
          ws, guest, code, tables, ws - guest - code - tables);
#endif
}

static void health_print(long long now, long long t0) {
  {
    static int n;
    if (n++ % 6 == 0) mem_report();
  }
  double ws, commit, sys_free;
  health_memory(&ws, &commit, &sys_free);
  unsigned live = 0;
  unsigned long long released = 0, unreleased = 0;
  webgpu_object_stats(&live, &released, &unreleased);
  unsigned long ok = 0, failed = 0, retries = 0;
  int active = 0;
#ifdef WEBLOX_USE_HTTP
  weblox_http_counters(&ok, &failed, &retries, &active);
#endif
  int threads = 0;
#ifdef WEBLOX_HAVE_SDL3
  threads = weblox_threads_live();
#endif
  const double secs = 10.0;
  const double fps = g_health_frames / secs;
  const double avg_ms = g_health_frames
      ? (double)g_health_gap_sum_ns / g_health_frames / 1e6 : 0.0;
  fprintf(stderr,
          "[health] t=%llds fps=%.1f frame_avg=%.1fms worst=%.0fms "
          "hitches>50ms=%u freezes>250ms=%u | gpu live=%u freed=%llu "
          "unfreed=%llu | mem ws=%.2fGB commit=%.2fGB sys_commit_left=%.2fGB "
          "| http ok=%lu fail=%lu retry=%lu active=%d | traps=%ld threads=%d\n",
          (now - t0) / 1000000000LL, fps, avg_ms,
          (double)g_health_gap_max_ns / 1e6, g_health_hitches,
          g_health_freezes, live, released, unreleased, ws, commit, sys_free,
          ok, failed, retries, active, (long)g_trap_count, threads);
#if defined(WEBLOX_IOS)
  if (sys_free >= 0.0 && sys_free < 0.5)
    fprintf(stderr, "[health] WARNING: iOS will close the app after %.2f GB more\n", sys_free);
#else
  if (sys_free >= 0.0 && sys_free < 1.0)
    fprintf(stderr, "[health] WARNING: Windows has %.2f GB of commit left; "
                    "allocations will start failing\n", sys_free);
#endif
  weblox_wt_net_report();
  g_health_gap_max_ns = 0;
  g_health_frames = g_health_hitches = g_health_freezes = 0;
  g_health_gap_sum_ns = 0;
}

static void status_write_now(long long now, long long t0, int fps_cap,
                             int headless) {
  weblox_status_numbers n;
  memset(&n, 0, sizeof n);
  const double secs = 2.0;
  n.fps = g_status_frames / secs;
  n.frame_avg_ms = g_status_frames
      ? (double)g_status_gap_sum_ns / g_status_frames / 1e6 : 0.0;
  n.frame_worst_ms = (double)g_status_gap_max_ns / 1e6;
  double sys_free = 0;
  health_memory(&n.mem_ws_gb, &n.mem_commit_gb, &sys_free);
  unsigned long long released = 0, unreleased = 0;
  webgpu_object_stats(&n.gpu_live, &released, &unreleased);
#ifdef WEBLOX_USE_HTTP
  unsigned long retries = 0;
  int active = 0;
  weblox_http_counters(&n.http_ok, &n.http_failed, &retries, &active);
#endif
#ifdef WEBLOX_HAVE_SDL3
  n.threads = weblox_threads_live();
#endif
  n.traps = (long)g_trap_count;
  n.fps_cap = fps_cap;
  n.headless = headless;
  n.uptime_s = (now - t0) / 1000000000LL;
  weblox_status_write(&n);
  g_status_frames = 0;
  g_status_gap_sum_ns = g_status_gap_max_ns = 0;
}

/* Host pumps call engine callbacks (input events, WebGPU completions, audio,
 * fetch completions, WebTransport).  The page runs each of those as its own
 * task: an exception in one is reported and the event loop goes on.  Without
 * a try here, a trap inside one longjmps to whatever trap buffer was left
 * installed by an earlier, already-returned call: on Windows RtlUnwind
 * rejects that with STATUS_BAD_STACK (0xC0000028) and the process dies
 * (crash report of 2026-12-08 21:47).  Each pump now has its own guard. */
#ifdef WEBLOX_HAVE_SDL3
static w2c_WebClient* g_pump_inst;
static void pump_window(void) { weblox_window_pump(); }
static void pump_webgpu(void) { webgpu_pump(); }
static void pump_audio(void) { weblox_audio_service(g_pump_inst); }
#ifdef WEBLOX_USE_HTTP
static void pump_http(void) { weblox_http_pump(g_pump_inst); }
#endif
static void pump_wt(void) { wt_pump(); }

static void guarded_pump(const char* what, void (*fn)(void)) {
  weblox_runtime_state saved;
  weblox_runtime_capture(&saved);
  wasm_rt_trap_t trap = wasm_rt_impl_try();
  if (trap == WASM_RT_TRAP_NONE) {
    fn();
  } else {
    static unsigned reports;
    if (reports++ < 32)
      fprintf(stderr, "[main] %s pump trapped: %s (continuing)\n", what,
              wasm_rt_strerror(trap));
  }
  weblox_runtime_restore(&saved);
}
#define GUARDED_PUMP(what, fn) guarded_pump(what, fn)
#else
#define GUARDED_PUMP(what, fn) fn()
#endif

// g_mem, g_env and g_wasi are defined by the generated stubs.c;
// weblox_instance lives in mem.c, with the rest of the shared host state, so a
// consumer of libwebloxhost.a does not have to define it.

/* ------------------------------------------------------------------------- */
/* Command line                                                              */
/*                                                                            */
/* The flag names are the ones the sibling clients already use (~/Boblox,     */
/* ~/Rum): --place-id and --roblosecurity mean the same thing there, and      */
/* --help/-h is spelled the same way.  A flag only sets the environment       */
/* variable the host already reads, so every WC_* / WEBLOX_* knob keeps       */
/* working unchanged.                                                         */
/* ------------------------------------------------------------------------- */

#define WEBLOX_EXIT_USAGE 2
#define WEBLOX_EXIT_STARTUP 3
#define WEBLOX_EXIT_GPU_LOST 7

static int set_env(const char* name, const char* value) {
#if defined(_WIN32)
  return _putenv_s(name, value) == 0;
#else
  return setenv(name, value, 1) == 0;
#endif
}

// A cookie on argv is visible in `ps`; zero it once it has been copied.
static void scrub(char* s) {
  volatile char* p = (volatile char*)s;
  while (*p) *p++ = 0;
}

// Accepts a bare cookie value or the `.ROBLOSECURITY=<value>` form a browser
// shows.  A value with whitespace or a semicolon would become a second header
// or corrupt the cookie jar, so it is rejected here instead of failing as an
// anonymous session later.
static int normalize_cookie(const char* in, char* out, size_t cap) {
  const char* s = in;
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
  static const char kPrefix[] = ".ROBLOSECURITY=";
  if (!strncmp(s, kPrefix, sizeof kPrefix - 1)) s += sizeof kPrefix - 1;
  size_t n = strlen(s);
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' ||
               s[n - 1] == '\n'))
    --n;
  if (n == 0 || n >= cap) return 0;
  for (size_t i = 0; i < n; ++i) {
    if (s[i] == ';' || s[i] == ' ' || s[i] == '\t' || s[i] == '\r' ||
        s[i] == '\n')
      return 0;
  }
  memcpy(out, s, n);
  out[n] = 0;
  return 1;
}

typedef struct {
  int self_test;
  int input_test;
} cli_options;

static void print_usage(const char* program) {
  const char* p = (program && *program) ? program : "rhyoblox";
  printf(
      "Usage: %s [options]\n"
      "\n"
      "Runs the Roblox web client.  Without --self-test it runs until the\n"
      "window closes or Ctrl+C; WEBLOX_RUN_MS and WEBLOX_RUN_TURNS bound a\n"
      "run, and every WC_* variable still configures it.\n"
      "\n"
      "  --place-id N          place to join (default 189707)\n"
      "  --roblosecurity V     .ROBLOSECURITY value, or a \".ROBLOSECURITY=\"\n"
      "                        header (or $ROBLOX_ROBLOSECURITY)\n"
      "  --job-id ID           join this server (a game instance id)\n"
      "  --window-size WxH     initial window size, e.g. 1280x720\n"
      "  --fps-cap N           at most N engine frames per second (0 = off)\n"
      "  --background-fps N    frame cap while the window is unfocused or\n"
      "                        minimised (0 = same as --fps-cap)\n"
      "  --headless            hidden window, no audio, low priority, 10 fps\n"
      "  --full-headless       render pipeline stripped: no GPU draws, no\n"
      "                        texture/mesh/sound/font/shader fetches, no\n"
      "                        audio, no window. Physics, scripts and the\n"
      "                        replication network still run at full fps.\n"
      "                        For mass-farming setups; aims at 50-150 MB\n"
      "                        RAM and 1-3% CPU per instance.\n"
      "                        unless --fps-cap says otherwise\n"
      "  --mute                no audio\n"
      "  --title TEXT          window title, e.g. the account name\n"
      "  --status-file PATH    rewrite PATH with a JSON status every 2 s\n"
      "  --game-tap-file PATH  rewrite PATH with a JSON snapshot of live\n"
      "                        game state (self CFrame, players, UIs) at\n"
      "                        10 Hz for an inspector panel. Defaults to\n"
      "                        <status-file>.game.json when --status-file\n"
      "                        is set and this is not.\n"
      "  --exit-on-leave       close when the game leaves (Leave Game)\n"
      "  --self-test           instantiate the engine, check that the asset\n"
      "                        list is findable, print SMOKE_OK and exit\n"
      "  --input-test          run the DOM keyboard/text-input contract test\n"
      "                        (no engine, window or guest memory) and exit\n"
      "  --version             print the build stamp and engine pin\n"
      "  --help, -h            show this help\n"
      "\n"
      "Exit codes: 0 success (window closed or left the game), 2 bad option,\n"
      "3 startup failed, 7 GPU device lost.\n",
      p);
}

static void print_version(void) {
  printf("rhyoblox (%s)\n", WEBLOX_PLATFORM);
  printf("  commit  %s%s\n", WEBLOX_BUILD_COMMIT,
         WEBLOX_BUILD_DIRTY ? " (dirty)" : "");
  printf("  client  %s\n", WEBLOX_CLIENT_VERSION);
  printf("  engine  %s %s %s\n", WEBLOX_ENGINE_VERSION, WEBLOX_ENGINE_LINKAGE,
         WEBLOX_ENGINE_OPT);
  printf("  wc.h    %s\n", WEBLOX_WC_H_SHA256);
}

// 0 = continue, 1 = help/version already printed, 2 = bad option.
static int parse_args(int argc, char** argv, cli_options* opt) {
  for (int i = 1; i < argc; ++i) {
    char* arg = argv[i];
    char* value = NULL;
    // --opt=value, the spelling the sibling clients accept too.
    if (arg[0] == '-' && arg[1] == '-') {
      char* eq = strchr(arg, '=');
      if (eq) {
        *eq = 0;
        value = eq + 1;
      }
    }
    const char* name = arg;

    if (!strcmp(name, "--help") || !strcmp(name, "-h")) {
      if (value) {
        fprintf(stderr, "%s takes no value\n", name);
        return WEBLOX_EXIT_USAGE;
      }
      print_usage(argv[0]);
      return 1;
    }
    if (!strcmp(name, "--version")) {
      if (value) {
        fprintf(stderr, "%s takes no value\n", name);
        return WEBLOX_EXIT_USAGE;
      }
      print_version();
      return 1;
    }
    if (!strcmp(name, "--self-test")) {
      if (value) {
        fprintf(stderr, "%s takes no value\n", name);
        return WEBLOX_EXIT_USAGE;
      }
      opt->self_test = 1;
      continue;
    }
    if (!strcmp(name, "--input-test")) {
      if (value) {
        fprintf(stderr, "%s takes no value\n", name);
        return WEBLOX_EXIT_USAGE;
      }
      opt->input_test = 1;
      continue;
    }
    if (!strcmp(name, "--place-id")) {
      if (!value) {
        if (i + 1 >= argc) {
          fprintf(stderr, "%s needs a value\n", name);
          return WEBLOX_EXIT_USAGE;
        }
        value = argv[++i];
      }
      errno = 0;
      char* end = NULL;
      const long long place = strtoll(value, &end, 10);
      if (errno == ERANGE || end == value || *end || place <= 0) {
        fprintf(stderr, "invalid --place-id: expected a positive place ID\n");
        return WEBLOX_EXIT_USAGE;
      }
      char buf[32];
      snprintf(buf, sizeof buf, "%lld", place);
      if (!set_env("WC_PLACE", buf)) {
        fprintf(stderr, "could not apply --place-id\n");
        return WEBLOX_EXIT_USAGE;
      }
      continue;
    }
    if (!strcmp(name, "--roblosecurity")) {
      if (!value) {
        if (i + 1 >= argc) {
          fprintf(stderr, "%s needs a value\n", name);
          return WEBLOX_EXIT_USAGE;
        }
        value = argv[++i];
      }
      char cookie[4096];
      if (!normalize_cookie(value, cookie, sizeof cookie)) {
        fprintf(stderr, "invalid --roblosecurity: expected a cookie value\n");
        return WEBLOX_EXIT_USAGE;
      }
      const int ok = set_env("WC_COOKIE", cookie);
      memset(cookie, 0, sizeof cookie);
      scrub(value);
      if (!ok) {
        fprintf(stderr, "could not apply --roblosecurity\n");
        return WEBLOX_EXIT_USAGE;
      }
      continue;
    }
    /* Flags without a value. */
    {
      static const struct { const char* flag; const char* env; } bare[] = {
          {"--headless", "WEBLOX_HEADLESS"},
          {"--full-headless", "WEBLOX_FULL_HEADLESS"},
          {"--mute", "WEBLOX_NO_AUDIO"},
          {"--exit-on-leave", "WEBLOX_EXIT_ON_LEAVE"},
      };
      int handled = 0;
      for (size_t k = 0; k < sizeof bare / sizeof bare[0]; ++k) {
        if (strcmp(name, bare[k].flag)) continue;
        if (value) {
          fprintf(stderr, "%s takes no value\n", name);
          return WEBLOX_EXIT_USAGE;
        }
        if (!set_env(bare[k].env, "1")) {
          fprintf(stderr, "could not apply %s\n", name);
          return WEBLOX_EXIT_USAGE;
        }
        handled = 1;
      }
      if (handled) continue;
    }
    /* Flags with a value; each only sets the variable the host reads. */
    if (!strcmp(name, "--job-id") || !strcmp(name, "--window-size") ||
        !strcmp(name, "--fps-cap") || !strcmp(name, "--background-fps") ||
        !strcmp(name, "--title") || !strcmp(name, "--status-file") ||
        !strcmp(name, "--game-tap-file")) {
      if (!value) {
        if (i + 1 >= argc) {
          fprintf(stderr, "%s needs a value\n", name);
          return WEBLOX_EXIT_USAGE;
        }
        value = argv[++i];
      }
      const char* env = NULL;
      if (!strcmp(name, "--job-id")) {
        size_t len = strlen(value);
        int ok = len > 0 && len <= 64;
        for (const char* c = value; ok && *c; ++c)
          ok = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f') ||
               (*c >= 'A' && *c <= 'F') || *c == '-';
        if (!ok) {
          fprintf(stderr, "invalid --job-id: expected a server id\n");
          return WEBLOX_EXIT_USAGE;
        }
        env = "WC_JOB_ID";
      } else if (!strcmp(name, "--window-size")) {
        int w = 0, h = 0;
        char extra = 0;
        if (sscanf(value, "%dx%d%c", &w, &h, &extra) != 2 || w < 320 ||
            h < 240 || w > 7680 || h > 4320) {
          fprintf(stderr, "invalid --window-size: expected WxH, 320x240 to "
                          "7680x4320\n");
          return WEBLOX_EXIT_USAGE;
        }
        env = "WC_WINDOW_SIZE";
      } else if (!strcmp(name, "--fps-cap") ||
                 !strcmp(name, "--background-fps")) {
        errno = 0;
        char* end = NULL;
        const long n = strtol(value, &end, 10);
        if (errno || end == value || *end || n < 0 || n > 1000) {
          fprintf(stderr, "invalid %s: expected 0 to 1000\n", name);
          return WEBLOX_EXIT_USAGE;
        }
        env = !strcmp(name, "--fps-cap") ? "WEBLOX_FPS_CAP" : "WEBLOX_BG_FPS";
      } else if (!strcmp(name, "--title")) {
        if (strlen(value) > 200) {
          fprintf(stderr, "invalid --title: at most 200 characters\n");
          return WEBLOX_EXIT_USAGE;
        }
        env = "WEBLOX_TITLE";
      } else if (!strcmp(name, "--status-file")) {
        if (!*value || strlen(value) > 900) {
          fprintf(stderr, "invalid --status-file\n");
          return WEBLOX_EXIT_USAGE;
        }
        env = "WEBLOX_STATUS_FILE";
      } else {
        if (!*value || strlen(value) > 900) {
          fprintf(stderr, "invalid --game-tap-file\n");
          return WEBLOX_EXIT_USAGE;
        }
        env = "WEBLOX_GAME_TAP_FILE";
      }
      if (!set_env(env, value)) {
        fprintf(stderr, "could not apply %s\n", name);
        return WEBLOX_EXIT_USAGE;
      }
      continue;
    }
    fprintf(stderr, "unknown option: %s\n", arg);
    fprintf(stderr, "try --help\n");
    return WEBLOX_EXIT_USAGE;
  }
  return 0;
}

// Boblox and Rum both accept the cookie from the environment.  WC_COOKIE and
// WC_COOKIE_FILE stay the host's own spelling and win over this fallback.
static void cookie_from_environment(void) {
  if (getenv("WC_COOKIE") || getenv("WC_COOKIE_FILE")) return;
  const char* e = getenv("ROBLOX_ROBLOSECURITY");
  if (!e || !*e) e = getenv("RBX_ROBLOSECURITY");
  if (e && *e) {
    set_env("WC_COOKIE", e);
    return;
  }
  fprintf(stderr,
          "[host] no cookie: pass --roblosecurity or set WC_COOKIE_FILE; "
          "joining as a guest\n");
}

#ifdef WEBLOX_HAVE_SDL3
static void main_turn(void* arg) {
  w2c_WebClient_0x5F_main_argc_argv((w2c_WebClient*)arg, 0, 0);
}
#endif

// Monotonic nanoseconds for the startup/frame benchmark.  wall_ms() is a
// calendar clock, which an NTP step can move; a timing number must not be.
static long long now_ns(void) {
#ifdef _WIN32
  static LARGE_INTEGER frequency;
  static int have_frequency;
  if (!have_frequency) {
    QueryPerformanceFrequency(&frequency);
    have_frequency = 1;
  }
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  if (frequency.QuadPart == 0) return 0;
  return (long long)(counter.QuadPart * 1000000000LL / frequency.QuadPart);
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
}

static long long wall_ms(void) {
#ifdef _WIN32
  LARGE_INTEGER frequency, counter;
  QueryPerformanceFrequency(&frequency);
  QueryPerformanceCounter(&counter);
  return (long long)(counter.QuadPart * 1000 / frequency.QuadPart);
#else
  struct timespec ts;
  if (timespec_get(&ts, TIME_UTC) != TIME_UTC) return 0;
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

#if defined(_WIN32) && defined(WEBLOX_ENGINE_DLL)
// A shared engine DLL exports these module constants as data addresses, and
// WC.h declares them without __declspec(dllimport), so clang-cl would read the
// import table instead of the DLL's data.  Resolve by name.  Static and source
// builds link the symbols directly and must not take this path: there is no
// DLL to look them up in.
static const void* dll_constant(const char* name) {
  HMODULE module = GetModuleHandleA("engine-windows-x64.dll");
  FARPROC address = module ? GetProcAddress(module, name) : NULL;
  if (!address) {
    fprintf(stderr, "missing DLL constant %s\n", name);
    abort();
  }
  return (const void*)address;
}
#endif

static void allocate_memory(void) {
#if defined(_WIN32) && defined(WEBLOX_ENGINE_DLL)
  const u64 max_pages = *(const u64*)dll_constant("wasm2c_WebClient_max_env_memory");
  const u64 page_size =
      *(const u32*)dll_constant("wasm2c_WebClient_pagesize_env_memory");
  const u8 is64 = *(const u8*)dll_constant("wasm2c_WebClient_is64_env_memory");
#else
  const u64 max_pages = wasm2c_WebClient_max_env_memory;
  const u64 page_size = wasm2c_WebClient_pagesize_env_memory;
  const u8 is64 = wasm2c_WebClient_is64_env_memory;
#endif
#ifdef _WIN32
  // WABT reserves 8 GiB with guard pages on Windows; that fails on runners.
  // Reserve the 4 GiB range directly and commit all of it: data segments live
  // near 2 GiB.
  const u64 reserve_bytes = max_pages * page_size;
  unsigned char* base = (unsigned char*)VirtualAlloc(
      NULL, (SIZE_T)reserve_bytes, MEM_RESERVE, PAGE_NOACCESS);
  if (!base || !VirtualAlloc(base, (SIZE_T)reserve_bytes, MEM_COMMIT,
                             PAGE_READWRITE)) {
    fprintf(stderr, "VirtualAlloc failed for guest memory\n");
    abort();
  }
  g_mem.data = (void*)base;
  g_mem.data_end = base + reserve_bytes;
  g_mem.pages = max_pages;
  g_mem.max_pages = max_pages;
  g_mem.size = reserve_bytes;
  g_mem.page_size = (u32)page_size;
  g_mem.is64 = is64 != 0;
  InitializeCriticalSection(&g_mem.mem_lock);
#elif defined(WEBLOX_IOS)
  /* iOS caps an app's address space (a sideloaded app has no
   * extended-virtual-addressing entitlement), so WABT's 8 GiB guard
   * reservation, or even the 4 GiB maximum, can fail.  The page gives the
   * engine FIntWasmMemoryPages (32768 = 2 GiB, initial = maximum) and it never
   * grows, so map that much (lazily: untouched pages cost nothing) and keep as
   * much PROT_NONE guard behind it as the system allows, so a stray access
   * faults instead of landing in another mapping.  WEBLOX_MEMORY_PAGES
   * overrides the page count. */
  u64 pages = 32768;
  {
    const char* e = getenv("WEBLOX_MEMORY_PAGES");
    if (e && *e && atoll(e) > 0) pages = (u64)atoll(e);
    if (pages > max_pages) pages = max_pages;
  }
  const u64 bytes = pages * page_size;
  static const u64 totals[] = {8ull << 30, 6ull << 30, 4ull << 30, 3ull << 30, 0};
  unsigned char* base = MAP_FAILED;
  u64 reserved = 0;
  for (size_t i = 0; i < sizeof totals / sizeof totals[0]; ++i) {
    reserved = totals[i] ? totals[i] : bytes;
    if (reserved < bytes) continue;
    base = (unsigned char*)mmap(NULL, (size_t)reserved, PROT_NONE,
                                MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base != MAP_FAILED) break;
  }
  if (base == MAP_FAILED || mprotect(base, (size_t)bytes, PROT_READ | PROT_WRITE) != 0) {
    fprintf(stderr, "guest memory: mmap of %llu MiB failed\n",
            (unsigned long long)(bytes >> 20));
    abort();
  }
  fprintf(stderr, "[mem] guest %llu MiB in a %llu MiB reservation\n",
          (unsigned long long)(bytes >> 20), (unsigned long long)(reserved >> 20));
  g_mem.data = (void*)base;
  g_mem.data_end = base + bytes;
  g_mem.pages = pages;
  g_mem.max_pages = pages;
  g_mem.size = bytes;
  g_mem.page_size = (u32)page_size;
  g_mem.is64 = is64 != 0;
  pthread_mutex_init(&g_mem.mem_lock, NULL);
#else
  // mmap reserves 4 GiB lazily; commit nothing until the guest touches it.
  wasm_rt_allocate_memory_shared(&g_mem, max_pages, max_pages, is64,
                                 (u32)page_size);
#endif
}

static void free_memory(void) {
#ifdef _WIN32
  DeleteCriticalSection(&g_mem.mem_lock);
  VirtualFree((void*)g_mem.data, 0, MEM_RELEASE);
#elif defined(WEBLOX_IOS)
  /* the process ends with the game (the app exits after rhyoblox_ios_run) */
#else
  wasm_rt_free_memory_shared(&g_mem);
#endif
}

// Frame samples are kept per turn so the comparison between two engine builds
// can use a median instead of a mean over wildly different frames.  The array
// is bounded: a run may ask for more turns than this, it just stops recording.
#define BENCH_SAMPLE_LIMIT 200000

static int cmp_ll(const void* a, const void* b) {
  const long long x = *(const long long*)a;
  const long long y = *(const long long*)b;
  return (x > y) - (x < y);
}

// pct-th percentile of a microsecond sample array; 0 when there is no sample.
static long long percentile_us(const long long* values, int count, int pct) {
  if (!values || count <= 0) return 0;
  long long* sorted = malloc((size_t)count * sizeof *sorted);
  if (!sorted) return 0;
  memcpy(sorted, values, (size_t)count * sizeof *sorted);
  qsort(sorted, (size_t)count, sizeof *sorted, cmp_ll);
  const long long at = sorted[(long long)(count - 1) * pct / 100];
  free(sorted);
  return at;
}

#ifdef _WIN32
/* The C runtime hands main() its arguments in the ANSI code page, so a window
 * title like "WebClient · Name" (or any non-English display name) arrived as
 * "WebClient ? Name".  Rebuild argv as UTF-8 from the wide command line;
 * SDL and the status file expect UTF-8.  Keeps the original on any failure. */
static char** utf8_argv(int* argc, char** argv) {
  typedef LPWSTR* (WINAPI * split_fn)(LPCWSTR, int*);
  HMODULE sh = LoadLibraryA("shell32.dll");
  split_fn split = sh ? (split_fn)(void*)GetProcAddress(sh, "CommandLineToArgvW") : NULL;
  int n = 0;
  LPWSTR* w = split ? split(GetCommandLineW(), &n) : NULL;
  if (!w || n != *argc) return argv;
  char** out = (char**)calloc((size_t)n + 1, sizeof *out);
  if (!out) return argv;
  for (int i = 0; i < n; ++i) {
    int len = WideCharToMultiByte(CP_UTF8, 0, w[i], -1, NULL, 0, NULL, NULL);
    out[i] = len > 0 ? (char*)malloc((size_t)len) : NULL;
    if (!out[i] || !WideCharToMultiByte(CP_UTF8, 0, w[i], -1, out[i], len, NULL, NULL))
      return argv;
  }
  LocalFree(w);
  return out;
}
#endif

#if defined(WEBLOX_IOS)
/* The iPhone app (Swift, UIKit) calls this on the main thread to run one
 * game, then exits: the host's globals are one game's.  The launch settings
 * are environment variables set by the app before the call. */
#define main rhyoblox_main
int rhyoblox_main(int argc, char** argv);
/* iOS gives the main thread a 1 MiB stack (desktops: 8 MiB).  The engine's
 * startup ran out of it on the first iPhone runs ("call stack exhausted" on
 * the main thread in the O0 build, 2026-12-09), so the whole host runs on a
 * 128 MiB coroutine stack: still the main thread, as UIKit and SDL require,
 * with a desktop-sized stack.  Untouched stack pages cost nothing. */
#include "minicoro.h"
static int g_ios_argc, g_ios_ret;
static char** g_ios_argv;
static void ios_main_body(mco_coro* co) {
  (void)co;
  g_ios_ret = rhyoblox_main(g_ios_argc, g_ios_argv);
}
__attribute__((visibility("default"))) int rhyoblox_ios_run(int argc, char** argv) {
  SDL_SetMainReady();
  g_ios_argc = argc;
  g_ios_argv = argv;
  mco_desc desc = mco_desc_init(ios_main_body, 128u * 1024u * 1024u);
  mco_coro* co = NULL;
  if (mco_create(&co, &desc) != MCO_SUCCESS) return rhyoblox_main(argc, argv);
  mco_resume(co);
  return g_ios_ret;
}
#endif

int main(int argc, char** argv) {
  const long long t_start = now_ns();
  setvbuf(stdout, NULL, _IONBF, 0);
#ifdef _WIN32
  argv = utf8_argv(&argc, argv);
#endif

  /* Diagnostics: when WEBLOX_LOG_FILE is set, send stderr (all the host trace)
   * to that file, unbuffered, so a capture survives a pipe and a force-kill of
   * a hung process. Without this the only way to capture a run is the console
   * scrollback, which the high-frequency traces overrun within a minute. */
  {
    const char* logpath = getenv("WEBLOX_LOG_FILE");
    if (logpath && *logpath) {
      if (freopen(logpath, "w", stderr)) {
        setvbuf(stderr, NULL, _IONBF, 0);
      }
    }
  }

#if defined(__ANDROID__)
  /* There is no CA bundle file on Android; the system store is an
   * OpenSSL-style hashed directory, which OpenSSL (WebTransport) reads
   * through SSL_CERT_DIR.  curl is built with the same path. */
  if (!getenv("SSL_CERT_DIR")) set_env("SSL_CERT_DIR", "/system/etc/security/cacerts");
  fprintf(stderr, "[host] android build\n");
#endif
#if defined(WEBLOX_MOBILE)
  /* An app process starts in "/", which it cannot write; the cache and asset
   * paths (WC_ROOT ".", data/...) are relative, so move to the app's folder.
   * (iOS: the app passes SSL_CERT_FILE, its bundled CA list.) */
  {
    const char* wd = getenv("WEBLOX_WORKDIR");
    if (wd && *wd) {
      mkdir(wd, 0700);
      if (chdir(wd) != 0) fprintf(stderr, "[host] chdir %s failed: %s\n", wd, strerror(errno));
    }
  }
#endif

  cli_options opt;
  memset(&opt, 0, sizeof opt);
  {
    const int parsed = parse_args(argc, argv, &opt);
    if (parsed == 1) return 0;  // --help / --version already printed
    if (parsed != 0) return parsed;
  }
  if (opt.input_test) return weblox_input_self_test();
  if (!opt.self_test) cookie_from_environment();

  // Refuse to run without the two things a real join needs: a place to join
  // and a cookie to authenticate with.  Without them the host would just open
  // an empty window, which is never what the user wants.
  if (!opt.self_test && !opt.input_test) {
    const int has_place = getenv("WC_PLACE") != NULL;
    const int has_cookie =
        getenv("WC_COOKIE") != NULL || getenv("WC_COOKIE_FILE") != NULL ||
        getenv("ROBLOX_ROBLOSECURITY") != NULL ||
        getenv("RBX_ROBLOSECURITY") != NULL;
    if (!has_place || !has_cookie) {
      print_usage(argv[0]);
      fprintf(stderr,
              "\nerror: --place-id and --roblosecurity (or their WC_* env "
              "vars) are required to run\n");
      return WEBLOX_EXIT_USAGE;
    }
  }

  printf("CPP_BEGIN\n");
  wasm_rt_init();
  /* Game-state sidecar: must come up before the engine does so the tap
   * library gets its setters wired for the first frame's uniforms. */
  if (!opt.self_test && !opt.input_test) weblox_game_tap_init();
  printf("RT_INIT\n");
  allocate_memory();
  printf("MEM=%llu\n", (unsigned long long)g_mem.size);
  // After wasm_rt_init so it sits in front of the runtime's own handler; the
  // 8 GiB span covers wasm32 guard pages, which are guest faults, not crashes.
  weblox_crash_report_install(g_mem.data, 8ull << 30);
#ifdef _WIN32
  /* Windows rounds every timed wait (condition variables, Sleep) up to the
   * process timer tick, 15.6 ms by default; since Windows 10 2004 another
   * program raising it no longer helps this one.  The engine's workers poll
   * guest words in 4 ms condition waits (atomics.c: the published engine's
   * Atomics.notify does not reach the host), so each wake could come up to
   * 15.6 ms late: worker jobs finished late and frames hitched.  A browser
   * raises the tick to 1 ms while a page is animating; so does this.
   * WEBLOX_TIMER_1MS=0 leaves the system default. */
  if (!(getenv("WEBLOX_TIMER_1MS") && *getenv("WEBLOX_TIMER_1MS") == '0')) {
    HMODULE winmm = LoadLibraryA("winmm.dll");
    typedef unsigned (WINAPI * tbp_fn)(unsigned);
    tbp_fn tbp = winmm ? (tbp_fn)(void*)GetProcAddress(winmm, "timeBeginPeriod") : NULL;
    if (tbp && tbp(1) == 0) fprintf(stderr, "[host] timer resolution 1 ms\n");
    else fprintf(stderr, "[host] timer resolution unchanged (winmm unavailable)\n");
  }
#endif
  weblox_asm_const_init();
#ifdef WEBLOX_HAVE_SDL3
  weblox_fibers_init();
  int have_window = 0;
  /* --full-headless implies --headless. Without a GPU-work vsync the main
   * loop spins at thousands of iterations per second and starves the input
   * pipe thread (Test Input and input scripts stop firing). Cap at 60 FPS
   * so the pacing sleep actually runs and other threads get CPU. The
   * engine's internal tick (physics, scripts, replication) still runs at
   * that same 60 — plenty for farming scripts. */
  if (!opt.self_test && env_flag("WEBLOX_FULL_HEADLESS")) {
    set_env("WEBLOX_HEADLESS", "1");
    set_env("WEBLOX_NO_AUDIO", "1");
    /* Level 3 = farming preset: 512 MiB wasm heap cap + terrain/particle/
     * lighting/audio/telemetry off + InExperience patch system off. See
     * prepare.c k_low_mem_3. */
    if (!getenv("WEBLOX_LOW_MEMORY")) set_env("WEBLOX_LOW_MEMORY", "3");
    if (!getenv("WC_WINDOW_SIZE"))    set_env("WC_WINDOW_SIZE", "320x240");
    if (!getenv("WEBLOX_FPS_CAP"))    set_env("WEBLOX_FPS_CAP", "60");
#ifdef _WIN32
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
#endif
    fprintf(stderr,
            "[host] full-headless: no GPU work, no render-only fetches, "
            "no audio, no window, 60 FPS cap, memory saver level 3\n");
  }
  if (!opt.self_test && env_flag("WEBLOX_HEADLESS")) {
    /* Headless: the window stays hidden (window_sdl.c), no audio, and unless a
     * cap was given the engine runs at 10 frames a second; below-normal
     * priority keeps several clients from starving the desktop. */
    set_env("WEBLOX_NO_AUDIO", "1");
    if (!env_flag("WEBLOX_FULL_HEADLESS") && !getenv("WEBLOX_FPS_CAP"))
      set_env("WEBLOX_FPS_CAP", "10");
    /* Nobody sees the picture: render small (the engine sizes its render
     * targets to the canvas) and use the strongest memory saver
     * (prepare.c / host_info.c) unless the launcher chose otherwise. */
    if (!getenv("WC_WINDOW_SIZE")) set_env("WC_WINDOW_SIZE", "640x360");
    if (!getenv("WEBLOX_LOW_MEMORY")) set_env("WEBLOX_LOW_MEMORY", "2");
#ifdef _WIN32
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
#endif
    fprintf(stderr, "[host] headless: hidden window, no audio, fps cap %s\n",
            getenv("WEBLOX_FPS_CAP"));
  }
  if (!opt.self_test) {
    /* Ask for a WebGPU adapter before SDL creates its EGL/GLES context: some
     * WebGPU implementations (wgpu-native's GLES backend) fail with BadAccess
     * once another EGL context exists on the thread.  Dawn/Vulkan does not care
     * either way, so this order is safe for both. */
    webgpu_init();
    have_window = weblox_window_init(1280, 720);
    gl_init(weblox_window_gl_loader());
    g_no_audio = getenv("WEBLOX_NO_AUDIO") != NULL;
    if (!g_no_audio) weblox_audio_init();
    wt_init();
    if (!have_window)
      fprintf(stderr, "[host] no window; running without a surface\n");
  }
#endif
  const long long t_preinit = now_ns();

  w2c_WebClient inst;
  memset(&inst, 0, sizeof inst);
  wasm2c_WebClient_instantiate(&inst, &g_env, &g_wasi);
  weblox_instance = &inst;
  const long long t_instantiate = now_ns();
  printf("SMOKE_OK mem=%llu\n", (unsigned long long)g_mem.size);
  // `instantiate` is the engine-dependent part of startup: it materialises the
  // data segments and the function tables.  Machine-readable so two engine
  // archives can be compared without parsing prose.
  printf("BENCH startup_ms=%lld preinit_ms=%lld instantiate_ms=%lld\n",
         (t_instantiate - t_start) / 1000000,
         (t_preinit - t_start) / 1000000,
         (t_instantiate - t_preinit) / 1000000);

  /* CI gate: prove the engine instantiates and the packaged asset list is
   * findable, without a display, a GPU or a network.  This is what `ctest` and
   * the packaged-bundle leg run; a bundle whose data/meta.json did not travel
   * with the executable fails here instead of at the first asset fetch. */
  if (opt.self_test) {
    const char* meta = weblox_vfs_manifest_path();
    if (!meta) {
      fprintf(stderr,
              "[host] self-test: no asset metadata (data/meta.json belongs "
              "beside the executable)\n");
      _Exit(WEBLOX_EXIT_STARTUP);
    }
    if (!weblox_wt_datagram_selftest()) {
      fprintf(stderr,
              "[host] self-test: datagram prefix framing failed\n");
      _Exit(WEBLOX_EXIT_STARTUP);
    }
    printf("SELFTEST datagram_prefix=ok\n");
    printf("SELFTEST meta=%s\n", meta);
    _Exit(0);
  }

#ifndef WEBLOX_HAVE_SDL3
  fprintf(stderr,
          "[host] this build has no window/SDL3 support; only --self-test "
          "can run\n");
  return WEBLOX_EXIT_STARTUP;
#else
  const char* run_ms = getenv("WEBLOX_RUN_MS");
  const char* run_turns_env = getenv("WEBLOX_RUN_TURNS");
  const char* warm_env = getenv("WEBLOX_WARMUP_TURNS");
  const int run_turns =
      (run_turns_env && *run_turns_env) ? atoi(run_turns_env) : 0;
  const int warmup_turns = (warm_env && *warm_env) ? atoi(warm_env) : 0;
  /* Optional frame capture: WEBLOX_CAPTURE_PPM names a prefix and
   * WEBLOX_CAPTURE_EVERY=250 writes <prefix>-250.ppm, -500.ppm, ... .  This
   * is how a black window is told apart from a real frame. */
  const char* capture_path = getenv("WEBLOX_CAPTURE_PPM");
  const char* capture_every_env = getenv("WEBLOX_CAPTURE_EVERY");
  const int capture_every =
      (capture_every_env && *capture_every_env) ? atoi(capture_every_env) : 0;

  // ctors is the one 1.2 M-line run-once function; timing it separately is
  // what tells an opt-level change on that function apart from the run loop.
  const long long t_ctors_begin = now_ns();
  w2c_WebClient_0x5F_wasm_call_ctors(&inst);
  weblox_deferred_fill_funcrefs(&inst);
  const long long t_ctors = now_ns();
  weblox_thread_maybe_init_main(&inst);
  if (weblox_prepare(&inst) != 0) {
    fprintf(stderr,
            "[host] prepare failed; refusing to run an unconfigured client\n");
    weblox_window_shutdown();
    return WEBLOX_EXIT_STARTUP;
  }
#ifdef WEBLOX_USE_HTTP
  // WC_WT_CONNECT=1 drives the host's own WebTransport client against the
  // join the host just prefetched.  The real client starts that connection
  // from the engine's network thread instead (measured 2026-12-03), so this
  // is the probe that tells the host's transport apart from its trigger.
  if (getenv("WC_WT_CONNECT") && weblox_http_wt_connect() != 0)
    fprintf(stderr, "[http] wt connect failed\n");
#endif
  const long long t_prepare = now_ns();
  void* root = weblox_run_on_root(&inst, main_turn, &inst);
  const long long t_root = now_ns();
  // A fixed turn count is the comparable workload: with a wall-clock budget
  // the number of turns itself depends on frame time, which is the quantity
  // under test.
  const int sample_cap = run_turns > 0 && run_turns < BENCH_SAMPLE_LIMIT
                             ? run_turns
                             : BENCH_SAMPLE_LIMIT;
  long long* sample_buf =
      malloc((size_t)sample_cap * 3 * sizeof *sample_buf);
  long long* engine_us = sample_buf;
  long long* present_us = sample_buf ? sample_buf + sample_cap : NULL;
  long long* host_us = sample_buf ? sample_buf + 2 * sample_cap : NULL;
  int samples = 0;
  int turns = 0;
  long long first_frame_ns = 0;
  /* User-visible stall: the longest interval with no new frame on the native
   * surface.  A fetch that parks the engine's turn shows up here, not in
   * engine_us, because a parked turn returns from the pump immediately and is
   * resumed on a later loop iteration. */
  u64 presents_seen = webgpu_presents();
  long long last_present_ns = now_ns();
  long long worst_gap_ns = 0;
  int stalls_over_250ms = 0;
  /* Longest turn seen since the last present, with the same phase split as
   * `[stall]`.  A gap made of short turns means the engine chose not to
   * present (loading, GC, shader work); a gap whose max turn is long shows
   * which host phase held it. */
  long long gap_turns = 0;
  long long gap_max_turn_ns = 0, gap_max_pump_ns = 0, gap_max_engine_ns = 0;
  long long gap_max_host_ns = 0, gap_max_present_ns = 0;
  /* Transport/fetch totals at the last present.  The delta printed with a gap
   * distinguishes replication bursts and parked asset fetches from a frame the
   * engine simply did not present. */
  weblox_wt_dgram_stats gap_dgram_base = {0};
  unsigned long gap_parks_base = 0, gap_blocks_base = 0;
  weblox_wt_get_dgram_stats(&gap_dgram_base);
#ifdef WEBLOX_USE_HTTP
  weblox_http_stats(&gap_parks_base, &gap_blocks_base);
#endif
  const int stall_log = getenv("WC_STALL_LOG") != NULL;
  const long long t_loop = now_ns();
  /* No budget means run until the window closes or Ctrl+C, the same default
   * the sibling clients have.  A budget of 0 also means unbounded. */
  const long long budget_ms =
      (run_ms && *run_ms) ? strtoll(run_ms, NULL, 10) : 0;
  const long long deadline = budget_ms > 0 ? wall_ms() + budget_ms : 0;
  while (run_turns > 0 ? turns < run_turns
                       : (deadline == 0 || wall_ms() < deadline)) {
    const long long p_start = now_ns();
    {
      /* On Windows, dragging or resizing the window runs a modal loop that
       * stops this one; so does a sleeping laptop.  Name the pause. */
      static long long prev_start, next_health;
      if (prev_start && p_start - prev_start > 1000000000LL)
        fprintf(stderr,
                "[stall] main loop was blocked for %lld ms (window drag/resize, "
                "system sleep or a long engine call)\n",
                (p_start - prev_start) / 1000000LL);
      prev_start = p_start;
      if (!next_health) next_health = p_start + 10000000000LL;
      if (p_start >= next_health) {
        health_print(p_start, t_loop);
        next_health = p_start + 10000000000LL;
      }
      /* FPS caps (--fps-cap, --background-fps, headless).  0 = the engine's
       * own pacing, exactly as before these options existed. */
      static int fg_cap = -1, bg_cap = 0, headless_run = 0;
      static long long next_status;
      if (fg_cap < 0) {
        fg_cap = env_int("WEBLOX_FPS_CAP", 0);
        bg_cap = env_int("WEBLOX_BG_FPS", 0);
        headless_run = env_flag("WEBLOX_HEADLESS");
        if (fg_cap || bg_cap)
          fprintf(stderr, "[host] fps cap %d, background %d\n", fg_cap, bg_cap);
      }
      const int cap =
          (!headless_run && bg_cap > 0 && !weblox_window_active()) ? bg_cap
                                                                    : fg_cap;
#ifdef WEBLOX_HAVE_SDL3
      weblox_deferred_set_turn_interval_ns(
          cap > 0 ? 1000000000ull / (unsigned long long)cap : 0);
#endif
      if (!next_status) next_status = p_start + 2000000000LL;
      if (p_start >= next_status) {
        status_write_now(p_start, t_loop, cap, headless_run);
        next_status = p_start + 2000000000LL;
      }
      /* game-state sidecar: 10 Hz, self-paced inside the tap writer. */
      weblox_game_tap_tick(p_start);
    }
    if (webgpu_device_lost()) {
      /* Nothing can be drawn again on this device; end so a launcher can
       * restart the client instead of leaving a frozen window. */
      fprintf(stderr, "[exit] GPU device lost; exiting with code %d\n",
              WEBLOX_EXIT_GPU_LOST);
      weblox_status_set_state("gpu-lost");
      weblox_status_set_exit(WEBLOX_EXIT_GPU_LOST, "GPU device lost");
      g_exit_code = WEBLOX_EXIT_GPU_LOST;
      break;
    }
#ifdef WEBLOX_HAVE_SDL3
    g_pump_inst = &inst;
#endif
    GUARDED_PUMP("window", pump_window);
    GUARDED_PUMP("webgpu", pump_webgpu);
    const long long p_pump = now_ns();
    // The engine's rAF turn and any deferred callbacks run here.
    const int ran = weblox_deferred_pump(&inst);
    if (!g_no_audio) GUARDED_PUMP("audio", pump_audio);
    const long long p_engine = now_ns();
#ifdef WEBLOX_USE_HTTP
    GUARDED_PUMP("http", pump_http);
#endif
    GUARDED_PUMP("webtransport", pump_wt);
    if (capture_path && *capture_path && capture_every > 0 && turns > 0 &&
        turns % capture_every == 0) {
      char cap[1024];
      int n = snprintf(cap, sizeof cap, "%s-%d.ppm", capture_path, turns);
      if (n > 0 && (size_t)n < sizeof cap) gl_capture_ppm(cap);
    }
    const long long p_host = now_ns();
    // window_sdl.c sets SDL_GL_SetSwapInterval(1), so this can block on the
    // display.  Measuring it apart from the engine turn is what makes the
    // engine number comparable between two builds.
    weblox_window_present();
    webgpu_cover_tick();
    const long long p_present = now_ns();
    {
      /* [spike]: a loop turn over 150 ms, split into where the time went and
       * how much of it Dawn spent compiling shaders/pipelines (the usual
       * first-time-a-material-is-drawn hitch).  At most one line per second;
       * the default [stall] trace is still behind WC_STALL_LOG. */
      unsigned long long create_ns = 0;
      unsigned shaders = 0, pipelines = 0;
      webgpu_take_create_stats(&create_ns, &shaders, &pipelines);
      static long long last_spike;
      const long long turn = p_present - p_start;
      if (turn > 150000000LL && first_frame_ns && p_present - last_spike > 1000000000LL) {
        last_spike = p_present;
        fprintf(stderr,
                "[spike] %lld ms: pumps %lld, engine %lld, host %lld, present %lld"
                " | gpu compile %llu ms (%u shaders, %u pipelines)\n",
                turn / 1000000, (p_pump - p_start) / 1000000,
                (p_engine - p_pump) / 1000000, (p_host - p_engine) / 1000000,
                (p_present - p_host) / 1000000, create_ns / 1000000ull,
                shaders, pipelines);
      }
    }
    if (stall_log && p_present - p_start > 250000000LL)
      fprintf(stderr,
              "[stall] turn=%d total_ms=%lld pump_ms=%lld engine_ms=%lld "
              "host_ms=%lld present_ms=%lld presents=%llu\n",
              turns, (p_present - p_start) / 1000000,
              (p_pump - p_start) / 1000000,
              (p_engine - p_pump) / 1000000, (p_host - p_engine) / 1000000,
              (p_present - p_host) / 1000000,
              (unsigned long long)webgpu_presents());
    ++gap_turns;
    {
      const long long turn_ns = p_present - p_start;
      if (turn_ns > gap_max_turn_ns) {
        gap_max_turn_ns = turn_ns;
        gap_max_pump_ns = p_pump - p_start;
        gap_max_engine_ns = p_engine - p_pump;
        gap_max_host_ns = p_host - p_engine;
        gap_max_present_ns = p_present - p_host;
      }
    }
    {
      const u64 presents_now = webgpu_presents();
      if (presents_now != presents_seen) {
        weblox_wt_dgram_stats dg;
        weblox_wt_get_dgram_stats(&dg);
        unsigned long parks_now = gap_parks_base;
        unsigned long blocks_now = gap_blocks_base;
#ifdef WEBLOX_USE_HTTP
        weblox_http_stats(&parks_now, &blocks_now);
#endif
        /* The first present ends startup and the join handshake; it is not a
         * frame-to-frame stall and would otherwise dominate the maximum. */
        if (presents_seen != 0) {
          const long long gap = p_present - last_present_ns;
          if (gap > worst_gap_ns) worst_gap_ns = gap;
          if (gap > 250000000LL) ++stalls_over_250ms;
          health_note_frame(gap);
          {
            /* [freeze]: a frame that took over 250 ms to show (at most one
             * line per 2 s).  A long engine/host/present turn names its part;
             * otherwise the loop kept turning without a frame, and the counts
             * say why: the engine turn parked (deferred turns), or the main
             * thread blocked inside a wait running callbacks nested. */
            static long long last_freeze;
            static unsigned long long b_waits, b_block, b_nested, b_parks, b_def;
            unsigned long long waits, block, nested, parks, def;
            weblox_atomic_main_stats(&waits, &block, &nested, &parks);
            def = weblox_deferred_turns_deferred();
            if (gap > 250000000LL && p_present - last_freeze > 2000000000LL) {
              last_freeze = p_present;
              fprintf(stderr,
                      "[freeze] %lld ms without a frame at t=%llds: %lld loop turns,"
                      " longest %lld ms (engine %lld, host %lld, present %lld) |"
                      " turn parked %llux, main waits %llu (%llu ms blocked, %llu"
                      " nested callbacks), parks %llu | http parks %lu\n",
                      gap / 1000000, (p_present - t_loop) / 1000000000LL, gap_turns,
                      gap_max_turn_ns / 1000000, gap_max_engine_ns / 1000000,
                      gap_max_host_ns / 1000000, gap_max_present_ns / 1000000,
                      def - b_def, waits - b_waits, (block - b_block) / 1000000ull,
                      nested - b_nested, parks - b_parks,
                      parks_now - gap_parks_base);
            }
            b_waits = waits; b_block = block; b_nested = nested; b_parks = parks; b_def = def;
          }
          if (stall_log && gap > 250000000LL)
            fprintf(stderr,
                    "[gap] t=%lldms gap=%lldms turns=%lld max_turn=%lldms"
                    " (pump %lld engine %lld host %lld present %lld)"
                    " presents=%llu dgram_in=%llu dgram_bytes=%llu"
                    " parks=%lu blocks=%lu\n",
                    (p_present - t_loop) / 1000000, gap / 1000000, gap_turns,
                    gap_max_turn_ns / 1000000, gap_max_pump_ns / 1000000,
                    gap_max_engine_ns / 1000000, gap_max_host_ns / 1000000,
                    gap_max_present_ns / 1000000,
                    (unsigned long long)presents_now,
                    dg.datagrams_in - gap_dgram_base.datagrams_in,
                    dg.bytes_in - gap_dgram_base.bytes_in,
                    parks_now - gap_parks_base, blocks_now - gap_blocks_base);
        }
        last_present_ns = p_present;
        presents_seen = presents_now;
        gap_turns = 0;
        gap_max_turn_ns = gap_max_pump_ns = gap_max_engine_ns = 0;
        gap_max_host_ns = gap_max_present_ns = 0;
        gap_dgram_base = dg;
        gap_parks_base = parks_now;
        gap_blocks_base = blocks_now;
      }
    }
    if (!ran) {
      /* WebClient.js's MessageChannel loop yields to the browser between
       * turns.  Spinning this loop at CPU speed burns a core and competes
       * with the engine's worker threads; measured 15.5k turns/s with no
       * work run.  Sleep after the turn is measured so engine_us stays the
       * engine's own cost. */
      weblox_window_sleep_ms(1);
    }
    if (first_frame_ns == 0) first_frame_ns = p_present - t_root;
    if (sample_buf && turns >= warmup_turns && samples < sample_cap) {
      engine_us[samples] = (p_engine - p_pump) / 1000;
      host_us[samples] = (p_pump - p_start + p_host - p_engine) / 1000;
      present_us[samples] = (p_present - p_host) / 1000;
      ++samples;
    }
    ++turns;
    if (weblox_window_should_close()) break;
    // main() usually exits via the engine's "live runtime" wasm exception;
    // the browser keeps calling rAF after that, so do not stop the loop.
    if (root && weblox_root_done(root)) {
      weblox_root_free(root);
      root = NULL;
    }
  }
  if (!strcmp(weblox_status_state(), "left") || g_exit_code) {
    /* reason already set (left the game, GPU lost) */
  } else {
    weblox_status_set_exit(0, "window closed");
  }
  weblox_status_set_state("exiting");
  {
    weblox_status_numbers last;
    memset(&last, 0, sizeof last);
    weblox_status_write(&last);
  }
  weblox_game_tap_shutdown();
  printf("RUN_TURNS=%d\n", turns);
#ifdef WEBLOX_USE_HTTP
  {
    unsigned long parks = 0, blocks = 0;
    weblox_http_stats(&parks, &blocks);
    printf("FETCHSTATS parks=%lu blocks=%lu\n", parks, blocks);
  }
#endif
  {
    const long long loop_ns = now_ns() - t_loop;
    printf("BENCH ctors_ms=%lld prepare_ms=%lld first_frame_ms=%lld"
           " loop_ms=%lld frame_us=%lld turns=%d"
           " engine_us_median=%lld engine_us_p95=%lld"
           " present_us_median=%lld host_us_median=%lld samples=%d"
           " stall_ms=%lld stalls_over_250ms=%d presents=%llu\n",
           (t_ctors - t_ctors_begin) / 1000000,
           (t_prepare - t_ctors) / 1000000,
           first_frame_ns / 1000000,
           loop_ns / 1000000,
           turns > 0 ? loop_ns / (1000 * (long long)turns) : 0,
           turns,
           percentile_us(engine_us, samples, 50),
           percentile_us(engine_us, samples, 95),
           percentile_us(present_us, samples, 50),
           percentile_us(host_us, samples, 50),
           samples,
           worst_gap_ns / 1000000,
           stalls_over_250ms,
           (unsigned long long)presents_seen);
    free(sample_buf);
  }
  if (root) weblox_root_free(root);
  weblox_window_shutdown();
#endif

#ifdef WEBLOX_IMPORT_TRACE
  extern void weblox_import_trace_dump(void);
  weblox_import_trace_dump();
#endif
  // A kept worker still pumps its mailbox against the shared memory.  Freeing
  // it under that pump aborts (measured SIGABRT at 20 s); the OS reclaims the
  // host heap at exit, so only do the leak-checking free when no worker runs.
  if (weblox_threads_live() > 0) {
    fprintf(stderr, "[exit] %d worker thread(s) live; exit without free\n",
            weblox_threads_live());
    fflush(stderr);
    _Exit(g_exit_code);
  }
  fprintf(stderr, "[exit] freeing instance\n");
  wasm2c_WebClient_free(&inst);
  fprintf(stderr, "[exit] freeing memory\n");
  free_memory();
  fprintf(stderr, "[exit] done\n");
  // Worker threads and SDL's atexit handlers can keep the process alive after
  // the host is finished; bounded runs must always terminate.
  _Exit(g_exit_code);
}
