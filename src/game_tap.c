/* See game_tap.h.
 *
 * Writer: owns three string buffers (self identity, players JSON, UIs JSON),
 * a 16-double CFrame and a few scalars, all guarded by one mutex.
 *
 * Tap library: at init, dlopen rhyoblox_tap.{dll|so|dylib} from one of
 *   - $WEBLOX_GAME_TAP_LIB (explicit override)
 *   - next to the host executable
 *   - the process working directory
 * resolve rhyoblox_tap_init(const struct rhyoblox_tap_host_api*) and call it
 * with the setters. The ABI is the one documented in docs/GAME-TAP.md.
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
static void mu_init(weblox_mutex* m) {
  pthread_mutex_init(m, NULL);
}
static void mu_lock(weblox_mutex* m)    { pthread_mutex_lock(m); }
static void mu_unlock(weblox_mutex* m)  { pthread_mutex_unlock(m); }
static void mu_destroy(weblox_mutex* m) { pthread_mutex_destroy(m); }
#endif

#define WEBLOX_TAP_PLAYERS_MAX  (256 * 1024)
#define WEBLOX_TAP_UIS_MAX      (128 * 1024)
#define WEBLOX_TAP_NAME_MAX     128
#define WEBLOX_TAP_SOURCE_MAX   128
#define WEBLOX_TAP_ERROR_MAX    512
#define WEBLOX_TAP_WRITE_INTERVAL_NS 100000000LL   /* 10 Hz */
#define WEBLOX_TAP_STALE_NS          2000000000LL  /* 2 s */

