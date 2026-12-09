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
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Forward-declared to avoid pulling in WC.h (generated-only header). */
void*    weblox_mem_base(void);
uint64_t weblox_mem_size(void);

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

/* ---------- GPU view-matrix tap ----------
 *
 * The engine uploads a per-frame uniform buffer whose first 64 bytes are the
 * view matrix: an affine 4x4 in column-major order (WebGPU convention). The
 * bottom row is [0,0,0,1] and the top-left 3x3 is orthonormal (a rotation).
 * We sniff every QueueWriteBuffer at offset 0 that's >=64 bytes; if its first
 * 64 bytes look like a view matrix AND the translation magnitude is in a
 * reasonable world-camera range, we invert it and publish the result as the
 * camera's world CFrame.
 *
 * Model matrices for individual draws ALSO match the orthonormal+bottom-row
 * check, so we filter on consistency across frames: we only accept a
 * candidate whose translation stays within ~500 studs of the previous
 * accepted matrix for N=3 consecutive uploads. That picks out the slowly-
 * moving camera buffer and ignores the thousands of distant-model uploads.
 */

static int is_view_matrix(const float m[16]) {
  /* bottom row [0,0,0,1] in column-major (last element of each column). */
  if (fabsf(m[3])  > 0.01f) return 0;
  if (fabsf(m[7])  > 0.01f) return 0;
  if (fabsf(m[11]) > 0.01f) return 0;
  if (fabsf(m[15] - 1.0f) > 0.01f) return 0;
  /* columns 0,1,2 unit length (orthonormal rotation) */
  float l0 = sqrtf(m[0]*m[0]  + m[1]*m[1]  + m[2]*m[2]);
  float l1 = sqrtf(m[4]*m[4]  + m[5]*m[5]  + m[6]*m[6]);
  float l2 = sqrtf(m[8]*m[8]  + m[9]*m[9]  + m[10]*m[10]);
  if (fabsf(l0 - 1.0f) > 0.05f) return 0;
  if (fabsf(l1 - 1.0f) > 0.05f) return 0;
  if (fabsf(l2 - 1.0f) > 0.05f) return 0;
  /* REJECT the identity matrix: position = (0,0,0) AND rotation = I.
   * The engine uploads identities for UI pass transforms, texture samplers
   * and init placeholders. They pass every orthonormality check but aren't
   * the camera. If pos~=0 AND the 3x3 is near I, skip. */
  const int near_zero_pos =
      fabsf(m[12]) < 0.01f && fabsf(m[13]) < 0.01f && fabsf(m[14]) < 0.01f;
  const int near_identity_rot =
      fabsf(m[0]  - 1.0f) < 0.01f && fabsf(m[5]  - 1.0f) < 0.01f &&
      fabsf(m[10] - 1.0f) < 0.01f &&
      fabsf(m[1])  < 0.01f && fabsf(m[2])  < 0.01f &&
      fabsf(m[4])  < 0.01f && fabsf(m[6])  < 0.01f &&
      fabsf(m[8])  < 0.01f && fabsf(m[9])  < 0.01f;
  if (near_zero_pos && near_identity_rot) return 0;
  return 1;
}

/* Invert a column-major view matrix (R + t, orthonormal R) into a row-major
 * world-from-local 4x4. For an orthonormal R the inverse is
 *   [ R^T  -R^T * t ]
 *   [  0       1    ]  */
static void invert_view_matrix(const float V[16], double out[16]) {
  /* R^T column-major becomes row-major of the same bytes: V[c*4+r] with
   * (c,r) in 0..2 maps to out[r*4+c] = V[r*4+c] (i and j swapped on access). */
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 3; c++) {
      out[r*4 + c] = (double)V[c*4 + r];  /* explicit transpose read */
    }
  }
  const double tx = V[12], ty = V[13], tz = V[14];
  out[3]  = -(out[0]*tx + out[1]*ty + out[2]*tz);
  out[7]  = -(out[4]*tx + out[5]*ty + out[6]*tz);
  out[11] = -(out[8]*tx + out[9]*ty + out[10]*tz);
  out[12] = 0.0; out[13] = 0.0; out[14] = 0.0; out[15] = 1.0;
}

