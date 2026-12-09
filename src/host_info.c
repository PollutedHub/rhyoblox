/* Host identity, canvas and device queries, ported from
 * v3-wasm2c/impl/host_info.c.  Every signature comes from WC.h.
 *
 * Values mirror what WasmPlayer.js reports for a Linux desktop Chrome 140:
 * no touch, keyboard and mouse present, a 1280x720 canvas and dpr 1.0.  The
 * canvas/dpr/keyboard/mouse imports already live in window_sdl.c (they use the
 * SDL3 window when available); this file implements the remaining identity,
 * capability and crash imports that otherwise resolve to no-op stubs.
 */
#include "host.h"
#include "abort_debug.h"
#include "guest.h"
#include "gl.h"
#include "webgpu.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__ANDROID__)
/* bionic has backtrace() only from API 33; the unwinder works on every level */
#include <dlfcn.h>
#include <unwind.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <execinfo.h>
#endif

#if defined(WEBLOX_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

#define WEBLOX_CANVAS_W 1280
#define WEBLOX_CANVAS_H 720

static int cpu_count(void) {
  static int cached;
  if (cached) return cached;
  const char* override = getenv("WEBLOX_CPU_COUNT");
  if (override && *override) {
    long n = strtol(override, NULL, 10);
    cached = n > 0 ? (int)n : 1;
  } else {
#if defined(WEBLOX_HAVE_SDL3)
    cached = SDL_GetNumLogicalCPUCores();
    if (cached <= 0) cached = 1;
#else
    cached = 1;  // C11 has no portable processor-count query
#endif
    /* Memory saver: the engine starts one job-pool worker per reported core
     * (16 on a 16-thread PC), each with its own instance, stacks and buffers.
     * Fewer workers is less RAM; 4 (2 when headless) still keeps it smooth. */
    const char* lm = getenv("WEBLOX_LOW_MEMORY");
    const int level = (lm && *lm >= '1' && *lm <= '9') ? *lm - '0' : 0;
    const int cap = level >= 2 ? 2 : level == 1 ? 4 : 0;
    if (cap && cached > cap) {
      fprintf(stderr, "[host] memory saver: reporting %d cores (of %d)\n", cap, cached);
      cached = cap;
    }
  }
  return cached;
}

#if defined(WEBLOX_MOBILE)
/* Phones: what WasmPlayer.js reports in the phone's browser (Chrome on
 * Android: hostOS 4; Safari on iPhone: hostOS 3; mobile true).  The engine
 * picks the touch UI from these, the same as in the browser.  The
 * WEBLOX_ANDROID_* values are passed by either phone launcher. */
static const char* android_info_string(const char* key) {
  if (!strcmp(key, "hostOS") || !strcmp(key, "osName") ||
      !strcmp(key, "platform"))
#if defined(WEBLOX_IOS)
    return "iOS";
#else
    return "Android";
#endif
  if (!strcmp(key, "osVersion")) {
    const char* v = getenv("WEBLOX_ANDROID_RELEASE");
#if defined(WEBLOX_IOS)
    return v && *v ? v : "18.0";
#else
    return v && *v ? v : "14";
#endif
  }
  if (!strcmp(key, "deviceModel")) {
    const char* v = getenv("WEBLOX_ANDROID_MODEL");
    return v && *v ? v : "K";
  }
  if (!strcmp(key, "deviceType")) return "phone";
  if (!strcmp(key, "mobile") || !strcmp(key, "isMobile")) return "1";
  if (!strcmp(key, "architecture")) return "arm64";
  if (!strcmp(key, "gpuVendor")) return webgpu_adapter_vendor();
  if (!strcmp(key, "gpuRenderer")) return webgpu_adapter_renderer();
  if (!strcmp(key, "memoryMB")) {
    const char* v = getenv("WEBLOX_ANDROID_MEMORY_MB");
    return v && *v ? v : "4096";
  }
  return NULL;
}
#endif

