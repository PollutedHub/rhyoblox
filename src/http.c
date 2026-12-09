// Port of v3-wasm2c/http.c to the clean C11 host.  libcurl replaces the
// spawned curl process; yyjson replaces the hand-rolled join-patch scanner.
//
// Requests run on one process-wide CURLM* served by a single I/O thread.  A
// caller inside a fibre parks until its job completes; a caller on the native
// host stack waits on the condition.  emscripten_fetch completions are queued
// here and delivered by weblox_http_pump(), matching the asynchronous XHR shape
// the guest expects.
#include "http.h"
#include "guest.h"
#include "fs.h"
#include "ua.h"
#include "webtransport.h"
#ifdef WEBLOX_HAVE_SDL3
#include "fibers.h"
#endif

#include <curl/curl.h>
#include <yyjson.h>

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define weblox_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define weblox_sleep_ms(ms) usleep((useconds_t)((ms) * 1000))
#endif
#include <time.h>

/* ===========================================================================
 * Guest struct layout.  Every emscripten_fetch_t / attribute offset used by
 * this file lives in this one block, copied from the fetchXHR layout comment
 * in v3-wasm2c/http.c.  Do not scatter numeric offsets through the code.
 * ========================================================================= */
enum weblox_fetch_layout {
  FETCH_URL              = 8,   /* char* url */
  FETCH_DATA             = 12,  /* char* data */
  FETCH_NUM_BYTES        = 16,  /* u64 numBytes */
  FETCH_DATA_OFFSET      = 24,  /* u64 dataOffset */
  FETCH_TOTAL            = 32,  /* u64 total */
  FETCH_READY_STATE      = 40,  /* u16 readyState (4 == DONE) */
  FETCH_STATUS           = 42,  /* u16 status */
  FETCH_STATUS_TEXT      = 44,  /* char statusText[64] */
  FETCH_ATTR             = 108, /* EmscriptenFetchCallArg attributes */
  ATTR_METHOD            = 0,   /* char method[32] */
  ATTR_ONSUCCESS         = 36,
  ATTR_ONERROR           = 40,
  ATTR_ONPROGRESS        = 44,
  ATTR_ONREADYSTATECHANGE = 48,
  ATTR_ATTRIBUTES        = 52,
  ATTR_TIMEOUT           = 56,
  ATTR_WITHCREDENTIALS   = 60,
  ATTR_USERNAME          = 68,
  ATTR_PASSWORD          = 72,
  ATTR_HEADERS           = 76,
  ATTR_MIME              = 80,
  ATTR_BODY              = 84,
  ATTR_SIZE              = 88,
  HEADER_PAIR_STRIDE     = 8,   /* [name_ptr, value_ptr] pairs */
  STATUS_TEXT_CAP        = 64
};
/* ========================================================================= */

#define MAX_BODY     (256u << 20)
#define MAX_HEADERS  64
/* Upper bound on the completion ring; it grows on demand from 64.  The old
 * fixed 64 dropped completions during the join's asset burst (measured
 * 2026-12-06: 64 `completion queue full` lines in one 45 s run), and a dropped
 * completion is a response the guest waits for forever. */
#define MAX_CBS      (64u << 10)
#define MAX_GHDRS    128
/* Bound how many transfers one process keeps in flight.  The engine can file
 * hundreds of fetches in a burst; a browser caps connections per host too, and
 * an unbounded set here would hold every response body in host memory at once.
 * Extra jobs stay in the pending queue and start as slots free. */
#define HTTP_MAX_ACTIVE 12u
/* Finish at most this many jobs per pump.  One pump runs inside a single
 * engine turn, so draining a 100-job burst in one turn would copy every body
 * into guest memory before the next frame.  The queue keeps the rest. */
#define HTTP_FINISH_BUDGET 8

// All guest reads/writes funnel through guest.h's guest_ptr().  These small
// wrappers only add the width conversions the ABI needs.
static int gread(u32 addr, void* dst, size_t n) {
  const unsigned char* p = guest_ptr(addr, n);
  if (!p) return 0;
  memcpy(dst, p, n);
  return 1;
}
static u32 gu32(u32 addr) {
  u32 v = 0;
  (void)gread(addr, &v, 4);
  return v;
}
static void put_u16(u32 addr, u16 v) {
  unsigned char* p = guest_ptr(addr, 2);
  if (p) memcpy(p, &v, 2);
}

/* Emscripten runs an XHR completion as a task on the event loop of the thread
 * that started the fetch: each pthread has its own loop, and the engine's
 * instance state is per thread.  Keep both the response-header table and the
 * completion queue thread-local so a worker's fetch is never delivered on main
 * with main's instance. */
#if defined(_MSC_VER) && !defined(__clang__)
#define WEBLOX_TLS __declspec(thread)
#else
#define WEBLOX_TLS _Thread_local
#endif

#if defined(_WIN32)
static unsigned long http_thread_id(void) {
  return (unsigned long)GetCurrentThreadId();
}
#else
#include <pthread.h>
static unsigned long http_thread_id(void) {
  return (unsigned long)pthread_self();
}
#endif

static int http_thread_log(void) {
  static int cached = -1;
  if (cached < 0) {
    const char* e = getenv("WC_HTTP_THREAD_LOG");
    cached = e && *e && strcmp(e, "0") != 0;
  }
  return cached;
}

/* ------------------------------------------------------ curl lifecycle ---
 * All requests are owned by one process-wide curl multi handle and driven by
 * one I/O thread.  libcurl keeps its DNS cache, its TLS session cache and its
 * connection pool on the multi handle, so every request -- join, preload,
 * texture, mesh, POST -- reuses the same connections.  A multi handle also
 * lets several transfers be in flight at once, which is the browser's fetch
 * shape: `emscripten_start_fetch` returns immediately instead of performing
 * the transfer on the engine's thread.  `WC_HTTP_FRESH=1` asks each easy
 * handle to discard its connection, so an A/B from one binary is still
 * possible. */
static void curl_global_once(void) {
  curl_global_init(CURL_GLOBAL_ALL);
  /* A curl without zlib fails every gzip-encoded response with error 61; the
   * CDN sends assets that way, so say it loudly at startup (2026-12-08). */
  const curl_version_info_data* v = curl_version_info(CURLVERSION_NOW);
  if (v) {
    const int gzip = (v->features & CURL_VERSION_LIBZ) != 0;
    fprintf(stderr, "[http] libcurl %s ssl=%s gzip=%s brotli=%s zstd=%s\n",
            v->version ? v->version : "?", v->ssl_version ? v->ssl_version : "none",
            gzip ? "yes" : "NO", (v->features & CURL_VERSION_BROTLI) ? "yes" : "no",
            (v->features & CURL_VERSION_ZSTD) ? "yes" : "no");
    if (!gzip)
      fprintf(stderr, "[http] WARNING: this curl cannot decode gzip; CDN "
                      "assets will fail with curl error 61\n");
  }
}

#if defined(_WIN32)
static INIT_ONCE g_curl_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK curl_once_cb(PINIT_ONCE once, PVOID param, PVOID* ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  curl_global_once();
  return TRUE;
}
static void curl_ensure(void) {
  InitOnceExecuteOnce(&g_curl_once, curl_once_cb, NULL, NULL);
}
#else
static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;
static void curl_ensure(void) { pthread_once(&g_curl_once, curl_global_once); }
#endif

// A direct easy handle for the two host-only paths that need options the job
// pool does not model (the optional cookie-jar bootstrap and the join
// prefetch's share handle).  They run before the event loop, so performing on
// the caller's thread is the same as before the job pool existed.
static CURL* http_direct_begin(void) {
  curl_ensure();
  return curl_easy_init();
}
static void http_direct_end(CURL* curl) {
  if (curl) curl_easy_cleanup(curl);
}

// Monotonic milliseconds for the fetch timing below.
static double now_ms(void) {
#if defined(_WIN32)
  static LARGE_INTEGER frequency;
  static int have_frequency;
  if (!have_frequency) {
    QueryPerformanceFrequency(&frequency);
    have_frequency = 1;
  }
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  if (!frequency.QuadPart) return 0.0;
  return (double)counter.QuadPart * 1000.0 / (double)frequency.QuadPart;
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
#endif
}