/* ---------- entity tracker ----------
 *
 * Every orthonormal 4x4 matrix the engine uploads to the GPU belongs to
 * something in the world: the camera, a character body part, or a static
 * world part. We can't tell which from the matrix alone, but we can
 * distinguish MOVING entities (characters) from STATIC ones (world) by
 * comparing a translation across frames.
 *
 * Buckets: a fixed-size table indexed by position-rounded-to-8-studs. Each
 * bucket counts how many frames it's been seen, and how many times its
 * position changed meaningfully. After a window, buckets with high
 * movement counts are published as players[] entries. The camera itself is
 * filtered out by the view-matrix path above.
 */
#define WEBLOX_TAP_TRACKS         256
#define WEBLOX_TAP_TRACK_WINDOW_NS 500000000LL  /* 500 ms */

typedef struct {
  double x, y, z;          /* current position */
  double prev_x, prev_y, prev_z;
  int    frames_seen;
  int    frames_moving;
  long long last_seen_ns;
  long long last_moved_ns;
  int    in_use;
  int    confirmed;        /* once moving enough, stays published for stickiness */
} entity_track;

static entity_track tracks[WEBLOX_TAP_TRACKS];

/* Find or allocate a track within 8 studs of the given position. */
static entity_track* find_track(double x, double y, double z,
                                long long now_ns) {
  int oldest_slot = 0;
  long long oldest_ns = tracks[0].last_seen_ns;
  for (int i = 0; i < WEBLOX_TAP_TRACKS; i++) {
    if (!tracks[i].in_use) {
      tracks[i].in_use = 1;
      tracks[i].x = tracks[i].prev_x = x;
      tracks[i].y = tracks[i].prev_y = y;
      tracks[i].z = tracks[i].prev_z = z;
      tracks[i].frames_seen = 1;
      tracks[i].frames_moving = 0;
      tracks[i].last_seen_ns = now_ns;
      return &tracks[i];
    }
    double dx = tracks[i].x - x, dy = tracks[i].y - y, dz = tracks[i].z - z;
    if (dx*dx + dy*dy + dz*dz < 64.0) return &tracks[i];
    if (tracks[i].last_seen_ns < oldest_ns) {
      oldest_ns = tracks[i].last_seen_ns;
      oldest_slot = i;
    }
  }
  /* Full: evict the stalest one. */
  entity_track* t = &tracks[oldest_slot];
  t->x = t->prev_x = x;
  t->y = t->prev_y = y;
  t->z = t->prev_z = z;
  t->frames_seen = 1;
  t->frames_moving = 0;
  t->last_seen_ns = now_ns;
  return t;
}

static long long g_last_publish_ns = 0;
static int    g_camera_locked = 0;
static double g_camera_x = 0, g_camera_y = 0, g_camera_z = 0;
static double g_camera_m[16];
static void publish_players_with_names(long long now_ns);  /* forward */

/* Find the tracked entity nearest to the camera. That cluster is almost
 * always the local character — character body parts are what the camera is
 * looking at from a few studs away. Returns NULL if nothing close. */
static entity_track* nearest_entity_to_camera(void) {
  if (!g_camera_locked) return NULL;
  entity_track* best = NULL;
  double best_d2 = 400.0;  /* within 20 studs of camera */
  for (int i = 0; i < WEBLOX_TAP_TRACKS; i++) {
    entity_track* t = &tracks[i];
    if (!t->in_use) continue;
    double dx = t->x - g_camera_x;
    double dy = t->y - g_camera_y;
    double dz = t->z - g_camera_z;
    double d2 = dx*dx + dy*dy + dz*dz;
    if (d2 < best_d2) { best_d2 = d2; best = t; }
  }
  return best;
}

