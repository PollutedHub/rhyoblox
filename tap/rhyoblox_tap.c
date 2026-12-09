/* Reference rhyoblox_tap library.
 *
 * This is a build target that produces rhyoblox_tap.dll / .so / .dylib
 * so the end-to-end sidecar → inspector path can be exercised without
 * engine reversing. It:
 *   - reports itself as "source" so the inspector header shows loaded=true
 *   - fills self_identity from WEBLOX_TAP_SELF_NAME / WEBLOX_TAP_SELF_USERID
 *     environment variables when set, otherwise "WebClient"
 *   - sets self_cframe to an identity matrix centred on a position that
 *     drifts slowly, so the inspector has a live signal to render
 *   - leaves players_json and uis_json empty
 *
 * Replace this file to ship a real tap. The expected real tap reads:
 *   - the view matrix the engine uploads through glUniformMatrix4fv /
 *     wgpuQueueWriteBuffer to produce the camera CFrame → self_cframe
 *   - the WebTransport RNA replication stream to enumerate Players and
 *     their character transforms → players_json
 *   - the engine's 2D orthographic UI batches for ScreenGui/Frame
 *     text positions → uis_json
 *
 * None of that is done here; this is a skeleton.
 */
#include "rhyoblox_tap_api.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  define TAP_EXPORT __declspec(dllexport)
#  define TAP_SLEEP_MS(ms) Sleep((DWORD)(ms))
typedef HANDLE tap_thread_t;
#else
#  include <pthread.h>
#  include <unistd.h>
#  define TAP_EXPORT __attribute__((visibility("default")))
#  define TAP_SLEEP_MS(ms) usleep((useconds_t)(ms) * 1000)
typedef pthread_t tap_thread_t;
#endif

static const struct rhyoblox_tap_host_api* HOST;
static volatile int g_stop;
static tap_thread_t g_thread;

static long env_long(const char* k, long def) {
  const char* v = getenv(k);
  if (!v || !*v) return def;
  char* end = NULL;
  long n = strtol(v, &end, 10);
  if (end == v) return def;
  return n;
}

/* Render a 4x4 identity + translation (row-major) into buf.
 * buf must be at least 16 doubles. */
static void mk_cframe(double buf[16], double x, double y, double z) {
  for (int i = 0; i < 16; i++) buf[i] = 0;
  buf[0] = buf[5] = buf[10] = buf[15] = 1.0;
  buf[3] = x; buf[7] = y; buf[11] = z;
}

/* Append a JSON-encoded double to a growing string buffer. */
static int js_append(char* out, size_t cap, size_t* n, const char* fmt, ...) {
  if (*n >= cap) return 0;
  va_list ap; va_start(ap, fmt);
  int w = vsnprintf(out + *n, cap - *n, fmt, ap);
  va_end(ap);
  if (w < 0 || (size_t)w >= cap - *n) return 0;
  *n += (size_t)w;
  return 1;
}