static const char* info_string(const char* key) {
  if (!key) return "";
#if defined(WEBLOX_MOBILE)
  {
    const char* a = android_info_string(key);
    if (a) return a;
  }
#endif
  if (!strcmp(key, "hostOS") || !strcmp(key, "osName") ||
      !strcmp(key, "platform"))
    return "Linux";
  if (!strcmp(key, "osVersion")) return "";
  if (!strcmp(key, "deviceModel")) return "";
  if (!strcmp(key, "deviceType")) return "desktop";
  if (!strcmp(key, "browserName")) return "Chrome";
  if (!strcmp(key, "browserVersion")) return "140.0.0.0";
  /* WasmPlayer.js reads WEBGL_debug_renderer_info, so report the live driver
   * strings.  Hardcoding llvmpipe made the engine take its software path. */
  if (!strcmp(key, "gpuVendor")) return gl_vendor_string();
  if (!strcmp(key, "gpuRenderer")) return gl_renderer_string();
  if (!strcmp(key, "screenWidthDip") || !strcmp(key, "screenWidthPx"))
    return "1280";
  if (!strcmp(key, "screenHeightDip") || !strcmp(key, "screenHeightPx"))
    return "720";
  if (!strcmp(key, "dpi")) return "96";
  if (!strcmp(key, "mobile") || !strcmp(key, "isMobile")) return "0";
  if (!strcmp(key, "memoryMB")) return "2048";
  if (!strcmp(key, "cpuLogicalCount")) {
    static char buf[24];
    snprintf(buf, sizeof buf, "%d", cpu_count());
    return buf;
  }
  if (!strcmp(key, "architecture")) return "x86_64";
  if (!strcmp(key, "language")) return "en-us";
  return "";
}

static int info_int(const char* key) {
  if (!key) return 0;
#if defined(WEBLOX_MOBILE)
#if defined(WEBLOX_IOS)
  if (!strcmp(key, "hostOS") || !strcmp(key, "platform")) return 3; /* iOS */
#else
  if (!strcmp(key, "hostOS") || !strcmp(key, "platform")) return 4; /* Android */
#endif
  if (!strcmp(key, "mobile") || !strcmp(key, "isMobile")) return 1;
  if (!strcmp(key, "memoryMB")) return atoi(android_info_string(key));
#endif
  if (!strcmp(key, "hostOS") || !strcmp(key, "platform")) return 5; /* Linux */
  if (!strcmp(key, "mobile") || !strcmp(key, "isMobile")) return 0;
  if (!strcmp(key, "screenWidthDip") || !strcmp(key, "screenWidthPx"))
    return WEBLOX_CANVAS_W;
  if (!strcmp(key, "screenHeightDip") || !strcmp(key, "screenHeightPx"))
    return WEBLOX_CANVAS_H;
  if (!strcmp(key, "dpi")) return 96;
  if (!strcmp(key, "memoryMB")) return 2048;
  if (!strcmp(key, "cpuLogicalCount")) return cpu_count();
  return atoi(info_string(key));
}

u32 w2c_env_read_host_info_int(struct w2c_env* env, u32 key_ptr) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_read_host_info_int", (u64)(uintptr_t)env, (u64)key_ptr);
  (void)env;
  const char* key = guest_str(key_ptr);
  int value = info_int(key);
  fprintf(stderr, "[host] read_host_info_int(%s) = %d\n", key, value);
  return (u32)value;
}

void w2c_env_read_host_info_string(struct w2c_env* env, u32 key_ptr,
                                   u32 out_ptr, u32 capacity) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_read_host_info_string", (u64)(uintptr_t)env, (u64)key_ptr, (u64)out_ptr, (u64)capacity);
  (void)env;
  const char* key = guest_str(key_ptr);
  const char* value = info_string(key);
  if (!capacity) return;
  size_t n = strlen(value);
  if (n > (size_t)capacity - 1) n = (size_t)capacity - 1;
  unsigned char* out = guest_ptr(out_ptr, n + 1);
  if (!out) return;
  memcpy(out, value, n);
  out[n] = 0;
  fprintf(stderr, "[host] read_host_info_string(%s) = \"%s\"\n", key, value);
}