static char* dup_str(const char* s) {
  size_t n = strlen(s) + 1;
  char* p = (char*)malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

// --------------------------------------------------------- response headers --
typedef struct {
  u32 fetch;
  char* text;
} hdr_t;
static WEBLOX_TLS hdr_t g_hdr[MAX_HEADERS];

static void hdr_set(u32 fetch, const char* text) {
  for (int i = 0; i < MAX_HEADERS; ++i) {
    if (g_hdr[i].fetch == fetch && g_hdr[i].text) {
      free(g_hdr[i].text);
      g_hdr[i].text = NULL;
      break;
    }
  }
  if (text) {
    for (int i = 0; i < MAX_HEADERS; ++i) {
      if (!g_hdr[i].text) {
        g_hdr[i].fetch = fetch;
        g_hdr[i].text = dup_str(text);
        break;
      }
    }
  }
}

static const char* hdr_get(u32 fetch) {
  const char* result = NULL;
  for (int i = 0; i < MAX_HEADERS; ++i)
    if (g_hdr[i].fetch == fetch && g_hdr[i].text) result = g_hdr[i].text;
  return result;
}

// ------------------------------------------------------- completion queue ---
typedef struct {
  u32 fetch;
  u32 index;  // indirect function table index from the guest attribute block
} cb_t;
static WEBLOX_TLS cb_t* g_cb;
static WEBLOX_TLS unsigned g_cb_cap;
static WEBLOX_TLS unsigned g_cb_head;
static WEBLOX_TLS unsigned g_cb_count;

static int cb_reserve(unsigned want) {
  if (want <= g_cb_cap) return 1;
  unsigned cap = g_cb_cap ? g_cb_cap : 64;
  while (cap < want && cap < MAX_CBS) cap *= 2;
  if (cap > MAX_CBS) cap = MAX_CBS;
  if (want > cap) return 0;
  cb_t* grown = (cb_t*)malloc((size_t)cap * sizeof *grown);
  if (!grown) return 0;
  for (unsigned i = 0; i < g_cb_count; ++i)
    grown[i] = g_cb[(g_cb_head + i) % g_cb_cap];
  free(g_cb);
  g_cb = grown;
  g_cb_cap = cap;
  g_cb_head = 0;
  return 1;
}

static void cb_push(u32 fetch, u32 index) {
  if (!index) return;
  if (!cb_reserve(g_cb_count + 1)) {
    fprintf(stderr, "[http] completion queue full (%u), dropping fetch=%u\n",
            g_cb_cap, fetch);
  } else {
    unsigned slot = (g_cb_head + g_cb_count) % g_cb_cap;
    g_cb[slot].fetch = fetch;
    g_cb[slot].index = index;
    ++g_cb_count;
  }
  if (http_thread_log())
    fprintf(stderr, "[http] queued fetch=%u cb=%u on thread=%lu\n", fetch,
            index, http_thread_id());
}

static int cb_pop(cb_t* out) {
  int ok = 0;
  if (g_cb_count && g_cb_cap) {
    *out = g_cb[g_cb_head];
    g_cb_head = (g_cb_head + 1) % g_cb_cap;
    --g_cb_count;
    ok = 1;
  }
  return ok;
}

void weblox_http_drop(u32 fetch) {
  if (!g_cb_cap) return;
  unsigned i = 0;
  while (i < g_cb_count) {
    unsigned slot = (g_cb_head + i) % g_cb_cap;
    if (g_cb[slot].fetch == fetch) {
      for (unsigned j = i; j + 1 < g_cb_count; ++j) {
        unsigned dst = (g_cb_head + j) % g_cb_cap;
        unsigned src = (g_cb_head + j + 1) % g_cb_cap;
        g_cb[dst] = g_cb[src];
      }
      --g_cb_count;
    } else {
      ++i;
    }
  }
}

static int call_table_index(w2c_WebClient* inst, u32 fetch, u32 index) {
  if (!inst || !index) return 0;
  wasm_rt_funcref_table_t* table = &inst->w2c_0x5F_indirect_function_table;
  if (!table->data || index >= table->size) {
    fprintf(stderr, "[http] callback index %u out of table bounds (%u)\n",
            index, table->size);
    return 0;
  }
  wasm_rt_funcref_t* entry = &table->data[index];
  if (!entry->func) return 0;
  ((void (*)(void*, u32))entry->func)(entry->module_instance, fetch);
  return 1;
}

static int http_finish_jobs(w2c_WebClient* inst);

int weblox_http_pump(w2c_WebClient* inst) {
  const int completed = http_finish_jobs(inst);
  cb_t item;
  while (cb_pop(&item)) {
    if (http_thread_log())
      fprintf(stderr, "[http] deliver fetch=%u cb=%u on thread=%lu\n",
              item.fetch, item.index, http_thread_id());
    if (!guest_ptr(item.fetch, FETCH_STATUS_TEXT + STATUS_TEXT_CAP)) {
      fprintf(stderr, "[http] dropping callback for stale fetch %u\n", item.fetch);
      continue;
    }
    if (call_table_index(inst, item.fetch, item.index)) return 1;
  }
  return completed;
}

// ------------------------------------------------------------ curl buffers --
typedef struct {
  char* data;
  size_t len;
  size_t cap;
  size_t limit;
  int overflow;
} buf_t;

static int buf_append(buf_t* b, const char* src, size_t n) {
  if (b->overflow) return 0;
  if (n > b->limit - b->len) {
    b->overflow = 1;
    return 0;
  }
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + n + 1) {
      if (cap > b->limit / 2) {
        cap = b->limit + 1;
        break;
      }
      cap *= 2;
    }
    char* grown = (char*)realloc(b->data, cap);
    if (!grown) {
      b->overflow = 1;
      return 0;
    }
    b->data = grown;
    b->cap = cap;
  }
  memcpy(b->data + b->len, src, n);
  b->len += n;
  b->data[b->len] = 0;
  return 1;
}

static size_t curl_write(char* ptr, size_t size, size_t nmemb, void* userdata) {
  buf_t* b = (buf_t*)userdata;
  size_t n = size * nmemb;
  return buf_append(b, ptr, n) ? n : 0;
}

/* ------------------------------------------------------------- fetch jobs ---
 * A job is one transfer.  The caller builds the headers and copies any POST
 * body, then files the job; the I/O thread owns the curl multi and marks the
 * job done; the thread that filed it decides what the result means.  Keeping
 * the guest-memory writes on the owner thread is what makes the disk cache,
 * the fetch object and the completion ring thread-local in exactly the same
 * way they were when the transfer was synchronous. */
typedef struct http_job http_job;
struct http_job {
  http_job* next;             /* owner thread's live list */
  http_job* pending_next;     /* I/O thread's submission queue */
  CURL* easy;
  struct curl_slist* headers;
  char* method;
  char* url;
  buf_t request_body;         /* POST copy; guest memory may change */
  buf_t out;                  /* response body */
  buf_t resp_headers;
  int capture_headers;
  u32 fetch;                  /* start_fetch object, 0 for blocking GET */
  u32 cb_ready, cb_ok, cb_err;
  int is_join;
  int retries;                /* I/O thread only: transient-error retries */
  int canceled;
  int done;
  int parked;
  int active;
  void* fiber;                /* parked fibre waiting for this job */
  long code;
  CURLcode rc;
  double started_ms;
};

#if defined(_WIN32)
static CRITICAL_SECTION g_job_lock;
static CONDITION_VARIABLE g_job_cond;
static CONDITION_VARIABLE g_job_io_cond;
static INIT_ONCE g_job_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK job_once_cb(PINIT_ONCE once, PVOID param, PVOID* ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  InitializeCriticalSection(&g_job_lock);
  InitializeConditionVariable(&g_job_cond);
  InitializeConditionVariable(&g_job_io_cond);
  return TRUE;
}
static void job_init(void) {
  InitOnceExecuteOnce(&g_job_once, job_once_cb, NULL, NULL);
}
static void job_lock(void) { EnterCriticalSection(&g_job_lock); }
static void job_unlock(void) { LeaveCriticalSection(&g_job_lock); }
static void job_wait(void) {
  SleepConditionVariableCS(&g_job_cond, &g_job_lock, INFINITE);
}
static void job_wait_io(void) {
  SleepConditionVariableCS(&g_job_io_cond, &g_job_lock, INFINITE);
}
static void job_signal(void) { WakeAllConditionVariable(&g_job_cond); }
static void job_signal_io(void) { WakeAllConditionVariable(&g_job_io_cond); }
#else
static pthread_mutex_t g_job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_job_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_job_io_cond = PTHREAD_COND_INITIALIZER;
static void job_init(void) {}
static void job_lock(void) { pthread_mutex_lock(&g_job_lock); }
static void job_unlock(void) { pthread_mutex_unlock(&g_job_lock); }
static void job_wait(void) { pthread_cond_wait(&g_job_cond, &g_job_lock); }
static void job_wait_io(void) { pthread_cond_wait(&g_job_io_cond, &g_job_lock); }
static void job_signal(void) { pthread_cond_broadcast(&g_job_cond); }
static void job_signal_io(void) { pthread_cond_broadcast(&g_job_io_cond); }
#endif

static WEBLOX_TLS http_job* g_jobs;
static http_job* g_pending_head;
static http_job* g_pending_tail;
static CURLM* g_multi;
static int g_active_jobs;
static _Atomic unsigned long g_http_ok, g_http_failed, g_http_retries;
static int g_io_started;
static int g_io_stop;

/* A browser silently retries an idempotent request when the connection dies
 * under it (a reused keep-alive socket the server already closed, an HTTP/2
 * GOAWAY or REFUSED_STREAM).  curl reports those as transfer errors instead,
 * and the engine then logs `HttpError: Unknown` and gives up on the asset:
 * measured 2026-12-08, 102 of 421 fetches in one Windows run came back as
 * code 0 within ~150-800 ms, in bursts, mostly contentdelivery.roblox.com.
 * Retry GET/HEAD on connection-level failures only, on a fresh connection. */
#define HTTP_MAX_RETRIES 2

static int http_rc_transient(CURLcode rc) {
  switch (rc) {
    case CURLE_COULDNT_CONNECT:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_GOT_NOTHING:
    case CURLE_PARTIAL_FILE:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
      return 1;
    default:
      return 0;
  }
}