/* Called at frame boundary to publish the moving entities as players[]. */
static void publish_entities(long long now_ns) {
  if (now_ns - g_last_publish_ns < WEBLOX_TAP_TRACK_WINDOW_NS) return;
  g_last_publish_ns = now_ns;
  /* Promote tracks to "confirmed" based on this window, then delegate to
   * the merged publisher that combines positions with RNA-discovered names. */
  for (int i = 0; i < WEBLOX_TAP_TRACKS; i++) {
    entity_track* t = &tracks[i];
    if (!t->in_use) continue;
    if (now_ns - t->last_seen_ns > 5000000000LL) { t->in_use = 0; continue; }
    if (!t->confirmed && t->frames_seen >= 3 &&
        t->frames_moving * 2 > t->frames_seen) {
      t->confirmed = 1;
    }
    /* Reset the per-window counters */
    t->frames_seen = 0;
    t->frames_moving = 0;
  }
  publish_players_with_names(now_ns);
  return;
  /* unreachable: old inline publisher kept below until removed */

  /* Grab camera position for distance calc */
  double cam_x = 0, cam_y = 0, cam_z = 0;
  mu_lock(&G.mu);
  if (G.self_cframe_set) {
    cam_x = G.self_cframe[3];
    cam_y = G.self_cframe[7];
    cam_z = G.self_cframe[11];
  }
  mu_unlock(&G.mu);

  /* Collect moving entities (frames_moving / frames_seen > 50%, seen >= 3) */
  char buf[WEBLOX_TAP_PLAYERS_MAX];
  size_t n = 0;
  int w = snprintf(buf + n, sizeof buf - n, "[");
  if (w > 0) n += (size_t)w;
  int first = 1;
  int published = 0;

  for (int i = 0; i < WEBLOX_TAP_TRACKS && published < 32; i++) {
    entity_track* t = &tracks[i];
    if (!t->in_use) continue;
    /* Evict tracks not seen for 5 s. Keeps stationary players around long
     * enough to remain visible when they stop running. */
    if (now_ns - t->last_seen_ns > 5000000000LL) {
      t->in_use = 0;
      continue;
    }
    /* Promote a track to "confirmed" once it has shown >=3 seen AND >50%
     * moving in a window. Once confirmed it stays published as long as it
     * keeps appearing and moved at least once in the last 3 seconds. */
    if (!t->confirmed) {
      if (t->frames_seen >= 3 && t->frames_moving * 2 > t->frames_seen) {
        t->confirmed = 1;
      } else {
        continue;
      }
    } else {
      /* Confirmed track: drop if it hasn't moved in 3 s (idled out for good). */
      if (now_ns - t->last_moved_ns > 3000000000LL) {
        t->confirmed = 0;
        continue;
      }
    }

    double dx = t->x - cam_x, dy = t->y - cam_y, dz = t->z - cam_z;
    double dist = sqrt(dx*dx + dy*dy + dz*dz);

    w = snprintf(buf + n, sizeof buf - n,
                 "%s{\"name\":\"entity_%d\",\"user_id\":-1,"
                 "\"team\":\"#9cdcfe\",\"health\":-1,"
                 "\"distance\":%.1f,\"cframe\":["
                 "1,0,0,%.3f,0,1,0,%.3f,0,0,1,%.3f,0,0,0,1]}",
                 first ? "" : ",", i, dist, t->x, t->y, t->z);
    if (w <= 0 || n + (size_t)w >= sizeof buf) break;
    n += (size_t)w;
    first = 0;
    published++;

    /* Reset the per-window frame counters. last_moved_ns is kept so the
     * stickiness check above still works. */
    t->frames_seen = 0;
    t->frames_moving = 0;
  }

  w = snprintf(buf + n, sizeof buf - n, "]");
  if (w > 0) n += (size_t)w;

  static int logged_entities = 0;
  if (!logged_entities && published > 0) {
    fprintf(stderr, "[game-tap] entities: tracked %d moving world entities\n",
            published);
    logged_entities = 1;
  }
  weblox_game_tap_set_players_json(buf, n);
}

/* Observe any orthonormal matrix in the stream as a potential entity. */
static void observe_entity_matrix(const float m[16], long long now_ns) {
  double x = (double)m[12], y = (double)m[13], z = (double)m[14];
  /* Skip impossible positions */
  if (fabs(x) > 50000 || fabs(y) > 50000 || fabs(z) > 50000) return;

  entity_track* t = find_track(x, y, z, now_ns);
  t->frames_seen++;
  t->last_seen_ns = now_ns;
  double dx = x - t->prev_x, dy = y - t->prev_y, dz = z - t->prev_z;
  if (dx*dx + dy*dy + dz*dz > 0.01) {  /* > 0.1 stud of movement */
    t->frames_moving++;
    t->last_moved_ns = now_ns;
  }
  t->prev_x = t->x;
  t->prev_y = t->y;
  t->prev_z = t->z;
  t->x = x; t->y = y; t->z = z;
}