u32 w2c_env_get_hardware_concurrency(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_get_hardware_concurrency", (u64)(uintptr_t)env);
  (void)env;
  return (u32)cpu_count();
}

u32 w2c_env_emscripten_num_logical_cores(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_num_logical_cores", (u64)(uintptr_t)env);
  (void)env;
  return (u32)cpu_count();
}

u32 w2c_env_emscripten_get_heap_max(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_get_heap_max", (u64)(uintptr_t)env);
  (void)env;
  // 4 GiB does not fit in the u32 return type; callers use it as a bound.
  return 0xFFFFFFFFu;
}

/* The guest memory is reserved at its module maximum and never shrinks.
 * dlmalloc's own grow check overflows at 65536 pages and calls this on every
 * sbrk, so answering 1 for any address inside the reservation is required. */
u32 w2c_env_emscripten_resize_heap(struct w2c_env* env, u32 want) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_resize_heap", (u64)(uintptr_t)env, (u64)want);
  (void)env;
  int ok = (u64)want <= g_mem.size;
  if (!ok) fprintf(stderr, "[host] resize_heap(%u) denied\n", want);
  return ok ? 1u : 0u;
}

u32 w2c_env_is_mobile_browser(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_is_mobile_browser", (u64)(uintptr_t)env);
  (void)env;
#if defined(WEBLOX_MOBILE)
  return 1;
#else
  return 0;
#endif
}

u32 w2c_env_is_touch_mobile(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_is_touch_mobile", (u64)(uintptr_t)env);
  (void)env;
#if defined(WEBLOX_MOBILE)
  return 1;
#else
  return 0;
#endif
}

u32 w2c_env_is_touch_screen_device(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_is_touch_screen_device", (u64)(uintptr_t)env);
  (void)env;
  // navigator.maxTouchPoints > 0: SDL's equivalent is a registered touch
  // device.  A desktop with no touch screen reports 0, matching Chrome.
#if defined(WEBLOX_MOBILE)
  return 1;  /* a phone always has one, even before SDL has seen a finger */
#elif defined(WEBLOX_HAVE_SDL3)
  int count = 0;
  SDL_TouchID* ids = SDL_GetTouchDevices(&count);
  if (ids) SDL_free(ids);
  return count > 0 ? 1u : 0u;
#else
  return 0;
#endif
}

// WebClient.js install_pointer_source_tracking() starts at "mouse" and lets
// pointer events move lastPointerType; is_mouse_sourced_event() then answers
// false only for touch, and for pen according to penContactActive /
// penFiresTouchEvents.  SDL reports mouse, finger and pen events, so the same
// state is maintained from window_sdl.c instead of DOM listeners.
static int g_pointer_type = WEBLOX_POINTER_MOUSE;
static int g_pen_fires_touch = -1;  // JS null
static int g_pen_contact;           // JS penContactActive

void weblox_pointer_source_reset(void) {
  g_pointer_type = WEBLOX_POINTER_MOUSE;
  g_pen_fires_touch = -1;
  g_pen_contact = 0;
}

void weblox_pointer_source_mouse(void) {
  g_pointer_type = WEBLOX_POINTER_MOUSE;
}

void weblox_pointer_source_touch(void) {
  // The JS touchstart listener only records that a pen fired touch events;
  // the pointer event that precedes it sets lastPointerType = "touch".
  if (g_pointer_type == WEBLOX_POINTER_PEN) g_pen_fires_touch = 1;
  g_pointer_type = WEBLOX_POINTER_TOUCH;
}

void weblox_pointer_source_pen(int contact) {
  g_pointer_type = WEBLOX_POINTER_PEN;
  if (contact >= 0) g_pen_contact = contact != 0;
}

u32 w2c_env_is_mouse_sourced_event(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_is_mouse_sourced_event", (u64)(uintptr_t)env);
  (void)env;
  if (g_pointer_type == WEBLOX_POINTER_TOUCH) return 0;
  if (g_pointer_type != WEBLOX_POINTER_PEN) return 1;
  // A pen that is in contact but has not produced a touchstart yet is not a
  // mouse event; a touchstart after pen contact makes it one.
  if (g_pen_fires_touch < 0 && g_pen_contact) g_pen_fires_touch = 0;
  return g_pen_fires_touch == 0 ? 1u : 0u;
}