static int http_method_idempotent(const char* m) {
  if (!m) return 1;
  const char* ok[] = {"GET", "HEAD"};
  for (size_t i = 0; i < sizeof ok / sizeof ok[0]; ++i) {
    const char* a = m;
    const char* b = ok[i];
    while (*a && *b && ((*a | 0x20) == (*b | 0x20))) ++a, ++b;
    if (!*a && !*b) return 1;
  }
  return 0;
}

/* I/O thread, job still active in g_multi.  Returns 1 if it was re-queued. */
static int http_job_retry(http_job* job, CURL* easy, CURLcode rc) {
  if (!http_rc_transient(rc) || job->retries >= HTTP_MAX_RETRIES ||
      !http_method_idempotent(job->method))
    return 0;
  job_lock();
  const int canceled = job->canceled;
  job_unlock();
  if (canceled) return 0;
  curl_multi_remove_handle(g_multi, easy);
  job->out.len = 0;
  job->out.overflow = 0;
  if (job->out.data) job->out.data[0] = 0;
  job->resp_headers.len = 0;
  job->resp_headers.overflow = 0;
  if (job->resp_headers.data) job->resp_headers.data[0] = 0;
  curl_easy_setopt(easy, CURLOPT_FRESH_CONNECT, 1L);
  ++job->retries;
  atomic_fetch_add(&g_http_retries, 1);
  fprintf(stderr, "[http] retry %d/%d after curl error %d (%s): %s\n",
          job->retries, HTTP_MAX_RETRIES, (int)rc, curl_easy_strerror(rc),
          job->url ? job->url : "(null)");
  return curl_multi_add_handle(g_multi, easy) == CURLM_OK;
}

static void http_io_main(void) {
  job_init();
  for (;;) {
    job_lock();
    while (!g_pending_head && g_active_jobs == 0 && !g_io_stop) job_wait_io();
    if (g_io_stop) {
      job_unlock();
      break;
    }
    while (g_pending_head && g_active_jobs < HTTP_MAX_ACTIVE) {
      http_job* job = g_pending_head;
      g_pending_head = job->pending_next;
      job->pending_next = NULL;
      if (!g_multi) g_multi = curl_multi_init();
      if (!g_multi ||
          curl_multi_add_handle(g_multi, job->easy) != CURLM_OK) {
        job->code = 0;
        job->rc = CURLE_FAILED_INIT;
        job->done = 1;
        job_signal();
        continue;
      }
      job->active = 1;
      ++g_active_jobs;
    }
    if (!g_pending_head) g_pending_tail = NULL;
    job_unlock();

    if (!g_multi) continue;
    int running = 0;
    curl_multi_perform(g_multi, &running);
    for (;;) {
      int queued = 0;
      CURLMsg* msg = curl_multi_info_read(g_multi, &queued);
      if (!msg) break;
      if (msg->msg != CURLMSG_DONE) continue;
      /* Copy everything out of `msg` first: it lives inside the easy handle,
       * so it is freed by curl_multi_remove_handle/curl_easy_cleanup below.
       * (The old code read msg->data.result after the cleanup.) */
      CURL* easy = msg->easy_handle;
      const CURLcode rc = msg->data.result;
      http_job* job = NULL;
      curl_easy_getinfo(easy, CURLINFO_PRIVATE, (char**)&job);
      if (job && http_job_retry(job, easy, rc)) continue;
      long code = 0;
      curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &code);
      curl_multi_remove_handle(g_multi, easy);
      curl_easy_cleanup(easy);
      if (!job) continue;
      job_lock();
      job->easy = NULL;
      job->code = code;
      job->rc = rc;
      job->done = 1;
      if (job->active) {
        job->active = 0;
        --g_active_jobs;
      }
      job_signal();
      job_unlock();
    }
    // Woken by traffic immediately; the 10 ms cap bounds the delay for a job
    // filed while the multi is already busy.
    curl_multi_poll(g_multi, NULL, 0, 10, NULL);
  }
}

#if defined(_WIN32)
static DWORD WINAPI http_io_main_win(LPVOID arg) {
  (void)arg;
  http_io_main();
  return 0;
}
static int http_io_start_thread(void) {
  HANDLE thread = CreateThread(NULL, 0, http_io_main_win, NULL, 0, NULL);
  if (!thread) return 0;
  CloseHandle(thread);
  return 1;
}
#else
static void* http_io_main_posix(void* arg) {
  (void)arg;
  http_io_main();
  return NULL;
}
static int http_io_start_thread(void) {
  pthread_t thread;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
#if defined(WEBLOX_MOBILE)
  /* phones' default thread stacks are 512 KiB (iOS) / 1 MiB (Android) */
  pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
#endif
  const int rc = pthread_create(&thread, &attr, http_io_main_posix, NULL);
  pthread_attr_destroy(&attr);
  if (rc != 0) return 0;
  pthread_detach(thread);
  return 1;
}
#endif

static http_job* http_job_create(const char* url, const char* method,
                                 struct curl_slist* headers, const void* body,
                                 size_t body_len, size_t max_bytes,
                                 int capture_headers, int fail_on_error) {
  curl_ensure();
  http_job* job = (http_job*)calloc(1, sizeof *job);
  if (!job) {
    if (headers) curl_slist_free_all(headers);
    return NULL;
  }
  job->headers = headers;
  job->method = dup_str(method && *method ? method : "GET");
  job->url = dup_str(url);
  job->capture_headers = capture_headers;
  job->out.limit = max_bytes ? max_bytes : MAX_BODY;
  job->resp_headers.limit = MAX_BODY;
  job->started_ms = now_ms();
  if (body && body_len) {
    job->request_body.data = (char*)malloc(body_len);
    if (job->request_body.data) {
      memcpy(job->request_body.data, body, body_len);
      job->request_body.len = body_len;
      job->request_body.cap = body_len;
      job->request_body.limit = body_len;
    }
  }
  job->easy = curl_easy_init();
  if (!job->easy || !job->url || !job->method) {
    if (job->easy) curl_easy_cleanup(job->easy);
    if (job->headers) curl_slist_free_all(job->headers);
    free(job->method);
    free(job->url);
    free(job->request_body.data);
    free(job);
    return NULL;
  }
  CURL* c = job->easy;
  curl_easy_setopt(c, CURLOPT_URL, job->url);
  curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(c, CURLOPT_FAILONERROR, fail_on_error ? 1L : 0L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, job->method);
  curl_easy_setopt(c, CURLOPT_USERAGENT, weblox_user_agent());
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, &job->out);
  curl_easy_setopt(c, CURLOPT_PRIVATE, job);
  if (job->headers) curl_easy_setopt(c, CURLOPT_HTTPHEADER, job->headers);
  if (job->request_body.data) {
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, job->request_body.data);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE,
                     (curl_off_t)job->request_body.len);
  }
  if (capture_headers) {
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, curl_write);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &job->resp_headers);
  }
  if (getenv("WC_HTTP_FRESH")) {
    curl_easy_setopt(c, CURLOPT_FORBID_REUSE, 1L);
    curl_easy_setopt(c, CURLOPT_FRESH_CONNECT, 1L);
  }
  return job;
}

static void http_job_free(http_job* job) {
  if (!job) return;
  if (job->easy) curl_easy_cleanup(job->easy);
  if (job->headers) curl_slist_free_all(job->headers);
  free(job->method);
  free(job->url);
  free(job->request_body.data);
  free(job->out.data);
  free(job->resp_headers.data);
  free(job);
}

static void http_job_unlink(http_job* job) {
  http_job** link = &g_jobs;
  while (*link && *link != job) link = &(*link)->next;
  if (*link) *link = job->next;
}

static void http_job_submit(http_job* job) {
  job_init();
  job->next = g_jobs;
  g_jobs = job;
  job_lock();
  if (!g_io_started) {
    g_io_started = 1;
    if (!http_io_start_thread()) {
      g_io_started = 0;
      job->rc = CURLE_FAILED_INIT;
      job->done = 1;
      job_signal();
      job_unlock();
      return;
    }
  }
  if (g_pending_tail)
    g_pending_tail->pending_next = job;
  else
    g_pending_head = job;
  g_pending_tail = job;
  job_signal_io();
  job_unlock();
}

static _Atomic unsigned long g_http_parks;
static _Atomic unsigned long g_http_blocks;

void weblox_http_counters(unsigned long* ok, unsigned long* failed,
                          unsigned long* retries, int* active) {
  if (ok) *ok = atomic_load(&g_http_ok);
  if (failed) *failed = atomic_load(&g_http_failed);
  if (retries) *retries = atomic_load(&g_http_retries);
  if (active) *active = g_active_jobs;  /* racy read: a gauge, not a count */
}

void weblox_http_stats(unsigned long* parks, unsigned long* blocks) {
  if (parks) *parks = atomic_load(&g_http_parks);
  if (blocks) *blocks = atomic_load(&g_http_blocks);
}