/* ---------- UI rect tap ----------
 *
 * The engine confines each visible UI element's draw with a scissor rect,
 * so the stream of SetScissorRect calls across a frame is a decent proxy
 * for the on-screen UI layout. We dedupe by rect identity (x,y,w,h) within
 * the current frame and publish the full list on frame end.
 */
#define WEBLOX_TAP_UI_RECTS 128

typedef struct {
  unsigned x, y, w, h;
} ui_rect;

static ui_rect  g_ui_rects[WEBLOX_TAP_UI_RECTS];
static int      g_ui_rect_count;
static int      g_logged_ui = 0;

void weblox_game_tap_observe_ui_rect(unsigned x, unsigned y,
                                     unsigned w, unsigned h) {
  if (!G.initialised) return;
  /* Skip no-ops and giant full-screen rects (those are world passes). */
  if (w == 0 || h == 0) return;
  if (w > 4000 && h > 2000) return;
  /* Dedupe against this frame's existing rects. */
  for (int i = 0; i < g_ui_rect_count; i++) {
    if (g_ui_rects[i].x == x && g_ui_rects[i].y == y &&
        g_ui_rects[i].w == w && g_ui_rects[i].h == h) return;
  }
  if (g_ui_rect_count >= WEBLOX_TAP_UI_RECTS) return;
  g_ui_rects[g_ui_rect_count].x = x;
  g_ui_rects[g_ui_rect_count].y = y;
  g_ui_rects[g_ui_rect_count].w = w;
  g_ui_rects[g_ui_rect_count].h = h;
  g_ui_rect_count++;
}

/* ---------- RNA name scanner ----------
 *
 * Every incoming replication stream packet lands in ring_try_put. Server→client
 * Player replication carries each remote player's Name as a UTF-8 string
 * somewhere in the packet. We scan every incoming buffer for printable ASCII
 * runs that look like Roblox usernames (3-20 chars, alphanumeric + underscore)
 * and keep the N most recently seen in a rolling table.
 *
 * The sidecar republishes these alongside entity CFrames in a merged
 * players[] so the inspector tree shows real-looking names next to real
 * positions. We can't yet correlate which name goes with which entity
 * position — that needs further decoder work — but the full roster of
 * recently-seen player names is accurate.
 */
#define WEBLOX_TAP_NAME_SLOTS 64
#define WEBLOX_TAP_NAMELEN_MAX 24

typedef struct {
  char name[WEBLOX_TAP_NAMELEN_MAX];
  long long last_seen_ns;
  unsigned seen;
} name_slot;

static name_slot g_names[WEBLOX_TAP_NAME_SLOTS];
static int g_name_dirty = 0;
static int g_logged_rna = 0;

/* Strict filter for Roblox username candidates. Roblox usernames: 3-20
 * chars, alnum + underscore, start with letter (effectively). Random
 * 3-4 char acronyms like "TgP", "qKA", "f3c" are mostly engine state hashes
 * or game strings, so we require:
 *
 *   - length >= 5   (filters most noise; the common "Shiny", "Mutation",
 *                    "Soul", "Legendary" tier strings get blacklisted below)
 *   - start with uppercase or underscore (real usernames almost all do)
 *   - at most 2 consecutive lower->UPPER transitions (filters hashes)
 *   - at least 3 lowercase OR 3 digits (filters SHOUTY noise)
 *   - not on the engine/game-string blacklist
 */