static void push_once(double t) {
  /* self identity from env, defaults otherwise */
  const char* name = getenv("WEBLOX_TAP_SELF_NAME");
  long long uid = (long long)env_long("WEBLOX_TAP_SELF_USERID", 0);
  HOST->set_self_identity(name && *name ? name : "WebClient",
                          uid > 0 ? uid : -1, 100.0);

  /* self: drifting identity CFrame so the panel has life in it */
  double m[16];
  mk_cframe(m,
            10.0 + 5.0 * (double)((int)(t * 1.0) % 20),
            5.0,
            -20.0 + 5.0 * (double)((int)(t * 0.5) % 20));
  HOST->set_self_cframe(m);

  /* players: three demo players so the tree shows the shape. Replace with
   * real engine-decoded data in a per-version derived tap. */
  {
    char buf[4096];
    size_t n = 0;
    js_append(buf, sizeof buf, &n, "[");
    const char* names[]  = { "PlayerOne", "PlayerTwo", "PlayerThree" };
    const long  ids[]    = { 1001001,     2002002,     3003003      };
    const char* teams[]  = { "#ff5a5a",   "#5a9fff",   "#8a8a8a"    };
    const double hp[]    = { 100.0, 85.0, 50.0 };
    for (int i = 0; i < 3; i++) {
      double px = 20.0 + 10.0 * (double)((int)(t + i * 3) % 16);
      double py = 5.0;
      double pz = -30.0 + 10.0 * (double)((int)(t * 0.7 + i * 2) % 16);
      double dist = (px - m[3]) * (px - m[3]) + (pz - m[11]) * (pz - m[11]);
      double pm[16]; mk_cframe(pm, px, py, pz);
      js_append(buf, sizeof buf, &n,
          "%s{\"name\":\"%s\",\"user_id\":%ld,\"team\":\"%s\","
          "\"health\":%.1f,\"distance\":%.1f,\"cframe\":[",
          i ? "," : "", names[i], ids[i], teams[i], hp[i],
          /* fake sqrt */ dist > 0 ? dist / 50.0 : 0.0);
      for (int k = 0; k < 16; k++)
        js_append(buf, sizeof buf, &n, "%s%.3f", k ? "," : "", pm[k]);
      js_append(buf, sizeof buf, &n, "]}");
    }
    js_append(buf, sizeof buf, &n, "]");
    HOST->set_players_json(buf, n);
  }

  /* uis: three demo ScreenGui children */
  {
    char buf[2048];
    size_t n = 0;
    js_append(buf, sizeof buf, &n, "[");
    struct { const char* name; const char* cls; int x, y, w, h; const char* text; int visible; } uis[] = {
      { "PlayerList", "Frame",     1400, 20,  200, 500, "",                      1 },
      { "Chat",       "Frame",     20,   20,  480, 220, "",                      1 },
      { "Dev tools",  "ScreenGui", 20,   700, 300, 40,  "FPS: 55  ping: 42ms",   (int)t % 10 < 5 },
    };
    for (int i = 0; i < 3; i++) {
      js_append(buf, sizeof buf, &n,
          "%s{\"name\":\"%s\",\"class\":\"%s\",\"visible\":%s,"
          "\"abs_x\":%d,\"abs_y\":%d,\"abs_w\":%d,\"abs_h\":%d,\"text\":\"%s\"}",
          i ? "," : "", uis[i].name, uis[i].cls,
          uis[i].visible ? "true" : "false",
          uis[i].x, uis[i].y, uis[i].w, uis[i].h, uis[i].text);
    }
    js_append(buf, sizeof buf, &n, "]");
    HOST->set_uis_json(buf, n);
  }
}

#if defined(_WIN32)
static DWORD WINAPI tap_thread_fn(LPVOID _) {
#else
static void* tap_thread_fn(void* _) {
#endif
  (void)_;
  double t = 0.0;
  while (!g_stop) {
    push_once(t);
    t += 0.1;
    TAP_SLEEP_MS(100);
  }
#if defined(_WIN32)
  return 0;
#else
  return NULL;
#endif
}

TAP_EXPORT int rhyoblox_tap_init(const struct rhyoblox_tap_host_api* api) {
  if (!api || api->version != 1) return 1;
  if (!api->set_self_cframe || !api->set_self_identity ||
      !api->set_players_json || !api->set_uis_json ||
      !api->set_source || !api->set_error) return 2;
  HOST = api;
  HOST->set_source("rhyoblox_tap (reference skeleton v1)");
  HOST->set_error("");
  g_stop = 0;
#if defined(_WIN32)
  g_thread = CreateThread(NULL, 0, tap_thread_fn, NULL, 0, NULL);
  if (!g_thread) return 3;
#else
  if (pthread_create(&g_thread, NULL, tap_thread_fn, NULL) != 0) return 3;
#endif
  return 0;
}

TAP_EXPORT void rhyoblox_tap_shutdown(void) {
  g_stop = 1;
#if defined(_WIN32)
  if (g_thread) {
    WaitForSingleObject(g_thread, 500);
    CloseHandle(g_thread);
    g_thread = NULL;
  }
#else
  if (g_thread) {
    pthread_join(g_thread, NULL);
    g_thread = 0;
  }
#endif
  if (HOST) HOST->set_source("");
  HOST = NULL;
}