static void http_job_wait(http_job* job) {
  if (!job) return;
  static WEBLOX_TLS int park_logged;
  int suspended = 0;
#ifdef WEBLOX_HAVE_SDL3
  // Inside a fibre there is a stack to suspend, so the frame does not block:
  // the host pump resumes it when the I/O thread marks the job done.  On the
  // native host stack (join prefetch, prepare) there is nothing to suspend and
  // the caller waits on the condition instead.
  if (!weblox_fiber_on_host_stack() && weblox_fiber_current_handle()) {
    job_lock();
    if (!job->done) {
      job->parked = 1;
      job->fiber = weblox_fiber_current_handle();
    }
    job_unlock();
    if (job->parked) {
      suspended = 1;
      atomic_fetch_add(&g_http_parks, 1);
      if (!park_logged) {
        park_logged = 1;
        fprintf(stderr, "[http] suspending a fibre for %s\n", job->url);
      }
      weblox_fiber_park();
      job_lock();
      job->parked = 0;
      job_unlock();
    }
  }
#endif
  if (!suspended) {
    // Only count a real block: the loop below is also the finish path for a
    // job that was already done before this call.
    job_lock();
    if (!job->done) atomic_fetch_add(&g_http_blocks, 1);
    job_unlock();
  }
  job_lock();
  while (!job->done) job_wait();
  job_unlock();
}

// Mark in-flight jobs for a fetch object that the guest is freeing.  The I/O
// thread still owns the transfer; the owner thread drops the result when it
// completes (the guest may reuse the address immediately).
static void http_job_cancel(u32 fetch) {
  job_lock();  /* the I/O thread reads `canceled` before retrying a job */
  for (http_job* job = g_jobs; job; job = job->next)
    if (job->fetch == fetch) job->canceled = 1;
  job_unlock();
}

// ------------------------------------------------------------------ cookie --
static void clean_cookie(char* s) {
  size_t r = 0, w = 0;
  for (; s[r]; ++r) {
    unsigned char c = (unsigned char)s[r];
    if (c == '\r' || c == '\n') continue;  // never inject a second header
    s[w++] = (char)c;
  }
  s[w] = 0;
  while (w && isspace((unsigned char)s[w - 1])) s[--w] = 0;
  size_t start = 0;
  while (s[start] && isspace((unsigned char)s[start])) ++start;
  if (start) memmove(s, s + start, w - start + 1);
}

static const char* cookie_value(void) {
  static char buf[4096];
  static int loaded;
  if (loaded) return buf;
  loaded = 1;
  const char* e = getenv("WC_COOKIE");
  if (e && *e) {
    snprintf(buf, sizeof buf, "%s", e);
  } else {
    const char* p = getenv("WC_COOKIE_FILE");
    if (!p || !*p) p = "king.txt";
    long n = weblox_fs_read_file(p, buf, sizeof buf - 1);
    if (n <= 0) {
      buf[0] = 0;
      return buf;
    }
    buf[n] = 0;
  }
  clean_cookie(buf);
  return buf;
}

// The page's `Qt` is the `browserid` field of the RBXEventTrackerV2 cookie;
// WasmPlayer.js passes it to set_browser_tracker_id and the engine puts it in
// the realtime session id.  Parsed from the same cookie source as the session
// cookie, never logged.  `WC_BROWSER_TRACKER_ID` overrides it for a run that
// has no tracker cookie.
const char* weblox_http_cookie(void) {
  const char* value = cookie_value();
  return value ? value : "";
}

const char* weblox_http_browser_tracker_id(void) {
  static char id[32];
  static int loaded;
  if (loaded) return id;
  loaded = 1;
  const char* e = getenv("WC_BROWSER_TRACKER_ID");
  if (e && *e) {
    snprintf(id, sizeof id, "%s", e);
    return id;
  }
  const char* c = cookie_value();
  const char* p = NULL;
  for (const char* k = c; (p = strstr(k, "browserid")) != NULL; k = p + 9) {
    p += 9;
    if (*p == '=') {
      ++p;
      break;
    }
    if (*p == '%' && p[1] == '3' && (p[2] == 'D' || p[2] == 'd')) {
      p += 3;
      break;
    }
    p = NULL;
  }
  if (p) {
    size_t n = 0;
    while (p[n] >= '0' && p[n] <= '9' && n < sizeof id - 1) {
      id[n] = p[n];
      ++n;
    }
    id[n] = 0;
  }
  return id;
}

// ------------------------------------------------------------------- URLs ---
static int char_equal_ci(char a, char b) {
  return tolower((unsigned char)a) == tolower((unsigned char)b);
}

static int str_equal_ci(const char* a, const char* b) {
  while (*a && *b && char_equal_ci(*a, *b)) { ++a; ++b; }
  return !*a && !*b;
}

static int host_is(const char* url, const char* want) {
  const char* p = strstr(url, "://");
  p = p ? p + 3 : url;
  size_t n = strcspn(p, "/:?#");
  if (n != strlen(want)) return 0;
  for (size_t i = 0; i < n; ++i)
    if (!char_equal_ci(p[i], want[i])) return 0;
  return 1;
}

// ------------------------------------------------------- join FQDN patching --
static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Token is either 32 hex chars or 16 raw bytes in base64.  yyjson already
// unquoted the string, so there are no JSON quotes to skip here.
static int token_hex(const char* s, char out[33]) {
  if (!s || !*s) return 0;
  if (strlen(s) >= 32) {
    int ok = 1;
    for (int i = 0; i < 32; ++i)
      if (hexval((unsigned char)s[i]) < 0) { ok = 0; break; }
    if (ok) {
      for (int i = 0; i < 32; ++i)
        out[i] = (char)tolower((unsigned char)s[i]);
      out[32] = 0;
      return 1;
    }
  }
  static const char* table =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  unsigned char bin[16];
  int count = 0, bits = 0, acc = 0;
  for (; *s && *s != '=' && *s != ',' && *s != '}' && !isspace((unsigned char)*s); ++s) {
    const char* q = strchr(table, *s);
    if (!q) return 0;
    acc = (acc << 6) | (int)(q - table);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (count < 16) bin[count++] = (unsigned char)((acc >> bits) & 0xff);
    }
  }
  if (count != 16) return 0;
  for (int i = 0; i < 16; ++i)
    snprintf(out + i * 2, 3, "%02x", bin[i]);
  out[32] = 0;
  return 1;
}

static int ipv4_hex(const char* s, char out[9], int* last) {
  if (!s) return 0;
  unsigned o[4];
  if (sscanf(s, "%u.%u.%u.%u", &o[0], &o[1], &o[2], &o[3]) != 4) return 0;
  for (int i = 0; i < 4; ++i)
    if (o[i] > 255) return 0;
  snprintf(out, 9, "%02x%02x%02x%02x", o[0], o[1], o[2], o[3]);
  *last = (int)o[3];
  return 1;
}

static const char* udmux_address(const yyjson_val* join) {
  const yyjson_val* endpoints = yyjson_obj_get(join, "UdmuxEndpoints");
  if (!endpoints) return NULL;
  const yyjson_val* first = yyjson_is_arr(endpoints)
                                ? yyjson_arr_get(endpoints, 0)
                                : endpoints;
  return yyjson_get_str(yyjson_obj_get(first, "Address"));
}

static int netstack_port(const yyjson_val* join) {
  const yyjson_val* v = yyjson_obj_get(join, "NetStackPort");
  if (!v) return 0;
  if (yyjson_is_int(v)) {
    u64 port = yyjson_get_uint(v);
    return (port > 0 && port <= 65535) ? (int)port : 0;
  }
  const char* s = yyjson_get_str(v);
  if (!s) return 0;
  long port = strtol(s, NULL, 10);
  return (port > 0 && port <= 65535) ? (int)port : 0;
}

// Same transform as the extension:
//   token-hex - rcc-ip-hex - netstack-port-hex . (udmux last octet + 1) . qdmux
static int derive_fqdn(const yyjson_val* join, char* out, size_t cap) {
  const char* token = yyjson_get_str(yyjson_obj_get(join, "NetStackTokenValue"));
  if (!token) token = yyjson_get_str(yyjson_obj_get(join, "TokenValue"));
  const char* machine = yyjson_get_str(yyjson_obj_get(join, "MachineAddress"));
  const char* udmux = udmux_address(join);
  if (!token || !machine || !udmux) return 0;
  int port = netstack_port(join);
  if (!port) return 0;

  char tok[33], rh[9], vh[9];
  int rlast = 0, vlast = 0;
  (void)rlast;
  if (!token_hex(token, tok)) return 0;
  if (!ipv4_hex(machine, rh, &rlast)) return 0;
  if (!ipv4_hex(udmux, vh, &vlast)) return 0;
  if ((vlast & 1) == 0 || vlast == 255) return 0;

  static const char* hex = "0123456789abcdef";
  int next = vlast + 1;
  vh[6] = hex[(next >> 4) & 15];
  vh[7] = hex[next & 15];
  snprintf(out, cap, "%s-%s-%04x.%s.qdmux.roblox.com", tok, rh, port, vh);
  return 1;
}

static char g_last_fqdn[160];
static int g_last_port;
/* The per-session WebTransport parameters from `NetStackConfig`, which the
 * join reply carries as URL-encoded JSON:
 *   {"pubKey":"…","port":62090,"caps":"1a2ddbc750f3189e",
 *    "certHashes":["3r4Ls/Ht8Ac+1fnG0m8U/BiBHwblGIU7m2rNMdpwO9I="]}
 * The capability token is different on every join; a stale one makes qdmux
 * silently drop the CONNECT (measured 2026-12-04: TLS and a well-formed
 * request, only keepalives back). */