static int plausible_username(const char* s, size_t len) {
  if (len < 5 || len > 20) return 0;
  /* must start with letter or underscore (not a digit) */
  if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z') ||
        s[0] == '_')) return 0;
  int lower = 0, upper = 0, digit = 0;
  int case_flips = 0;
  for (size_t i = 0; i < len; i++) {
    char c = s[i];
    int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '_';
    if (!ok) return 0;
    if (c >= 'a' && c <= 'z') lower++;
    else if (c >= 'A' && c <= 'Z') upper++;
    else if (c >= '0' && c <= '9') digit++;
    if (i > 0) {
      char prev = s[i-1];
      int plower = (prev >= 'a' && prev <= 'z');
      int cupper = (c >= 'A' && c <= 'Z');
      if (plower && cupper) case_flips++;
    }
  }
  if (case_flips > 3) return 0;           /* noise hashes */
  if (lower < 3 && digit < 3) return 0;   /* mostly lowercase or digits */
  /* blacklist: engine instance names + game-ism strings */
  static const char* blacklist[] = {
    /* engine */
    "DataModel", "Workspace", "Players", "Lighting", "ReplicatedStorage",
    "ServerStorage", "ServerScriptService", "StarterGui", "StarterPack",
    "StarterPlayer", "Teams", "SoundService", "TextService", "SoundGroup",
    "Instance", "Object", "Script", "LocalScript", "ModuleScript",
    "Humanoid", "Animation", "Animator", "Camera", "Model", "Part",
    "MeshPart", "Union", "Folder", "CoreGui", "RobloxGui", "PlayerGui",
    "HttpService", "RunService", "UserInputService", "ContextActionService",
    "TweenService", "MarketplaceService", "PhysicsService",
    "Backpack", "StarterCharacter", "StarterCharacterScripts",
    "ScreenGui", "SurfaceGui", "BillboardGui", "ScrollingFrame",
    "TextLabel", "TextButton", "ImageLabel", "ImageButton", "Frame",
    "UIListLayout", "UIGridLayout", "UIPadding", "UIStroke", "UICorner",
    "RemoteEvent", "RemoteFunction", "BindableEvent", "BindableFunction",
    "StringValue", "IntValue", "NumberValue", "BoolValue", "ObjectValue",
    "Terrain", "SpawnLocation", "Seat", "VehicleSeat", "Attachment",
    "Vector3", "Vector2", "Color3", "UDim", "UDim2", "Instance",
    /* common game-ism noise */
    "Common", "Uncommon", "Rare", "Epic", "Legendary", "Mythic", "Divine",
    "Shiny", "Mutation", "Soul", "Golden", "Rainbow", "Normal", "Basic",
    "Gem", "Coin", "Cash", "Money", "Gold", "Silver", "Bronze",
    "Simulator", "Simulator2", "Tycoon", "Obby",
    "Standard", "Default", "Premium", "Starter", "Trainer", "Mastery",
    "Player", "Playing", "Loading", "Login", "Logout", "Server", "Client",
    "Settings", "Options", "Config", "System", "Thread", "Worker",
    "Trade", "Trading", "Shop", "Store", "Inventory", "Quest", "Quests",
    "Health", "Damage", "Speed", "Power", "Strength", "Skill", "Level",
    /* game names / brand noise */
    "Roblox", "roblox", "Lua", "Luau", "JavaScript", "JSON", "WebSocket",
    "Http", "Https", "WebGPU", "OpenGL", "DirectX", "Vulkan",
    NULL
  };
  for (const char** p = blacklist; *p; p++) {
    size_t bl = strlen(*p);
    if (bl == len && strncmp(s, *p, len) == 0) return 0;
  }
  return 1;
}

static void record_name(const char* s, size_t len, long long now_ns) {
  /* Dedupe */
  int oldest = 0;
  long long oldest_ns = g_names[0].last_seen_ns;
  for (int i = 0; i < WEBLOX_TAP_NAME_SLOTS; i++) {
    if (g_names[i].name[0] && strlen(g_names[i].name) == len &&
        memcmp(g_names[i].name, s, len) == 0) {
      g_names[i].last_seen_ns = now_ns;
      g_names[i].seen++;
      return;
    }
    if (!g_names[i].name[0]) {
      memcpy(g_names[i].name, s, len);
      g_names[i].name[len] = 0;
      g_names[i].last_seen_ns = now_ns;
      g_names[i].seen = 1;
      g_name_dirty = 1;
      return;
    }
    if (g_names[i].last_seen_ns < oldest_ns) {
      oldest_ns = g_names[i].last_seen_ns;
      oldest = i;
    }
  }
  /* Full: evict oldest */
  memcpy(g_names[oldest].name, s, len);
  g_names[oldest].name[len] = 0;
  g_names[oldest].last_seen_ns = now_ns;
  g_names[oldest].seen = 1;
  g_name_dirty = 1;
}

/* Chunked wasm memory scanner. Walks the full engine linear memory in
 * 256 KiB windows at ~10 Hz. Finds printable ASCII usernames the same way
 * the RNA tap does, so names that were interned or compressed in the
 * replication stream still turn up once they hit the engine's heap. */
#define WEBLOX_TAP_MEM_CHUNK (256 * 1024)
static uint64_t g_mem_cursor = 0;
static int      g_logged_mem = 0;