typedef struct {
  weblox_mutex mu;
  int          initialised;
  char         path[1024];

  /* self */
  char    self_name[WEBLOX_TAP_NAME_MAX];
  long long self_user_id;
  double  self_health;
  double  self_cframe[16];
  int     self_cframe_set;
  long long self_cframe_ns;
  long long self_identity_ns;

  /* players */
  char* players_json;
  size_t players_len;
  long long players_ns;

  /* uis */
  char* uis_json;
  size_t uis_len;
  long long uis_ns;

  /* diagnostics */
  char source[WEBLOX_TAP_SOURCE_MAX];
  char error[WEBLOX_TAP_ERROR_MAX];
  long long tap_loaded_ns;

  /* writer pacing */
  long long last_write_ns;

  /* tap library handle (void* on every platform; cast on use). */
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
  if (len > cap) len = cap;  /* cap, don't fail — the reader will truncate */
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
  (void)out; (void)cap; return 0;  /* not needed; search next to cwd */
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
  if (!G.dlhandle) return;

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
    if (G.tap_shutdown) { G.tap_shutdown = NULL; }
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
  /* Derived from the status file: <status>.game.json */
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
  G.initialised = 1;
  G.self_user_id = -1;
  G.self_health = -1.0;

  const char* p = resolved_path();
  if (p) {
    set_str(G.path, sizeof G.path, p);
    fprintf(stderr, "[game-tap] sidecar: %s\n", G.path);
  }

  load_tap_library();
  if (G.dlhandle) G.tap_loaded_ns = 1;  /* non-zero flag; real ts on first tick */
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

void weblox_game_tap_set_self_cframe(const double matrix[16]) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  if (matrix) {
    memcpy(G.self_cframe, matrix, sizeof G.self_cframe);
    G.self_cframe_set = 1;
    G.self_cframe_ns = 1;  /* marked fresh; writer stamps the real time */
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
  G.self_identity_ns = 1;
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_players_json(const char* json, size_t len) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  if (replace_bytes(&G.players_json, &G.players_len, json, len,
                    WEBLOX_TAP_PLAYERS_MAX)) {
    G.players_ns = 1;
  }
  mu_unlock(&G.mu);
}

void weblox_game_tap_set_uis_json(const char* json, size_t len) {
  if (!G.initialised) return;
  mu_lock(&G.mu);
  if (replace_bytes(&G.uis_json, &G.uis_len, json, len,
                    WEBLOX_TAP_UIS_MAX)) {
    G.uis_ns = 1;
  }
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

/* Diagnostics: silent on the happy path once a first write succeeds, and
 * logs the first failure of each kind so the log says exactly what broke. */
static int g_logged_ok = 0;
static int g_logged_fopen = 0;
static int g_logged_fflush = 0;
static int g_logged_rename = 0;

static void write_sidecar(long long now_ns) {
  if (!G.path[0]) return;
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

  /* tap diagnostics header */
  fputs(",\"tap\":{\"loaded\":", f);
  fputs(G.dlhandle ? "true" : "false", f);
  fputs(",\"source\":", f);
  put_json_string(f, G.source[0] ? G.source : (G.dlhandle ? "unknown" : "none"));
  fputs(",\"error\":", f);
  put_json_string(f, G.error);
  fputs("}", f);

  /* self */
  fputs(",\"self\":{", f);
  fputs("\"name\":", f);
  put_json_string(f, G.self_name);
  fprintf(f, ",\"user_id\":%lld", G.self_user_id);
  fprintf(f, ",\"health\":%.2f", G.self_health);
  fputs(",\"cframe\":", f);
  if (G.self_cframe_set) {
    fputc('[', f);
    for (int i = 0; i < 16; ++i) {
      if (i) fputc(',', f);
      fprintf(f, "%.4f", G.self_cframe[i]);
    }
    fputc(']', f);
  } else {
    fputs("null", f);
  }
  const long long idle_identity = now_ns - G.self_identity_ns;
  const long long idle_cframe   = now_ns - G.self_cframe_ns;
  fprintf(f, ",\"stale\":%s",
          (G.self_identity_ns && idle_identity > WEBLOX_TAP_STALE_NS) ||
                  (G.self_cframe_ns && idle_cframe > WEBLOX_TAP_STALE_NS)
              ? "true" : "false");
  fputc('}', f);

  /* players */
  fputs(",\"players\":", f);
  if (G.players_json && G.players_len) {
    fwrite(G.players_json, 1, G.players_len, f);
  } else {
    fputs("[]", f);
  }

  /* uis */
  fputs(",\"uis\":", f);
  if (G.uis_json && G.uis_len) {
    fwrite(G.uis_json, 1, G.uis_len, f);
  } else {
    fputs("[]", f);
  }

  fputs("}\n", f);
  const int ok = fflush(f) == 0;
  fclose(f);
  if (!ok) {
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
  static int logged_entered = 0;
  static int logged_skipped_init = 0;
  static int logged_skipped_path = 0;
  static int logged_skipped_time = 0;
  static int logged_writing = 0;
  if (!logged_entered) {
    fprintf(stderr,
            "[game-tap] tick: first entry now_ns=%lld initialised=%d path_len=%zu\n",
            now_ns, G.initialised, strlen(G.path));
    logged_entered = 1;
  }
  if (!G.initialised) {
    if (!logged_skipped_init) {
      fprintf(stderr, "[game-tap] tick: skipped (initialised=0)\n");
      logged_skipped_init = 1;
    }
    return;
  }
  if (!G.path[0]) {
    if (!logged_skipped_path) {
      fprintf(stderr, "[game-tap] tick: skipped (path empty)\n");
      logged_skipped_path = 1;
    }
    return;
  }
  mu_lock(&G.mu);
  if (now_ns - G.last_write_ns < WEBLOX_TAP_WRITE_INTERVAL_NS) {
    if (!logged_skipped_time) {
      fprintf(stderr,
              "[game-tap] tick: skipped (too soon, delta=%lld ns, now=%lld last=%lld interval=%lld)\n",
              now_ns - G.last_write_ns, now_ns, G.last_write_ns,
              (long long)WEBLOX_TAP_WRITE_INTERVAL_NS);
      logged_skipped_time = 1;
    }
    mu_unlock(&G.mu);
    return;
  }
  if (!logged_writing) {
    fprintf(stderr, "[game-tap] tick: calling write_sidecar for the first time\n");
    logged_writing = 1;
  }
  /* promote flagged setters' freshness to the real timestamp */
  if (G.self_cframe_ns == 1)   G.self_cframe_ns = now_ns;
  if (G.self_identity_ns == 1) G.self_identity_ns = now_ns;
  if (G.players_ns == 1)       G.players_ns = now_ns;
  if (G.uis_ns == 1)           G.uis_ns = now_ns;
  G.last_write_ns = now_ns;
  write_sidecar(now_ns);
  mu_unlock(&G.mu);
}