u32 w2c_env_js_web_client_page_visible(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_js_web_client_page_visible", (u64)(uintptr_t)env);
  (void)env;
  return 1;
}

u32 w2c_env_js_keyboard_layout_status(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_js_keyboard_layout_status", (u64)(uintptr_t)env);
  (void)env;
  return 1; /* layout ready, matching v2-wasmtime's input import */
}

void w2c_env_js_copy_keyboard_layout_key(struct w2c_env* env, u32 from,
                                         u32 to, u32 count) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_js_copy_keyboard_layout_key", (u64)(uintptr_t)env, (u64)from, (u64)to, (u64)count);
  (void)env;
  (void)from;
  (void)to;
  (void)count;
}

void w2c_env_js_request_keyboard_layout(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_js_request_keyboard_layout", (u64)(uintptr_t)env);
  (void)env;
  fprintf(stderr, "[host] keyboard layout request (US layout assumed)\n");
}

void w2c_env_install_pointer_source_tracking(struct w2c_env* env) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_install_pointer_source_tracking", (u64)(uintptr_t)env);
  (void)env;
  // The listeners live in the SDL event pump; installing the state is the
  // equivalent first step, and it re-runs on every loader install.
  weblox_pointer_source_reset();
}

void w2c_env_preallocate_emscripten_key_event_buffer(struct w2c_env* env,
                                                     u32 count) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_preallocate_emscripten_key_event_buffer", (u64)(uintptr_t)env, (u64)count);
  (void)env;
  (void)count;
}

void w2c_env_shift_canvas(struct w2c_env* env, f32 offset) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_shift_canvas", (u64)(uintptr_t)env, (u64)offset);
  (void)env;
  (void)offset;
}

// One crash line goes to both the console and a file.  A double-clicked exe
// closes its console as soon as the process dies, so the file is the only
// record left of the engine's report_crash strings.
void weblox_crash_log(const char* fmt, ...) {
  char msg[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  fputs(msg, stderr);
  fflush(stderr);

  const char* path = getenv("WC_CRASH_LOG");
  if (!path || !*path) path = "rhyoblox-crash.log";
  FILE* f = fopen(path, "a");
  if (!f) return;
  time_t now = time(NULL);
  struct tm* lt = localtime(&now);
  if (lt)
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ", lt->tm_year + 1900,
            lt->tm_mon + 1, lt->tm_mday, lt->tm_hour, lt->tm_min, lt->tm_sec);
  fputs(msg, f);
  fclose(f);
}

static void crash_attrs_log(void);

#if defined(__ANDROID__)
static _Unwind_Reason_Code android_bt_step(struct _Unwind_Context* ctx, void* arg) {
  struct bt { void* pc[64]; int n; }* st = arg;
  uintptr_t pc = _Unwind_GetIP(ctx);
  if (pc && st->n < 64) st->pc[st->n++] = (void*)pc;
  return st->n < 64 ? _URC_NO_REASON : _URC_END_OF_STACK;
}
#endif

void w2c_env_report_crash(struct w2c_env* env, u32 a, u32 b, u32 c, u32 d,
                          u32 e) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_report_crash", (u64)(uintptr_t)env, (u64)a, (u64)b, (u64)c, (u64)d, (u64)e);
  (void)env;
  (void)c;
  (void)e;
  weblox_crash_log("[host] crash: %s / %s / %s\n", guest_str(a), guest_str(b),
                   guest_str(d));
  crash_attrs_log();
#if defined(_WIN32)
  /* The panic is raised synchronously by the wasm2c engine, so its frames are
   * still live here.  The native chain is the only build-independent record; a
   * frame decoder tied to one engine's addresses is not. */
  {
    void* frames[64];
    USHORT n = RtlCaptureStackBackTrace(0, 64, frames, NULL);
    HMODULE base = GetModuleHandleA(NULL);
    for (USHORT i = 0; i < n; ++i) {
      uintptr_t addr = (uintptr_t)frames[i];
      weblox_crash_log("[bt] #%u %p rva=%#llx\n", (unsigned)i, frames[i],
                       base ? (unsigned long long)(addr - (uintptr_t)base)
                            : 0ULL);
    }
  }