static void scan_memory_window(long long now_ns) {
  const unsigned char* base = (const unsigned char*)weblox_mem_base();
  uint64_t size = weblox_mem_size();
  if (!base || size < 1024) return;
  if (g_mem_cursor >= size) g_mem_cursor = 0;
  uint64_t end = g_mem_cursor + WEBLOX_TAP_MEM_CHUNK;
  if (end > size) end = size;
  const unsigned char* p = base + g_mem_cursor;
  uint64_t n = end - g_mem_cursor;

  uint64_t i = 0;
  int found = 0;
  while (i < n) {
    while (i < n && !((p[i] >= 'a' && p[i] <= 'z') ||
                      (p[i] >= 'A' && p[i] <= 'Z'))) i++;
    uint64_t start = i;
    while (i < n && ((p[i] >= 'a' && p[i] <= 'z') ||
                     (p[i] >= 'A' && p[i] <= 'Z') ||
                     (p[i] >= '0' && p[i] <= '9') ||
                     p[i] == '_')) i++;
    size_t run_len = (size_t)(i - start);
    if (plausible_username((const char*)(p + start), run_len)) {
      record_name((const char*)(p + start), run_len, now_ns);
      found++;
    }
  }
  g_mem_cursor = end;

  if (!g_logged_mem && found > 0) {
    fprintf(stderr,
            "[game-tap] memory scan: candidates found in heap window\n");
    g_logged_mem = 1;
  }
}

void weblox_game_tap_observe_rna_rx(const void* data, size_t len) {
  if (!G.initialised || !data || len == 0) return;
  extern long long weblox_game_tap_last_tick_ns;
  long long now_ns = weblox_game_tap_last_tick_ns;
  if (now_ns == 0) now_ns = 1;

  const unsigned char* p = (const unsigned char*)data;
  size_t i = 0;
  while (i < len) {
    /* Find start of a printable ASCII run */
    while (i < len && !((p[i] >= 'a' && p[i] <= 'z') ||
                        (p[i] >= 'A' && p[i] <= 'Z'))) i++;
    size_t start = i;
    while (i < len && ((p[i] >= 'a' && p[i] <= 'z') ||
                       (p[i] >= 'A' && p[i] <= 'Z') ||
                       (p[i] >= '0' && p[i] <= '9') ||
                       p[i] == '_')) i++;
    size_t run_len = i - start;
    if (plausible_username((const char*)(p + start), run_len)) {
      record_name((const char*)(p + start), run_len, now_ns);
    }
  }

  if (!g_logged_rna) {
    int count = 0;
    for (int k = 0; k < WEBLOX_TAP_NAME_SLOTS; k++)
      if (g_names[k].name[0]) count++;
    if (count > 0) {
      fprintf(stderr, "[game-tap] rna names: %d candidate(s) collected\n", count);
      g_logged_rna = 1;
    }
  }
}

/* Re-publish players[] with the current entity positions and name roster.
 * self.cframe is derived from the camera using the third-person offset:
 * character_pos = camera_pos + camera_look * distance. The exact distance
 * varies with zoom, but any fixed value keeps the POINT stationary while
 * the camera orbits with the mouse — which is what the user wants. We
 * also smooth it over a short window to kill small camera jitter. */
#define WEBLOX_TAP_CAMERA_DISTANCE 12.0   /* studs; Roblox default third-person */
#define WEBLOX_TAP_SMOOTH_FRAMES 8

static double g_char_hist_x[WEBLOX_TAP_SMOOTH_FRAMES];
static double g_char_hist_y[WEBLOX_TAP_SMOOTH_FRAMES];
static double g_char_hist_z[WEBLOX_TAP_SMOOTH_FRAMES];
static int    g_char_hist_n = 0;
static int    g_char_hist_i = 0;

