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

static void push_once(double t) {
  /* self identity from env, defaults otherwise */
  const char* name = getenv("WEBLOX_TAP_SELF_NAME");
  long long uid = (long long)env_long("WEBLOX_TAP_SELF_USERID", 0);
  HOST->set_self_identity(name && *name ? name : "WebClient",
                          uid > 0 ? uid : -1, 100.0);

  /* a drifting identity CFrame so the panel has life in it */
  double m[16] = {
    1, 0, 0, 0,
    0, 1, 0, 0,
    0, 0, 1, 0,
    0, 0, 0, 1,
  };
  m[3]  = 10.0 + 5.0 * (double)((int)(t * 1.0) % 20);  /* x */
  m[7]  = 5.0;                                          /* y */
  m[11] = -20.0 + 5.0 * (double)((int)(t * 0.5) % 20); /* z */
  HOST->set_self_cframe(m);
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
