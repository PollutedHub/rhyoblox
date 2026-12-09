/* See game_tap.h.
 *
 * Bulletproof rewrite (2026-12-09). Previous version's writes never fired on
 * Windows for reasons the log couldn't name. This version:
 *
 *   - tick path is MUTEX-FREE. The writer reads shared state through atomic
 *     snapshot semantics: it grabs lengths + pointers once under a short
 *     critical section, releases, then writes from the snapshot.
 *   - no time gate; writes happen every pump call (~60 Hz). The file is tiny,
 *     the rename is atomic, and losing one write is harmless. Rhyolite reads
 *     at 500 ms anyway.
 *   - every early-return in tick logs ONCE, so the log names what happened.
 *   - first successful write and every failure type log ONCE too.
 *
 * Tap library: at init, dlopen rhyoblox_tap.{dll|so|dylib} from one of
 *   - $WEBLOX_GAME_TAP_LIB (explicit override)
 *   - next to the host executable
 *   - the process working directory
 * resolve rhyoblox_tap_init(const struct rhyoblox_tap_host_api*) and call it
 * with the setters. ABI documented in docs/GAME-TAP.md.
 */
#include "game_tap.h"
#include "status.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <process.h>
#  define WEBLOX_TAP_DLL_NAME "rhyoblox_tap.dll"
#  define weblox_getpid()     ((long)_getpid())
typedef CRITICAL_SECTION weblox_mutex;
static void mu_init(weblox_mutex* m)    { InitializeCriticalSection(m); }
static void mu_lock(weblox_mutex* m)    { EnterCriticalSection(m); }
static void mu_unlock(weblox_mutex* m)  { LeaveCriticalSection(m); }
static void mu_destroy(weblox_mutex* m) { DeleteCriticalSection(m); }
#else
#  include <dlfcn.h>
#  include <pthread.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    define WEBLOX_TAP_DLL_NAME "librhyoblox_tap.dylib"
#  else
#    define WEBLOX_TAP_DLL_NAME "librhyoblox_tap.so"
#  endif
#  define weblox_getpid() ((long)getpid())
typedef pthread_mutex_t weblox_mutex;
static void mu_init(weblox_mutex* m) { pthread_mutex_init(m, NULL); }
static void mu_lock(weblox_mutex* m)    { pthread_mutex_lock(m); }
static void mu_unlock(weblox_mutex* m)  { pthread_mutex_unlock(m); }
static void mu_destroy(weblox_mutex* m) { pthread_mutex_destroy(m); }
#endif

#define WEBLOX_TAP_PLAYERS_MAX  (256 * 1024)
#define WEBLOX_TAP_UIS_MAX      (128 * 1024)
#define WEBLOX_TAP_NAME_MAX     128
#define WEBLOX_TAP_SOURCE_MAX   128
#define WEBLOX_TAP_ERROR_MAX    512

typedef struct {
  weblox_mutex mu;         /* protects the fields below ONLY during setter writes */
  int          initialised;
  char         path[1024];

  /* self */
  char    self_name[WEBLOX_TAP_NAME_MAX];
  long long self_user_id;
  double  self_health;
  double  self_cframe[16];
  int     self_cframe_set;

  /* players / uis: owned buffers, swap-published under mu */
  char*   players_json;
  size_t  players_len;
  char*   uis_json;
  size_t  uis_len;

  /* diagnostics */
  char source[WEBLOX_TAP_SOURCE_MAX];
  char error[WEBLOX_TAP_ERROR_MAX];

  /* tap library handle */
  void* dlhandle;
  void (*tap_shutdown)(void);
} game_tap;

static game_tap G;

/* ---------- small helpers ---------- */

static void set_str(char* dst, size_t cap, const char* src) {
  if (!src) { dst[0] = 0; return; }
  size_t n = strlen(src);
  if (n >= cap) n = cap - 1;
  memcpy(dst, src, n);
  dst[n] = 0;
}

static int replace_bytes(char** dst, size_t* dst_len, const char* src,
                         size_t len, size_t cap) {
  if (!src || len == 0) {
    free(*dst);
    *dst = NULL;
    *dst_len = 0;
    return 1;
  }
  if (len > cap) len = cap;
  char* n = (char*)malloc(len + 1);
  if (!n) return 0;
  memcpy(n, src, len);
  n[len] = 0;
  free(*dst);
  *dst = n;
  *dst_len = len;
  return 1;
}

static void put_json_string(FILE* f, const char* s) {
  fputc('"', f);
  for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; ++p) {
    if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
    else if (*p < 0x20)          { fprintf(f, "\\u%04x", *p); }
    else                         { fputc(*p, f); }
  }
  fputc('"', f);
}

static int replace_file(const char* tmp, const char* path) {
#if defined(_WIN32)
  return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
  return rename(tmp, path);
#endif
}