static char g_last_caps[64];
static char g_last_cert_hash[128];

static int hex_val(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  return -1;
}

static int url_decode(const char* in, char* out, size_t cap) {
  size_t o = 0;
  for (size_t i = 0; in[i] && o + 1 < cap; ++i) {
    if (in[i] == '%' && in[i + 1] && in[i + 2]) {
      const int hi = hex_val(in[i + 1]), lo = hex_val(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out[o++] = (char)((hi << 4) | lo);
        i += 2;
        continue;
      }
    }
    out[o++] = in[i];
  }
  out[o] = 0;
  return (int)o;
}

// Pick the WebTransport parameters out of joinScript.NetStackConfig.  Missing
// fields leave the previous values in place.
static void read_netstack_config(yyjson_val* join) {
  const char* cfg = yyjson_get_str(yyjson_obj_get(join, "NetStackConfig"));
  if (!cfg || !*cfg) return;
  char text[768];
  if (url_decode(cfg, text, sizeof text) <= 0) return;
  yyjson_doc* doc = yyjson_read(text, strlen(text), 0);
  if (!doc) {
    fprintf(stderr, "[http] NetStackConfig is not JSON: %.120s\n", text);
    return;
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  const char* caps = yyjson_get_str(yyjson_obj_get(root, "caps"));
  if (caps && *caps) snprintf(g_last_caps, sizeof g_last_caps, "%s", caps);
  yyjson_val* port = yyjson_obj_get(root, "port");
  if (yyjson_is_int(port)) g_last_port = (int)yyjson_get_int(port);
  yyjson_val* hashes = yyjson_obj_get(root, "certHashes");
  if (yyjson_is_arr(hashes) && yyjson_arr_size(hashes) > 0) {
    const char* hash = yyjson_get_str(yyjson_arr_get_first(hashes));
    if (hash && *hash)
      snprintf(g_last_cert_hash, sizeof g_last_cert_hash, "%s", hash);
  }
  fprintf(stderr, "[http] netstack: caps=%s port=%d cert=%s\n", g_last_caps,
          g_last_port, g_last_cert_hash[0] ? g_last_cert_hash : "(none)");
  yyjson_doc_free(doc);
}

// Parse the join response with yyjson and inject gameFqdn into joinScript.
// Returns a malloc'd minified document, or NULL when no patch was needed.
static char* patch_join(const char* body, size_t len, size_t* outlen) {
  yyjson_doc* doc = yyjson_read(body, len, 0);
  if (!doc) {
    fprintf(stderr, "[http] join reply is not JSON, skipping gameFqdn patch\n");
    return NULL;
  }
  yyjson_val* root = yyjson_doc_get_root(doc);
  const char* dump_path = getenv("WC_JOIN_DUMP");
  if (dump_path && *dump_path) {
    /* Dump the raw gamejoin reply so the real connect URL / capability
     * token can be found (WC_JOIN_DUMP=/tmp/join.json). */
    FILE* fp = fopen(dump_path, "wb");
    if (fp) {
      fwrite(body, 1, len, fp);
      fclose(fp);
    }
  }
  yyjson_val* join = yyjson_obj_get(root, "joinScript");
  if (!yyjson_is_obj(join)) {
    yyjson_doc_free(doc);
    return NULL;
  }
  read_netstack_config(join);
  /* A server-allocated gameFqdn is a bare qdmux hostname, not a URL.  Keep
   * ANY non-empty value; only derive one when the field is absent/empty. */
  const char* existing = yyjson_get_str(yyjson_obj_get(join, "gameFqdn"));
  if (existing && *existing) {
    /* Nothing to patch, but the caller needs the document back: it frees the
     * raw reply and treats NULL as "no usable gameFqdn". */
    char* copy = (char*)malloc(len + 1);
    if (copy) {
      memcpy(copy, body, len);
      copy[len] = '\0';
      *outlen = len;
      snprintf(g_last_fqdn, sizeof g_last_fqdn, "%s", existing);
      g_last_port = netstack_port(join);
    }
    yyjson_doc_free(doc);
    return copy;
  }
  char fqdn[sizeof g_last_fqdn];
  if (!derive_fqdn(join, fqdn, sizeof fqdn)) {
    yyjson_doc_free(doc);
    return NULL;
  }

  yyjson_mut_doc* mdoc = yyjson_doc_mut_copy(doc, NULL);
  yyjson_doc_free(doc);
  if (!mdoc) return NULL;
  yyjson_mut_val* mjoin = yyjson_mut_obj_get(yyjson_mut_doc_get_root(mdoc),
                                             "joinScript");
  if (!yyjson_mut_is_obj(mjoin)) {
    yyjson_mut_doc_free(mdoc);
    return NULL;
  }
  yyjson_mut_obj_put(mjoin, yyjson_mut_strcpy(mdoc, "gameFqdn"),
                     yyjson_mut_strcpy(mdoc, fqdn));
  g_last_port = netstack_port(join);
  size_t written = 0;
  char* out = yyjson_mut_write(mdoc, 0, &written);
  yyjson_mut_doc_free(mdoc);
  if (!out) return NULL;
  snprintf(g_last_fqdn, sizeof g_last_fqdn, "%s", fqdn);
  *outlen = written;
  return out;
}

// A cookie jar built from `.ROBLOSECURITY` alone.  The host has only that
// one cookie, but the engine's own two-field `gamejoin` body needs the
// session cookies too: measured 2026-12-03, `{"placeId":1818,
// "gameJoinAttemptId":"…"}` returns `status:12` with one cookie and
// `status:2` after a single `GET https://www.roblox.com/` has set
// `RBXSessionTracker`, `RBXEventTrackerV2`, `RBXRoute_sp`, `GuestData` and
// `rbx-ip2`.  `WC_COOKIE_JAR=1` turns that bootstrap on; the host's own
// six-field body allocates without it, so the default stays off.
static CURLSH* g_cookie_share;

static void cookie_share_enable(CURL* curl) {
  if (!g_cookie_share) {
    g_cookie_share = curl_share_init();
    if (g_cookie_share)
      curl_share_setopt(g_cookie_share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
  }
  curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
  if (g_cookie_share) curl_easy_setopt(curl, CURLOPT_SHARE, g_cookie_share);
}

static size_t jar_sink(char* ptr, size_t size, size_t nmemb, void* userdata) {
  (void)ptr;
  (void)userdata;
  return size * nmemb;
}

// Seed the share with `.ROBLOSECURITY` and let www.roblox.com set the rest.
static int cookie_jar_bootstrap(const char* cookie) {
  if (!cookie || !*cookie) return -1;
  CURL* curl = http_direct_begin();
  if (!curl) return -1;
  cookie_share_enable(curl);
  const char* value = cookie;
  if (!strncmp(value, ".ROBLOSECURITY=", 15)) value += 15;
  char line[4096];
  snprintf(line, sizeof line,
           "Set-Cookie: .ROBLOSECURITY=%s; Domain=.roblox.com; Path=/; Secure; HttpOnly",
           value);
  curl_easy_setopt(curl, CURLOPT_COOKIELIST, line);
  curl_easy_setopt(curl, CURLOPT_URL, "https://www.roblox.com/");
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, weblox_user_agent());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, jar_sink);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
  CURLcode rc = curl_easy_perform(curl);
  http_direct_end(curl);
  if (rc != CURLE_OK) {
    fprintf(stderr, "[http] cookie jar bootstrap: %s\n", curl_easy_strerror(rc));
    return -1;
  }
  struct curl_slist* cookies = NULL;
  CURL* list = http_direct_begin();
  if (list) {
    cookie_share_enable(list);
    curl_easy_getinfo(list, CURLINFO_COOKIELIST, &cookies);
    int n = 0;
    for (struct curl_slist* c = cookies; c; c = c->next) ++n;
    fprintf(stderr, "[http] cookie jar: %d cookie(s)\n", n);
    curl_slist_free_all(cookies);
    http_direct_end(list);
  }
  return 0;
}

// Host-side WebTransport connect for WC_WT_CONNECT=1: the same client the
// engine's `rbx_wasm_rna_connect_js` import starts, driven from the host.  The
// URL is the one a real client builds (measured 2026-12-03):
//   https://<gameFqdn>:<netstack port>/wt?X-Rbx-Capabilities=<caps>
//   &X-Rbx-Close-Reason=utf8-v1
// e.g. `...-c576.80741f22.qdmux.roblox.com:50550/wt?X-Rbx-Capabilities=
// 102dcbc750b3189e&X-Rbx-Close-Reason=utf8-v1`.
int weblox_http_wt_connect(void) {
  if (!g_last_fqdn[0]) {
    fprintf(stderr, "[http] wt connect: no gameFqdn yet\n");
    return -1;
  }
  const char* caps = getenv("WC_WT_CAPS");
  if ((!caps || !*caps) && g_last_caps[0]) caps = g_last_caps;
  if (!caps || !*caps) {
    fprintf(stderr, "[http] wt connect: no X-Rbx-Capabilities token\n");
    return -1;
  }
  /* The browser's measured URL spells the key percent-encoded:
   * `/wt?X%2DRbx%2DCapabilities=<caps>` (measured 2026-12-04 from Chrome's
   * own CONNECT); `WC_WT_PLAIN_KEY=1` selects the plain spelling when
   * comparing request shapes. */
  const char* key = getenv("WC_WT_PLAIN_KEY") ? "X-Rbx-Capabilities"
                                              : "X%2DRbx%2DCapabilities";
  char url[384];
  const char* path = getenv("WC_WT_PATH");
  if (path) {
    /* Probe hook: a deliberately wrong path must come back 400 (measured
     * 2026-12-02), which separates "qdmux drops our CONNECT" from
     * "qdmux never sees it". */
    snprintf(url, sizeof url, "https://%s:%d%s", g_last_fqdn,
             g_last_port > 0 ? g_last_port : 443, path);
  } else {
    snprintf(url, sizeof url,
             "https://%s:%d/wt?%s=%s&X-Rbx-Close-Reason=utf8-v1",
             g_last_fqdn, g_last_port > 0 ? g_last_port : 443, key, caps);
  }
  fprintf(stderr, "[http] wt connect: %s\n", url);
  return wt_connect(url) ? 0 : -1;
}