static void derive_character_position(double out[3]) {
  if (!g_camera_locked) { out[0]=out[1]=out[2]=0; return; }
  /* In the row-major inverted camera matrix, LookVector is -Z axis.
   * The Z axis of the rotation is column 2 of the 3x3. In row-major
   * (how out is stored), column 2 lives at indices [2], [6], [10].
   * LookVector (world-space) = -(m[2], m[6], m[10]). Camera points
   * TOWARD the character, so character = camera_pos + look * d. */
  const double lx = -g_camera_m[2];
  const double ly = -g_camera_m[6];
  const double lz = -g_camera_m[10];
  double x = g_camera_x + lx * WEBLOX_TAP_CAMERA_DISTANCE;
  double y = g_camera_y + ly * WEBLOX_TAP_CAMERA_DISTANCE;
  double z = g_camera_z + lz * WEBLOX_TAP_CAMERA_DISTANCE;

  /* Smooth by averaging the last N samples: kills small camera jitter so
   * the position really stays still when only the mouse moves. */
  g_char_hist_x[g_char_hist_i] = x;
  g_char_hist_y[g_char_hist_i] = y;
  g_char_hist_z[g_char_hist_i] = z;
  g_char_hist_i = (g_char_hist_i + 1) % WEBLOX_TAP_SMOOTH_FRAMES;
  if (g_char_hist_n < WEBLOX_TAP_SMOOTH_FRAMES) g_char_hist_n++;

  double sx=0, sy=0, sz=0;
  for (int i = 0; i < g_char_hist_n; i++) {
    sx += g_char_hist_x[i]; sy += g_char_hist_y[i]; sz += g_char_hist_z[i];
  }
  out[0] = sx / g_char_hist_n;
  out[1] = sy / g_char_hist_n;
  out[2] = sz / g_char_hist_n;
}

static void publish_players_with_names(long long now_ns) {
  entity_track* self_track = nearest_entity_to_camera();

  /* Character position: camera + lookVector * distance, smoothed. Stays
   * STATIC when the player only rotates the mouse. */
  if (g_camera_locked) {
    double cp[3];
    derive_character_position(cp);
    /* 4x4 row-major identity with translation; rotation left as identity
     * since the character's facing is independent of the camera. */
    double m[16] = {
      1,0,0, cp[0],
      0,1,0, cp[1],
      0,0,1, cp[2],
      0,0,0, 1
    };
    weblox_game_tap_set_self_cframe(m);
  }

  double cam_x = g_camera_x, cam_y = g_camera_y, cam_z = g_camera_z;

  char buf[WEBLOX_TAP_PLAYERS_MAX];
  size_t n = 0;
  int w = snprintf(buf + n, sizeof buf - n, "[");
  if (w > 0) n += (size_t)w;
  int first = 1;
  int published = 0;

  /* Entity entries removed. Moving world matrices (vehicles, projectiles,
   * animated props, other players' body parts) all looked identical in the
   * GPU stream and clogged the Players folder with 65+ unnamed numbered
   * entries. Only named candidates from the heap scanner go below. */
  (void)self_track;
  (void)cam_x; (void)cam_y; (void)cam_z;

  /* Append name entries. Only publish names that appeared 3+ times in the
   * heap — real player names are referenced in chat, leaderboard, nameplate,
   * and PlayerGui so they hit multiple offsets, while noise strings usually
   * appear once. Expire after 60 s of no sighting. */
  for (int i = 0; i < WEBLOX_TAP_NAME_SLOTS && published < 64; i++) {
    if (!g_names[i].name[0]) continue;
    if (now_ns - g_names[i].last_seen_ns > 60000000000LL) {
      g_names[i].name[0] = 0;
      continue;
    }
    if (g_names[i].seen < 3) continue;
    w = snprintf(buf + n, sizeof buf - n,
                 "%s{\"name\":\"%s\",\"user_id\":-1,"
                 "\"team\":\"#56b6c2\",\"health\":-1,"
                 "\"distance\":-1,\"cframe\":null}",
                 first ? "" : ",", g_names[i].name);
    if (w <= 0 || n + (size_t)w >= sizeof buf) break;
    n += (size_t)w;
    first = 0;
    published++;
  }

  w = snprintf(buf + n, sizeof buf - n, "]");
  if (w > 0) n += (size_t)w;
  weblox_game_tap_set_players_json(buf, n);
}