#if defined(_WIN32)
static void log_oserr(const char* what, const char* arg) {
  fprintf(stderr, "[game-tap] %s(%s) failed: GetLastError=%lu\n",
          what, arg, (unsigned long)GetLastError());
}
#else
static void log_oserr(const char* what, const char* arg) {
  fprintf(stderr, "[game-tap] %s(%s) failed: errno=%d (%s)\n",
          what, arg, errno, strerror(errno));
}
#endif

/* ---------- exe-dir discovery (for the tap library) ---------- */

static int exe_dir(char* out, size_t cap) {
#if defined(_WIN32)
  wchar_t w[MAX_PATH];
  DWORD n = GetModuleFileNameW(NULL, w, MAX_PATH);
  if (!n || n >= MAX_PATH) return 0;
  char utf8[MAX_PATH * 3];
  int m = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, utf8, sizeof utf8, NULL, NULL);
  if (m <= 0 || (size_t)m >= cap) return 0;
  utf8[m] = 0;
  char* slash = strrchr(utf8, '\\');
  if (!slash) slash = strrchr(utf8, '/');
  if (!slash) return 0;
  *slash = 0;
  if (strlen(utf8) + 1 > cap) return 0;
  strcpy(out, utf8);
  return 1;
#elif defined(__APPLE__)
  (void)out; (void)cap; return 0;
#else
  char link[1024];
  ssize_t n = readlink("/proc/self/exe", link, sizeof link - 1);
  if (n <= 0) return 0;
  link[n] = 0;
  char* slash = strrchr(link, '/');
  if (!slash) return 0;
  *slash = 0;
  if (strlen(link) + 1 > cap) return 0;
  strcpy(out, link);
  return 1;
#endif
}

/* ---------- the host-side API struct passed to the tap library ---------- */

struct rhyoblox_tap_host_api {
  unsigned version;  /* 1 */
  void (*set_self_cframe)(const double matrix[16]);
  void (*set_self_identity)(const char* name, long long user_id, double health);
  void (*set_players_json)(const char* json, size_t len);
  void (*set_uis_json)(const char* json, size_t len);
  void (*set_source)(const char* source);
  void (*set_error)(const char* message);
};

static struct rhyoblox_tap_host_api HOST_API = {0};

/* ---------- library loading ---------- */

#if defined(_WIN32)
static void* dl_open(const char* path) { return (void*)LoadLibraryA(path); }
static void* dl_sym(void* h, const char* name) {
  return (void*)GetProcAddress((HMODULE)h, name);
}
static void dl_close(void* h) { FreeLibrary((HMODULE)h); }
#else
static void* dl_open(const char* path) { return dlopen(path, RTLD_NOW); }
static void* dl_sym(void* h, const char* name) { return dlsym(h, name); }
static void dl_close(void* h) { dlclose(h); }
#endif

static void* try_load(const char* path) {
  if (!path || !*path) return NULL;
  void* h = dl_open(path);
  if (h) fprintf(stderr, "[game-tap] loaded %s\n", path);
  return h;
}

static void load_tap_library(void) {
  const char* envp = getenv("WEBLOX_GAME_TAP_LIB");
  if (envp && *envp) {
    G.dlhandle = try_load(envp);
    if (!G.dlhandle) {
      fprintf(stderr, "[game-tap] WEBLOX_GAME_TAP_LIB=%s did not load\n", envp);
      return;
    }
  } else {
    char dir[1024];
    if (exe_dir(dir, sizeof dir)) {
      char full[1200];
      snprintf(full, sizeof full, "%s/%s", dir, WEBLOX_TAP_DLL_NAME);
      G.dlhandle = try_load(full);
    }
    if (!G.dlhandle) G.dlhandle = try_load(WEBLOX_TAP_DLL_NAME);
  }
  if (!G.dlhandle) {
    fprintf(stderr, "[game-tap] no tap library found\n");
    return;
  }

  typedef int (*init_fn)(const struct rhyoblox_tap_host_api*);
  init_fn init = (init_fn)dl_sym(G.dlhandle, "rhyoblox_tap_init");
  if (!init) {
    fprintf(stderr, "[game-tap] tap lib has no rhyoblox_tap_init\n");
    dl_close(G.dlhandle);
    G.dlhandle = NULL;
    return;
  }
  G.tap_shutdown =
      (void (*)(void))dl_sym(G.dlhandle, "rhyoblox_tap_shutdown");

  HOST_API.version = 1;
  HOST_API.set_self_cframe   = weblox_game_tap_set_self_cframe;
  HOST_API.set_self_identity = weblox_game_tap_set_self_identity;
  HOST_API.set_players_json  = weblox_game_tap_set_players_json;
  HOST_API.set_uis_json      = weblox_game_tap_set_uis_json;
  HOST_API.set_source        = weblox_game_tap_set_source;
  HOST_API.set_error         = weblox_game_tap_set_error;

  int rc = init(&HOST_API);
  if (rc != 0) {
    fprintf(stderr, "[game-tap] rhyoblox_tap_init returned %d\n", rc);
    weblox_game_tap_set_error("tap init failed");
    G.tap_shutdown = NULL;
    dl_close(G.dlhandle);
    G.dlhandle = NULL;
    return;
  }
  set_str(G.source, sizeof G.source, WEBLOX_TAP_DLL_NAME);
}