// --------------------------------------------------------- gamejoin pre-join --
// The aef engine no longer issues gamejoin itself: the page's GameLaunch bundle
// does, then hands joinScript/joinTicket/jobId to WasmPlayer, which puts them
// into __wasmDevSettings.  The host does the same request natively here.
typedef struct {
  char* data;
  size_t len;
  size_t cap;
  int overflow;
} join_buf_t;

static size_t join_write(char* ptr, size_t size, size_t nmemb, void* userdata) {
  join_buf_t* b = (join_buf_t*)userdata;
  const size_t n = size * nmemb;
  if (n > b->cap || b->len > b->cap - n - 1) {
    b->overflow = 1;
    return 0;
  }
  memcpy(b->data + b->len, ptr, n);
  b->len += n;
  b->data[b->len] = 0;
  return n;
}

// Two independent UUIDv4s per attempt.  The join server keys the session by
// these, so a retry must not reuse them.
static void uuid4(char out[37]) {
  static unsigned seeded;
  if (!seeded) {
    seeded = (unsigned)time(NULL);
    srand(seeded);
  }
  unsigned char b[16];
  for (int i = 0; i < 16; i += 4) {
    unsigned r = (unsigned)rand();
    b[i] = (unsigned char)r;
    b[i + 1] = (unsigned char)(r >> 8);
    b[i + 2] = (unsigned char)(r >> 16);
    b[i + 3] = (unsigned char)(r >> 24);
  }
  b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
  b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
  snprintf(out, 37,
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-"
           "%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
           b[11], b[12], b[13], b[14], b[15]);
}

int weblox_http_prefetch_join(int64_t place, char** join_script,
                              char** join_ticket, char** job_id,
                              char** join_url) {
  if (join_script) *join_script = NULL;
  if (join_ticket) *join_ticket = NULL;
  if (job_id) *job_id = NULL;
  if (join_url) *join_url = NULL;
  const char* cookie = cookie_value();
  if (!cookie || !*cookie) {
    fprintf(stderr, "[http] gamejoin skipped: no WC_COOKIE_FILE\n");
    return -1;
  }

  for (int attempt = 0; attempt < 4; ++attempt) {
    char id1[37], id2[37];
    uuid4(id1);
    uuid4(id2);
    /* --job-id (WC_JOB_ID): join that server.  It goes to the
     * join-game-instance endpoint with `gameId`, the same request the site's
     * "join this server" button sends; without it the request is unchanged. */
    const char* want_job = getenv("WC_JOB_ID");
    char job_field[96] = "";
    if (want_job && *want_job) {
      int clean = strlen(want_job) <= 64;
      for (const char* c = want_job; clean && *c; ++c)
        clean = (*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f') ||
                (*c >= 'A' && *c <= 'F') || *c == '-';
      if (clean) snprintf(job_field, sizeof job_field, "\"gameId\":\"%s\",", want_job);
    }
    char body[640];
    int body_len = snprintf(
        body, sizeof body,
        "{\"placeId\":%lld,%s\"isTeleport\":false,"
        "\"gameJoinAttemptId\":\"%s\",\"browserTrackerId\":\"\","
        "\"playSessionId\":\"%s\",\"joinAttemptOrigin\":\"PlayButton\"}",
        (long long)place, job_field, id1, id2);
    if (body_len <= 0 || (size_t)body_len >= sizeof body) return -1;

    CURL* curl = http_direct_begin();
    if (!curl) return -1;
    if (getenv("WC_COOKIE_JAR")) {
      static int bootstrapped;
      if (!bootstrapped) {
        bootstrapped = 1;
        cookie_jar_bootstrap(cookie);
      }
      cookie_share_enable(curl);
    }
    struct curl_slist* list = NULL;
    size_t cn = strlen(cookie) + 40;
    char* cookie_hdr = (char*)malloc(cn);
    if (cookie_hdr) {
      if (!strncmp(cookie, ".ROBLOSECURITY=", 15))
        snprintf(cookie_hdr, cn, "Cookie: %s", cookie);
      else
        snprintf(cookie_hdr, cn, "Cookie: .ROBLOSECURITY=%s", cookie);
      list = curl_slist_append(list, cookie_hdr);
      free(cookie_hdr);
    }
    list = curl_slist_append(list, "Content-Type: application/json");
    list = curl_slist_append(list, "Accept: application/json");
    /* Web Play beta route allocation needs BOTH a browser UA and
     * `rbx-user-agent: Roblox/Web`.  With Roblox/WinInet the reply is status 2
     * but gameFqdn stays null; with Roblox/Darwin it is also null.  The page's
     * GameLaunch bundle is what adds rbx-user-agent; the browser supplies the
     * UA.  Keep both host-controlled and overridable. */
    {
      char ua[512];
      char rbx[160];
      snprintf(ua, sizeof ua, "User-Agent: %s", weblox_user_agent());
      snprintf(rbx, sizeof rbx, "rbx-user-agent: %s",
               weblox_rbx_user_agent());
      list = curl_slist_append(list, ua);
      list = curl_slist_append(list, rbx);
      fprintf(stderr, "[http] join UA=%.48s rbx=%.48s\n",
              weblox_user_agent(), weblox_rbx_user_agent());
    }
    list = curl_slist_append(list, "Origin: https://play.roblox.com");
    list = curl_slist_append(list, "Referer: https://play.roblox.com/");

    join_buf_t reply;
    reply.cap = 1u << 20;
    reply.len = 0;
    reply.overflow = 0;
    reply.data = (char*)malloc(reply.cap);
    if (!reply.data) {
      curl_slist_free_all(list);
      http_direct_end(curl);
      return -1;
    }
    reply.data[0] = 0;

    /* `/v1/join-game` is the matchmaking endpoint: for a full place it
     * answers status 2 with a queue jobId ("Waiting for an available
     * server").  `/v1/join-game-instance` allocates a fresh instance for
     * this attempt and answers with a real job.  WC_JOIN_PATH selects which
     * one to post; the default stays the path the 1ef page used. */
    const char* join_path = getenv("WC_JOIN_PATH");
    if (!join_path || !*join_path)
      join_path = job_field[0] ? "/v1/join-game-instance" : "/v1/join-game";
    char join_endpoint[160];
    snprintf(join_endpoint, sizeof join_endpoint,
             "https://gamejoin.roblox.com%s", join_path);
    curl_easy_setopt(curl, CURLOPT_URL, join_endpoint);
    fprintf(stderr, "[http] gamejoin path %s\n", join_path);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body_len);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, join_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    http_direct_end(curl);
    curl_slist_free_all(list);
    if (rc != CURLE_OK || reply.overflow || !reply.data) {
      fprintf(stderr, "[http] gamejoin attempt %d failed (%d)\n", attempt + 1,
              (int)rc);
      free(reply.data);
      continue;
    }

    size_t patched_len = 0;
    char* patched = patch_join(reply.data, reply.len, &patched_len);
    free(reply.data);
    if (!patched) {
      fprintf(stderr,
              "[http] gamejoin attempt %d: reply has no usable gameFqdn\n",
              attempt + 1);
      continue;
    }

    yyjson_doc* doc = yyjson_read(patched, patched_len, 0);
    free(patched);
    if (!doc) {
      fprintf(stderr, "[http] gamejoin attempt %d: patched reply is not JSON\n",
              attempt + 1);
      continue;
    }
    yyjson_val* root = yyjson_doc_get_root(doc);
    const int status = (int)yyjson_get_int(yyjson_obj_get(root, "status"));
    yyjson_val* js = yyjson_obj_get(root, "joinScript");
    /* 2026-12-02: `joinTicket` is an *object*, `{SerializedClientFields,
     * EncryptedServerFields}`, not the 0-2 B string the earlier builds
     * returned.  yyjson_get_str on it returns NULL, which is why the host used
     * to inject an empty ticket.  Keep the raw JSON text; prepare.c chooses
     * whether the engine sees an object or a JSON string. */
    yyjson_val* jt_val = yyjson_obj_get(root, "joinTicket");
    size_t jt_len = 0;
    char* jt_json = NULL;
    if (yyjson_is_str(jt_val))
      jt_json = dup_str(yyjson_get_str(jt_val));
    else if (yyjson_is_obj(jt_val) || yyjson_is_arr(jt_val))
      jt_json = yyjson_val_write(jt_val, 0, &jt_len);
    else
      jt_json = dup_str("");
    const char* job = yyjson_get_str(yyjson_obj_get(root, "jobId"));
    const char* ju = yyjson_get_str(yyjson_obj_get(root, "joinScriptUrl"));
    /* A queue reply carries a small integer jobId (the matchmaking position);
     * a real allocation carries the server's UUID.  Poll a queued reply
     * again rather than inject it: the engine shows "Waiting for an
     * available server" and never creates the NetworkClient. */
    if (status == 2 && job && *job && strlen(job) < 16 && attempt + 1 < 4) {
      fprintf(stderr, "[http] gamejoin queued jobId=%s, polling again\n",
              job);
      free(jt_json);
      yyjson_doc_free(doc);
      weblox_sleep_ms(750);
      continue;
    }
    if ((status == 2 || status == 1 || status == 0) && yyjson_is_obj(js) &&
        jt_json) {
      size_t js_len = 0;
      char* out_js = yyjson_val_write(js, 0, &js_len);
      char* out_jt = jt_json;
      jt_json = NULL; /* ownership moves to out_jt */
      char* out_job = dup_str(job ? job : "");
      char* out_ju = dup_str(ju ? ju : "");
      if (out_js && out_jt && out_job && out_ju) {
        if (join_script) *join_script = out_js;
        if (join_ticket) *join_ticket = out_jt;
        if (job_id) *job_id = out_job;
        if (join_url) *join_url = out_ju;
        fprintf(stderr,
                "[http] gamejoin status=2 http=%ld joinScript=%zu jobId=%d "
                "joinTicket=%zu joinScriptUrl=%zu fqdn=%s\n",
                code, js_len, job && *job, strlen(out_jt), ju ? strlen(ju) : 0,
                g_last_fqdn);
        yyjson_doc_free(doc);
        return 0;
      }
      free(out_js);
      free(out_jt);
      free(out_job);
      free(out_ju);
    }
    free(jt_json);
    fprintf(stderr, "[http] gamejoin status=%d http=%ld (attempt %d)\n", status,
            code, attempt + 1);
    yyjson_doc_free(doc);
  }
  return -1;
}