#elif defined(__ANDROID__)
  {
    struct bt { void* pc[64]; int n; } st = {{0}, 0};
    _Unwind_Backtrace(android_bt_step, &st);
    for (int i = 0; i < st.n; ++i) {
      Dl_info di;
      if (dladdr(st.pc[i], &di) && di.dli_fname)
        weblox_crash_log("[bt] #%d %p %s+%#lx %s\n", i, st.pc[i], di.dli_fname,
                         (unsigned long)((char*)st.pc[i] - (char*)di.dli_fbase),
                         di.dli_sname ? di.dli_sname : "");
      else
        weblox_crash_log("[bt] #%d %p\n", i, st.pc[i]);
    }
  }
#elif defined(__linux__) || defined(__APPLE__)
  {
    void* frames[64];
    int n = backtrace(frames, 64);
    char** syms = backtrace_symbols(frames, n);
    for (int i = 0; i < n; ++i)
      weblox_crash_log("[bt] %s\n", syms ? syms[i] : "?");
    free(syms);
  }
#endif
}

/* WebClient.js keeps crash attributes in the `Ce` metadata object and
 * `clear_crash_attribute` deletes one key.  The host mirrors that with a small
 * in-memory table and also appends each attribute to the crash log, so a
 * native fault leaves the same context as a report_crash. */
#define CRASH_ATTR_MAX 8
#define CRASH_KEY_MAX 48
#define CRASH_VALUE_MAX 160

static struct {
  char key[CRASH_KEY_MAX];
  char value[CRASH_VALUE_MAX];
} g_crash_attrs[CRASH_ATTR_MAX];
static unsigned g_crash_attr_count;

static void crash_attrs_log(void) {
  for (unsigned i = 0; i < g_crash_attr_count; ++i)
    weblox_crash_log("[host] crash attribute %s=%s\n", g_crash_attrs[i].key,
                     g_crash_attrs[i].value);
}

void w2c_env_set_crash_attribute(struct w2c_env* env, u32 key_ptr,
                                 u32 value_ptr) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_set_crash_attribute", (u64)(uintptr_t)env, (u64)key_ptr, (u64)value_ptr);
  (void)env;
  const char* key = guest_str(key_ptr);
  const char* value = guest_str(value_ptr);
  if (!key || !*key) return;
  weblox_crash_log("[host] crash attribute %s=%s\n", key, value ? value : "");
  for (unsigned i = 0; i < g_crash_attr_count; ++i) {
    if (strcmp(g_crash_attrs[i].key, key) == 0) {
      snprintf(g_crash_attrs[i].value, CRASH_VALUE_MAX, "%s", value ? value : "");
      return;
    }
  }
  if (g_crash_attr_count == CRASH_ATTR_MAX) return;
  snprintf(g_crash_attrs[g_crash_attr_count].key, CRASH_KEY_MAX, "%s", key);
  snprintf(g_crash_attrs[g_crash_attr_count].value, CRASH_VALUE_MAX, "%s",
           value ? value : "");
  ++g_crash_attr_count;
}

void w2c_env_clear_crash_attribute(struct w2c_env* env, u32 key_ptr) {
  WEBLOX_IMPORT_TRACE_CALL(
      "w2c_env_clear_crash_attribute", (u64)(uintptr_t)env, (u64)key_ptr);
  (void)env;
  const char* key = guest_str(key_ptr);
  if (!key || !*key) return;
  for (unsigned i = 0; i < g_crash_attr_count; ++i) {
    if (strcmp(g_crash_attrs[i].key, key) != 0) continue;
    g_crash_attrs[i] = g_crash_attrs[g_crash_attr_count - 1];
    --g_crash_attr_count;
    return;
  }
}