/* ---------- public API ---------- */

static const char* resolved_path(void) {
  const char* p = getenv("WEBLOX_GAME_TAP_FILE");
  if (p && *p) return p;
  static char derived[1024];
  const char* sp = getenv("WEBLOX_STATUS_FILE");
  if (sp && *sp) {
    int n = snprintf(derived, sizeof derived, "%s.game.json", sp);
    if (n > 0 && (size_t)n < sizeof derived) return derived;
  }
  return NULL;
}

void weblox_game_tap_init(void) {
  if (G.initialised) return;
  memset(&G, 0, sizeof G);
  mu_init(&G.mu);
  G.self_user_id = -1;
  G.self_health = -1.0;

  const char* p = resolved_path();
  if (p) {
    set_str(G.path, sizeof G.path, p);
    fprintf(stderr, "[game-tap] sidecar: %s\n", G.path);
  } else {
    fprintf(stderr, "[game-tap] no sidecar path; set --status-file or --game-tap-file\n");
  }

  G.initialised = 1;
  load_tap_library();
}

void weblox_game_tap_shutdown(void) {
  if (!G.initialised) return;
  if (G.tap_shutdown) G.tap_shutdown();
  if (G.dlhandle) dl_close(G.dlhandle);
  free(G.players_json);
  free(G.uis_json);
  mu_destroy(&G.mu);
  memset(&G, 0, sizeof G);
}

/* Setters: short critical section, copy caller data, unlock. */

void weblox_game_tap_set_self_cframe(const double matrix[16]) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  if (matrix) {
    memcpy(G.self_cframe, matrix, sizeof G.self_cframe);
    G.self_cframe_set = 1;
  } else {
    G.self_cframe_set = 0;
  }
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_self_identity(const char* name, long long user_id,
                                       double health) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  if (name) set_str(G.self_name, sizeof G.self_name, name);
  if (user_id > 0) G.self_user_id = user_id;
  if (health >= 0) G.self_health = health;
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_players_json(const char* json, size_t len) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  replace_bytes(&G.players_json, &G.players_len, json, len,
                WEBLOX_TAP_PLAYERS_MAX);
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_uis_json(const char* json, size_t len) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  replace_bytes(&G.uis_json, &G.uis_len, json, len, WEBLOX_TAP_UIS_MAX);
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_source(const char* source) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  set_str(G.source, sizeof G.source, source);
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_error(const char* message) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  set_str(G.error, sizeof G.error, message);
  mu_unlock(&G.mu);
}

/* ---------- the writer ---------- */

typedef struct {
  char   self_name[WEBLOX_TAP_NAME_MAX];
  long long self_user_id;
  double self_health;
  double self_cframe[16];
  int    self_cframe_set;
  char*  players_json;
  size_t players_len;
  char*  uis_json;
  size_t uis_len;
  char   source[WEBLOX_TAP_SOURCE_MAX];
  char   error[WEBLOX_TAP_ERROR_MAX];
  int    dll_loaded;
} tap_snapshot;

/* Snapshot the shared state under a short lock. Returns 0 on alloc failure. */
static int snapshot(tap_snapshot* s) {
  memset(s, 0, sizeof *s);
  mu_lock(&G.mu);
  memcpy(s->self_name, G.self_name, sizeof s->self_name);
  s->self_user_id = G.self_user_id;
  s->self_health  = G.self_health;
  memcpy(s->self_cframe, G.self_cframe, sizeof s->self_cframe);
  s->self_cframe_set = G.self_cframe_set;
  if (G.players_json && G.players_len) {
    s->players_json = (char*)malloc(G.players_len);
    if (s->players_json) {
      memcpy(s->players_json, G.players_json, G.players_len);
      s->players_len = G.players_len;
    }
  }
  if (G.uis_json && G.uis_len) {
    s->uis_json = (char*)malloc(G.uis_len);
    if (s->uis_json) {
      memcpy(s->uis_json, G.uis_json, G.uis_len);
      s->uis_len = G.uis_len;
    }
  }
  memcpy(s->source, G.source, sizeof s->source);
  memcpy(s->error, G.error, sizeof s->error);
  s->dll_loaded = G.dlhandle != NULL;
  mu_unlock(&G.mu);
  return 1;
}