// ------------------------------------------------------------ shared GET ---
// Every host-side fetch goes through here, so the Roblox identity policy lives
// in one place: the Chrome UA on every request, and the cookie plus
// `rbx-user-agent`, Origin and Referer on Roblox hosts only.  Sending the
// session cookie to unrelated hosts would leak it; scoping it here matches the
// page's patchHeaders().
int weblox_http_get(const char* url, size_t max_bytes, char** out,
                    size_t* out_len) {
  *out = NULL;
  *out_len = 0;
  if (!url || !*url) return -1;
  const double started = now_ms();
  struct curl_slist* list = NULL;
  const int roblox = host_is(url, "roblox.com") || strstr(url, ".roblox.com") ||
                     host_is(url, "rbxcdn.com") || strstr(url, ".rbxcdn.com");
  if (roblox) {
    const char* cookie = cookie_value();
    if (cookie && *cookie) {
      size_t n = strlen(cookie) + 40;
      char* header = (char*)malloc(n);
      if (header) {
        if (!strncmp(cookie, ".ROBLOSECURITY=", 15))
          snprintf(header, n, "Cookie: %s", cookie);
        else
          snprintf(header, n, "Cookie: .ROBLOSECURITY=%s", cookie);
        struct curl_slist* next = curl_slist_append(list, header);
        free(header);
        if (next) list = next;
      }
    }
    char rbx[160];
    snprintf(rbx, sizeof rbx, "rbx-user-agent: %s", weblox_rbx_user_agent());
    struct curl_slist* next = curl_slist_append(list, rbx);
    if (next) list = next;
    next = curl_slist_append(list, "Origin: https://www.roblox.com");
    if (next) list = next;
    next = curl_slist_append(list, "Referer: https://www.roblox.com/");
    if (next) list = next;
  }
  http_job* job = http_job_create(url, "GET", list, NULL, 0,
                                  max_bytes ? max_bytes : MAX_BODY, 0, 1);
  if (!job) {
    fprintf(stderr, "[http] GET %s: job create failed\n", url);
    return -1;
  }
  http_job_submit(job);
  http_job_wait(job);
  if (job->rc != CURLE_OK || job->out.overflow || !job->out.data) {
    fprintf(stderr, "[http] GET %s failed (%d)\n", url, (int)job->rc);
    http_job_unlink(job);
    http_job_free(job);
    return -1;
  }
  fprintf(stderr, "[http] GET %s -> %zu bytes in %.0f ms\n", url,
          job->out.len, now_ms() - started);
  *out = job->out.data;
  *out_len = job->out.len;
  job->out.data = NULL;
  http_job_unlink(job);
  http_job_free(job);
  return 0;
}

// The browser resolves the account id from /v1/users/authenticated before it
// creates the engine (`WasmPlayer.js`'s `ln`).  GameJoinV2 needs the same
// binding: without it the engine stays at "Waiting for an available server"
// and never issues its own gamejoin fetch.
int weblox_http_authenticated_user_id(int64_t* out) {
  if (out) *out = 0;
  char* body = NULL;
  size_t len = 0;
  if (weblox_http_get("https://users.roblox.com/v1/users/authenticated",
                      65536, &body, &len) != 0)
    return -1;
  yyjson_doc* doc = yyjson_read(body, len, 0);
  free(body);
  if (!doc) return -1;
  yyjson_val* id = yyjson_obj_get(yyjson_doc_get_root(doc), "id");
  const int64_t value = yyjson_is_int(id) ? (int64_t)yyjson_get_sint(id) : 0;
  yyjson_doc_free(doc);
  if (out) *out = value;
  if (value <= 0) fprintf(stderr, "[http] authenticated user id missing\n");
  return value > 0 ? 0 : -1;
}

// ------------------------------------------------------------ header list --
static int add_header(struct curl_slist** list, char* text, char** owned,
                      int* owned_count) {
  struct curl_slist* next = curl_slist_append(*list, text);
  if (!next) {
    free(text);
    return 0;
  }
  *list = next;
  owned[*owned_count] = text;
  ++*owned_count;
  return 1;
}

// --------------------------------------------------------------- imports ---
// Publish a finished response the way an XHR completion does: fill the fetch
// object, keep the header text, and queue the guest's callbacks.  Shared by
// the network path and the disk-cache hit so both look identical to the guest.
static void finish_fetch(u32 fetch, u32 data, size_t len, long code,
                         const char* headers, u32 cb_ready, u32 cb_ok,
                         u32 cb_err) {
  guest_put_u32(fetch + FETCH_DATA, data);
  guest_put_u64(fetch + FETCH_NUM_BYTES, len);
  guest_put_u64(fetch + FETCH_DATA_OFFSET, 0);
  guest_put_u64(fetch + FETCH_TOTAL, len);
  put_u16(fetch + FETCH_READY_STATE, 4);
  put_u16(fetch + FETCH_STATUS,
          (u16)((code > 0 && code <= 65535) ? code : 0));
  unsigned char* status_text = guest_ptr(fetch + FETCH_STATUS_TEXT,
                                         STATUS_TEXT_CAP);
  if (status_text)
    snprintf((char*)status_text, STATUS_TEXT_CAP, "%s",
             code == 200 ? "OK" : code ? "Error" : "NetworkError");
  hdr_set(fetch, headers);
  cb_push(fetch, cb_ready);
  cb_push(fetch, (code >= 200 && code < 300) ? cb_ok : cb_err);
}

/* Run on the thread that filed each job.  A finished start_fetch job becomes a
 * guest fetch object here (guest allocator, header table and completion ring
 * are all thread-local); a finished blocking GET belongs to a fibre that is
 * parked inside weblox_http_get(), so resume that fibre and let it copy the
 * bytes.  Jobs still in flight, or owned by a blocking waiter, are untouched. */