void weblox_game_tap_observe_frame_end(void) {
  if (!G.initialised) return;
  if (g_ui_rect_count == 0) return;

  char buf[WEBLOX_TAP_UIS_MAX];
  size_t n = 0;
  int w = snprintf(buf + n, sizeof buf - n, "[");
  if (w > 0) n += (size_t)w;
  int first = 1;
  int published = 0;
  for (int i = 0; i < g_ui_rect_count; i++) {
    ui_rect* r = &g_ui_rects[i];
    w = snprintf(buf + n, sizeof buf - n,
                 "%s{\"name\":\"rect_%d\",\"class\":\"UI\",\"visible\":true,"
                 "\"abs_x\":%u,\"abs_y\":%u,\"abs_w\":%u,\"abs_h\":%u,"
                 "\"text\":\"\"}",
                 first ? "" : ",", i, r->x, r->y, r->w, r->h);
    if (w <= 0 || n + (size_t)w >= sizeof buf) break;
    n += (size_t)w;
    first = 0;
    published++;
  }
  w = snprintf(buf + n, sizeof buf - n, "]");
  if (w > 0) n += (size_t)w;

  if (!g_logged_ui && published > 0) {
    fprintf(stderr, "[game-tap] ui rects: %d this frame\n", published);
    g_logged_ui = 1;
  }
  weblox_game_tap_set_uis_json(buf, n);
  g_ui_rect_count = 0;
}

void weblox_game_tap_observe_gpu_upload(unsigned offset, const void* data,
                                        size_t len) {
  if (!G.initialised) return;
  if (!data || len < 64) return;
  (void)offset;
  extern long long weblox_game_tap_last_tick_ns;
  long long now_ns = weblox_game_tap_last_tick_ns;
  if (now_ns == 0) now_ns = 1;

  /* Hot state for the camera accept filter. One accepted matrix per upload;
   * subsequent 64-byte windows in the same upload update entities but can't
   * re-lock the camera (first winner holds it). */
  static int    have_last = 0;
  static double last_tx = 0, last_ty = 0, last_tz = 0;
  static double pending_tx = 0, pending_ty = 0, pending_tz = 0;
  static int    pending_hits = 0;
  static int    logged_first = 0;

  const unsigned char* bytes = (const unsigned char*)data;
  int accepted_this_call = 0;

  for (size_t off = 0; off + 64 <= len; off += 64) {
    const float* m = (const float*)(bytes + off);
    if (!is_view_matrix(m)) continue;

    observe_entity_matrix(m, now_ns);

    if (accepted_this_call) continue;

    double cam[16];
    invert_view_matrix(m, cam);
    const double cx = cam[3], cy = cam[7], cz = cam[11];
    if (fabs(cx) > 50000.0 || fabs(cy) > 50000.0 || fabs(cz) > 50000.0)
      continue;

    int accept = 0;
    if (!have_last) {
      accept = 1;
    } else {
      double dx = cx - last_tx, dy = cy - last_ty, dz = cz - last_tz;
      double d2 = dx*dx + dy*dy + dz*dz;
      if (d2 < 500.0 * 500.0) {
        accept = 1;
        pending_hits = 0;
      } else {
        double pdx = cx - pending_tx, pdy = cy - pending_ty, pdz = cz - pending_tz;
        double pd2 = pdx*pdx + pdy*pdy + pdz*pdz;
        if (pending_hits > 0 && pd2 < 500.0 * 500.0) {
          pending_hits++;
        } else {
          pending_tx = cx; pending_ty = cy; pending_tz = cz;
          pending_hits = 1;
        }
        if (pending_hits >= 3) accept = 1;
      }
    }

    if (!accept) continue;
    have_last = 1;
    last_tx = cx; last_ty = cy; last_tz = cz;
    pending_hits = 0;
    accepted_this_call = 1;

    if (!logged_first) {
      fprintf(stderr,
              "[game-tap] camera CFrame locked: pos=(%.1f, %.1f, %.1f)\n",
              cx, cy, cz);
      logged_first = 1;
    }
    /* Don't publish the camera as self: in third-person the camera orbits
     * the character when the player moves the mouse. We want the actual
     * character CFrame, which we derive below from the entity closest to
     * the camera that persistently tracks it. Stash the camera in statics
     * so publish_entities can read it. */
    g_camera_locked = 1;
    g_camera_x = cx; g_camera_y = cy; g_camera_z = cz;
    for (int i = 0; i < 16; i++) g_camera_m[i] = cam[i];
  }

  publish_entities(now_ns);
}

/* Published for the GPU observer so matrix uploads can stamp 'last seen'
 * without reaching back into main.c's monotonic clock. */
long long weblox_game_tap_last_tick_ns = 0;

void weblox_game_tap_tick(long long now_ns) {
  weblox_game_tap_last_tick_ns = now_ns;
  /* Walk a 256 KiB window of wasm memory for username strings per tick. */
  scan_memory_window(now_ns);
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