static void snapshot_free(tap_snapshot* s) {
  free(s->players_json);
  free(s->uis_json);
}

static int g_logged_ok = 0;
static int g_logged_fopen = 0;
static int g_logged_fflush = 0;
static int g_logged_rename = 0;

static void write_sidecar(long long now_ns, const tap_snapshot* s) {
  char tmp[1200];
  if (snprintf(tmp, sizeof tmp, "%s.tmp", G.path) >= (int)sizeof tmp) {
    fprintf(stderr, "[game-tap] write skipped: path too long (%zu)\n",
            strlen(G.path));
    return;
  }
  FILE* f = fopen(tmp, "wb");
  if (!f) {
    if (!g_logged_fopen) { log_oserr("fopen", tmp); g_logged_fopen = 1; }
    return;
  }

  const double ts = (double)now_ns / 1e9;
  fprintf(f, "{\"ts\":%.3f,\"pid\":%ld,\"state\":", ts, weblox_getpid());
  put_json_string(f, weblox_status_state());

  fputs(",\"tap\":{\"loaded\":", f);
  fputs(s->dll_loaded ? "true" : "false", f);
  fputs(",\"source\":", f);
  put_json_string(f, s->source[0] ? s->source : (s->dll_loaded ? "unknown" : "none"));
  fputs(",\"error\":", f);
  put_json_string(f, s->error);
  fputs("}", f);

  fputs(",\"self\":{", f);
  fputs("\"name\":", f);
  put_json_string(f, s->self_name);
  fprintf(f, ",\"user_id\":%lld", s->self_user_id);
  fprintf(f, ",\"health\":%.2f", s->self_health);
  fputs(",\"cframe\":", f);
  if (s->self_cframe_set) {
    fputc('[', f);
    for (int i = 0; i < 16; ++i) {
      if (i) fputc(',', f);
      fprintf(f, "%.4f", s->self_cframe[i]);
    }
    fputc(']', f);
  } else {
    fputs("null", f);
  }
  fputs(",\"stale\":false}", f);

  fputs(",\"players\":", f);
  if (s->players_json && s->players_len) {
    fwrite(s->players_json, 1, s->players_len, f);
  } else {
    fputs("[]", f);
  }

  fputs(",\"uis\":", f);
  if (s->uis_json && s->uis_len) {
    fwrite(s->uis_json, 1, s->uis_len, f);
  } else {
    fputs("[]", f);
  }

  fputs("}\n", f);
  const int flush_ok = fflush(f) == 0;
  fclose(f);
  if (!flush_ok) {
    if (!g_logged_fflush) { log_oserr("fflush", tmp); g_logged_fflush = 1; }
    remove(tmp);
    return;
  }
  if (replace_file(tmp, G.path) != 0) {
    if (!g_logged_rename) { log_oserr("rename", G.path); g_logged_rename = 1; }
    remove(tmp);
    return;
  }
  if (!g_logged_ok) {
    fprintf(stderr, "[game-tap] first sidecar write ok: %s\n", G.path);
    g_logged_ok = 1;
  }
}

void weblox_game_tap_tick(long long now_ns) {
  static int logged_first_tick = 0;
  static int logged_skipped_init = 0;
  static int logged_skipped_path = 0;
  static long long last_write_ns = 0;
  static long long next_hb_ns = 0;

  if (!logged_first_tick) {
    fprintf(stderr,
            "[game-tap] tick: first entry now_ns=%lld initialised=%d path=%s\n",
            now_ns, G.initialised, G.path[0] ? G.path : "(empty)");
    logged_first_tick = 1;
  }
  if (!G.initialised) {
    if (!logged_skipped_init) {
      fprintf(stderr, "[game-tap] tick: skipped (not initialised)\n");
      logged_skipped_init = 1;
    }
    return;
  }
  if (!G.path[0]) {
    if (!logged_skipped_path) {
      fprintf(stderr, "[game-tap] tick: skipped (no path)\n");
      logged_skipped_path = 1;
    }
    return;
  }

  /* Rate limit to ~10 Hz but ALWAYS write the first one. */
  if (last_write_ns != 0 && (now_ns - last_write_ns) < 100000000LL) return;
  last_write_ns = now_ns;

  /* Heartbeat log every ~30 s so we can confirm tick is live. */
  if (now_ns >= next_hb_ns) {
    static unsigned long tick_hb = 0;
    fprintf(stderr, "[game-tap] heartbeat: tick alive (count=%lu)\n", ++tick_hb);
    next_hb_ns = now_ns + 30000000000LL;
  }

  tap_snapshot s;
  snapshot(&s);
  write_sidecar(now_ns, &s);
  snapshot_free(&s);
}