static int http_finish_jobs(w2c_WebClient* inst) {
  int did = 0;
  int budget = HTTP_FINISH_BUDGET;
  http_job* job = g_jobs;
  while (job && budget > 0) {
    http_job* next = job->next;
    int done;
    job_lock();
    done = job->done;
    job_unlock();
    if (!done) {
      job = next;
      continue;
    }
    if (job->canceled) {
      http_job_unlink(job);
      http_job_free(job);
      did = 1;
      --budget;
      job = next;
      continue;
    }
    if (job->fetch) {
      http_job_unlink(job);
      if (guest_ptr(job->fetch, FETCH_ATTR + ATTR_SIZE + 4)) {
        if (job->is_join && job->code >= 200 && job->code < 300 &&
            job->out.data) {
          size_t patched_len = 0;
          char* patched = patch_join(job->out.data, job->out.len, &patched_len);
          if (patched) {
            free(job->out.data);
            job->out.data = patched;
            job->out.len = patched_len;
            fprintf(stderr, "[http] injected gameFqdn %s\n", g_last_fqdn);
          }
        }
        if (job->out.data && job->code == 200 &&
            str_equal_ci(job->method, "GET"))
          weblox_fetch_cache_put(job->url, job->out.data, job->out.len,
                                 job->resp_headers.data);
        long code = job->code;
        if (job->rc != CURLE_OK && !job->out.data) code = 0;
        u32 data = 0;
        /* This runs on the thread that filed the fetch (usually the engine's
         * HTTP worker): allocate with that thread's instance, not main's. */
        w2c_WebClient* owner = inst ? inst : weblox_current_instance();
        if (job->out.data && job->out.len && owner) {
          data = w2c_WebClient_malloc(owner, (u32)job->out.len);
          if (data) {
            unsigned char* dst = guest_ptr(data, job->out.len);
            if (dst)
              memcpy(dst, job->out.data, job->out.len);
            else
              data = 0;
          }
        }
        if (code >= 200 && code < 400)
          atomic_fetch_add(&g_http_ok, 1);
        else
          atomic_fetch_add(&g_http_failed, 1);
        if (job->rc != CURLE_OK)
          fprintf(stderr,
                  "[http] -> %ld %zu bytes in %.0f ms (curl error %d: %s, "
                  "%d retries) %s\n",
                  code, job->out.len, now_ms() - job->started_ms,
                  (int)job->rc, curl_easy_strerror(job->rc), job->retries,
                  job->url);
        else if (weblox_trace() || code < 200 || code >= 300)
          fprintf(stderr, "[http] -> %ld %zu bytes in %.0f ms\n", code,
                  job->out.len, now_ms() - job->started_ms);
        finish_fetch(job->fetch, data, job->out.data ? job->out.len : 0, code,
                     job->resp_headers.data, job->cb_ready, job->cb_ok,
                     job->cb_err);
        did = 1;
        --budget;
      } else {
        fprintf(stderr, "[http] dropping completion for stale fetch %u\n",
                job->fetch);
        --budget;
      }
      http_job_free(job);
      job = next;
      continue;
    }
    if (job->parked) {
      http_job_unlink(job);
      job->parked = 0;
#ifdef WEBLOX_HAVE_SDL3
      weblox_fiber_resume_parked(job->fiber, 0);
#endif
      did = 1;
      --budget;
      job = next;
      continue;
    }
    job = next;
  }
  return did;
}

void w2c_env_emscripten_start_fetch(struct w2c_env* env, u32 fetch) {
  (void)env;
  u32 attr = fetch + FETCH_ATTR;
  if (!guest_ptr(fetch, FETCH_ATTR + ATTR_SIZE + 4)) {
    fprintf(stderr, "[http] invalid fetch object %u\n", fetch);
    return;
  }
  const char* url = guest_str(gu32(fetch + FETCH_URL));
  const char* method = guest_str(attr + ATTR_METHOD);
  if (!method || !*method) method = "GET";
  u32 cb_ready = gu32(attr + ATTR_ONREADYSTATECHANGE);
  u32 cb_ok = gu32(attr + ATTR_ONSUCCESS);
  u32 cb_err = gu32(attr + ATTR_ONERROR);

  if (!*url) {
    fprintf(stderr, "[http] empty URL for fetch %u\n", fetch);
    hdr_set(fetch, NULL);
    cb_push(fetch, cb_err);
    return;
  }
  if (weblox_trace()) fprintf(stderr, "[http] %s %s\n", method, url);

  int is_join = host_is(url, "gamejoin.roblox.com") && strstr(url, "/join");
  int roblox = host_is(url, "roblox.com") || strstr(url, ".roblox.com");

  // Chrome answers a repeat GET from its HTTP cache; serve the same bodies
  // from the mirror instead of re-downloading every texture and mesh.
  if (str_equal_ci(method, "GET")) {
    u32 cached_data = 0;
    u32 cached_len = 0;
    if (weblox_fetch_cache_get(url, &cached_data, &cached_len)) {
      char* cached_headers = weblox_fetch_cache_headers(url);
      if (weblox_trace()) fprintf(stderr, "[http] disk hit %u bytes %s\n", cached_len, url);
      finish_fetch(fetch, cached_data, cached_len, 200, cached_headers,
                   cb_ready, cb_ok, cb_err);
      free(cached_headers);
      return;
    }
  }

  struct curl_slist* list = NULL;
  char* owned[MAX_GHDRS + 8];
  int owned_count = 0;
  const char* cookie = cookie_value();

#define ADD_OWNED(TEXT) \
  do { \
    char* owned_text_ = dup_str(TEXT); \
    if (owned_text_ && owned_count < (int)(sizeof owned / sizeof *owned)) \
      add_header(&list, owned_text_, owned, &owned_count); \
    else free(owned_text_); \
  } while (0)

  if (roblox && *cookie) {
    size_t n = strlen(cookie) + 40;
    char* header = (char*)malloc(n);
    if (header) {
      if (!strncmp(cookie, ".ROBLOSECURITY=", 15))
        snprintf(header, n, "Cookie: %s", cookie);
      else
        snprintf(header, n, "Cookie: .ROBLOSECURITY=%s", cookie);
      if (owned_count < (int)(sizeof owned / sizeof *owned))
        add_header(&list, header, owned, &owned_count);
      else
        free(header);
    }
  }
  if (is_join) {
    // Web Play beta: `Roblox/Web` is the only identity that gets a real
    // gameFqdn for a public place.  `Roblox/Darwin` still returns status 2 but
    // a null gameFqdn; no rbx-user-agent at all returns status 12.
    {
      char rbx[160];
      snprintf(rbx, sizeof rbx, "rbx-user-agent: %s",
               weblox_rbx_user_agent());
      ADD_OWNED(rbx);
    }
    ADD_OWNED("Origin: https://play.roblox.com");
    ADD_OWNED("Referer: https://play.roblox.com/");
  }

  u32 hp = gu32(attr + ATTR_HEADERS);
  for (u32 p = hp, count = 0; p && count < MAX_GHDRS;
       p += HEADER_PAIR_STRIDE, ++count) {
    if (!guest_ptr(p, 8)) break;
    u32 namep = gu32(p);
    u32 valp = gu32(p + 4);
    if (!namep) break;
    const char* name = guest_str(namep);
    const char* value = valp ? guest_str(valp) : "";
    if (!*name) break;
    if (is_join && str_equal_ci(name, "rbx-user-agent")) continue;
    if (roblox && str_equal_ci(name, "cookie")) continue;
    /* fetch() forbids a script from setting User-Agent; the browser supplies
     * the global one.  Ignore a guest header here for the same reason. */
    if (str_equal_ci(name, "user-agent")) continue;
    size_t n = strlen(name) + strlen(value) + 3;
    char* header = (char*)malloc(n);
    if (!header) break;
    snprintf(header, n, "%s: %s", name, value);
    if (owned_count < (int)(sizeof owned / sizeof *owned)) {
      add_header(&list, header, owned, &owned_count);
    } else {
      free(header);
      break;
    }
  }
#undef ADD_OWNED

  u32 bodyp = gu32(attr + ATTR_BODY);
  u32 bodylen = gu32(attr + ATTR_SIZE);
  const unsigned char* bytes = NULL;
  if (bodyp && bodylen) {
    bytes = guest_ptr(bodyp, bodylen);
    if (!bytes)
      fprintf(stderr, "[http] invalid request body %u/%u\n", bodyp, bodylen);
  }

  http_job* job = http_job_create(url, method, list, bytes,
                                  bytes ? (size_t)bodylen : 0, MAX_BODY, 1, 0);
  for (int i = 0; i < owned_count; ++i) free(owned[i]);
  if (!job) {
    fprintf(stderr, "[http] fetch job create failed\n");
    hdr_set(fetch, NULL);
    cb_push(fetch, cb_err);
    return;
  }
  job->fetch = fetch;
  job->cb_ready = cb_ready;
  job->cb_ok = cb_ok;
  job->cb_err = cb_err;
  job->is_join = is_join;
  // XHR never invokes its handlers inline.  The I/O thread performs the
  // transfer; weblox_http_pump() finishes it on this thread, which owns the
  // guest fetch object, the header table and the completion ring.
  http_job_submit(job);
}

void w2c_env_emscripten_fetch_free(struct w2c_env* env, u32 fetch) {
  (void)env;
  hdr_set(fetch, NULL);
  http_job_cancel(fetch);
  weblox_http_drop(fetch);
}

u32 w2c_env_0x5Femscripten_fetch_get_response_headers_length(struct w2c_env* env,
                                                             u32 fetch) {
  (void)env;
  const char* text = hdr_get(fetch);
  return text ? (u32)strlen(text) : 0;
}

u32 w2c_env_0x5Femscripten_fetch_get_response_headers(struct w2c_env* env,
                                                      u32 fetch, u32 dst,
                                                      u32 cap) {
  (void)env;
  const char* text = hdr_get(fetch);
  if (!text) return 0;
  size_t n = strlen(text);
  if (n > cap) n = cap;
  unsigned char* out = guest_ptr(dst, n);
  if (!out) return 0;
  memcpy(out, text, n);
  return (u32)n;
}

u32 w2c_env_0x5F_syscall_getegid32(struct w2c_env* env) {
  (void)env;
  return 0;
}
u32 w2c_env_0x5F_syscall_geteuid32(struct w2c_env* env) {
  (void)env;
  return 0;
}
u32 w2c_env_0x5F_syscall_getgid32(struct w2c_env* env) {
  (void)env;
  return 0;
}
u32 w2c_env_0x5F_syscall_getuid32(struct w2c_env* env) {
  (void)env;
  return 0;
}
