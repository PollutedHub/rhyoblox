// Emscripten WebSocket imports.  libcurl owns the TCP/TLS transport and the
// RFC 6455 framing, so this works on Linux, macOS and Windows without a
// socket/Winsock split.  Callbacks are invoked through the engine's exported
// funcref table, with the same event layouts the browser implementation uses.
//
// The handshake is driven by curl_multi_perform from the host frame pump, so a
// slow server cannot stall the main loop.  All sockets live on the main thread.
#include "host.h"
#include "guest.h"
#include "websocket.h"
#include "fibers.h"
#include "abort_debug.h"
#include "http.h"
#include "ua.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(WEBLOX_USE_HTTP)
#include <curl/curl.h>
#if LIBCURL_VERSION_NUM >= 0x075600
#define WEBLOX_HAVE_WS 1
#endif
#endif

#ifndef WEBLOX_HAVE_WS
#define WEBLOX_HAVE_WS 0
#endif

#define WS_MAX 32
#define WS_MSG_MAX (1024u * 1024u)

typedef struct {
  CURL* easy;
  char* url;
  struct curl_slist* headers;
  u32 onopen, onerror, onclose, onmessage;
  u32 user_open, user_error, user_close, user_message;
  u32 handle; /* value the engine passed back to the callback */
  u32 gen;    /* changes every time the slot is (re)used; see alive() */
  int state; /* 0 free, 1 connecting, 2 open, 3 closing */
  int fake;  /* WC_WS_FAKE diagnostic: open without curl */
  int fake_opened;
  int added;
  unsigned char* msg;
  size_t msg_len;
  int msg_text;
} ws_t;

static ws_t g_ws[WS_MAX];
static u32 g_ws_gen;

/* Every engine callback can re-enter this file: SignalR deletes the socket
 * from onclose/onerror and may open a new one (it reconnects when the server
 * says allowReconnect), and that new socket takes the first free slot, which
 * is usually the one being torn down.  After a callback returns, the slot is
 * only still ours if it is in use and its generation did not change. */
static int alive(const ws_t* w, u32 gen) { return w->state && w->gen == gen; }
#if WEBLOX_HAVE_WS
static CURLM* g_multi;
#endif

// strdup is POSIX; MSVC calls it _strdup.  Keep one portable copy.
static char* dup_string(const char* s) {
  size_t n = strlen(s) + 1;
  char* p = (char*)malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

static ws_t* get_socket(u32 handle) {
  if (!handle || handle > WS_MAX) return NULL;
  ws_t* w = &g_ws[handle - 1];
  return w->state ? w : NULL;
}

static u32 invoke(u32 callback, u32 user, u32 event) {
  if (!callback || !weblox_instance) return 0;
  wasm_rt_funcref_table_t* table =
      w2c_WebClient_0x5F_indirect_function_table(weblox_instance);
  if (!table || callback >= table->size) return 0;
  wasm_rt_funcref_t fn = table->data[callback];
  if (!fn.func) return 0;
  typedef u32 (*cb_t)(void*, int, u32, u32);
  fprintf(stderr, "[ws] invoke cb=%u g3=%u main=%d\n", callback,
          weblox_instance ? weblox_instance->w2c_g3 : 0,
          weblox_fiber_on_main_thread());
  /* Install a handler for this call only and put the caller's back after:
   * leaving this frame's buffer installed (as before) meant the next trap on
   * the thread longjmped into a frame that had already returned, which
   * Windows kills with STATUS_BAD_STACK (0xC0000028). */
  weblox_runtime_state saved;
  weblox_runtime_capture(&saved);
  u32 r = 0;
  wasm_rt_trap_t caught = wasm_rt_impl_try();
  if (caught == WASM_RT_TRAP_NONE) {
    r = ((cb_t)fn.func)(fn.module_instance, 0, event, user);
  } else {
    fprintf(stderr, "[ws] callback trapped: %s\n", wasm_rt_strerror(caught));
  }
  weblox_runtime_restore(&saved);
  fflush(stdout);
  return r;
}

static u32 alloc_event(u32 size) {
  if (!weblox_instance) return 0;
  u32 p = w2c_WebClient_malloc(weblox_instance, size);
  if (p) memset(guest_ptr(p, size), 0, size);
  return p;
}

static void free_event(u32 p) {
  if (p && weblox_instance) w2c_WebClient_free(weblox_instance, p);
}

static void cleanup(ws_t* w) {
#if WEBLOX_HAVE_WS
  /* A fake (WC_WS_FAKE) socket has no easy handle but still owns the slot. */
  if (w->easy) {
    if (w->added && g_multi) curl_multi_remove_handle(g_multi, w->easy);
    curl_easy_cleanup(w->easy);
  }
#endif
  free(w->url);
  free(w->msg);
#if WEBLOX_HAVE_WS
  if (w->headers) curl_slist_free_all(w->headers);
#endif
  memset(w, 0, sizeof *w);
}

/* Every callback receives the same 520-byte EmscriptenWebSocketEvent union the
 * glue keeps in `ie.socketEvent`, with the socket handle in the first word:
 * the glue writes `p[socketEvent>>>2]=e` before each dispatch.  Without that
 * word the engine cannot match an event to its socket and ignores the open,
 * so it never sends the SignalR handshake (measured on the userhub socket). */
static u32 alloc_socket_event(ws_t* w) {
  u32 ev = alloc_event(520);
  if (ev) {
    unsigned char* p = guest_ptr(ev, 4);
    if (p) memcpy(p, &w->handle, 4);
  }
  return ev;
}

static void fire_error(ws_t* w) {
  u32 ev = alloc_socket_event(w);
  invoke(w->onerror, w->user_error, ev);
  free_event(ev);
}

static void fire_close(ws_t* w, int was_clean, unsigned code, const char* reason) {
  u32 ev = alloc_socket_event(w);
  if (!ev) return;
  unsigned char* p = guest_ptr(ev, 520);
  if (p) {
    p[4] = (unsigned char)(was_clean != 0);
    p[6] = (unsigned char)(code & 0xff);
    p[7] = (unsigned char)((code >> 8) & 0xff);
    if (reason) {
      size_t n = strlen(reason);
      if (n > 511) n = 511;
      memcpy(p + 8, reason, n);
      p[8 + n] = 0;
    }
  }
  invoke(w->onclose, w->user_close, ev);
  free_event(ev);
}

// SignalR frames carry the join/matchmaking state; a silent drop here looks
// exactly like a server that never assigns one.  Print the frame shape and a
// short printable preview (the protocol is JSON plus 0x1e terminators).
static void log_message(ws_t* w) {
  char preview[81];
  size_t n = 0;
  for (size_t i = 0; i < w->msg_len && n < sizeof preview - 1; ++i) {
    unsigned char c = w->msg[i];
    preview[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
  }
  preview[n] = 0;
  fprintf(stderr, "[ws] message %zu B text=%d \"%s\"\n", w->msg_len,
          w->msg_text, preview);
}

static int deliver_message(ws_t* w) {
  const u32 gen = w->gen;
  log_message(w);
  u32 ev = alloc_socket_event(w);
  if (!ev) {
    w->msg_len = 0;
    return 1;
  }
  u32 payload = 0;
  size_t len = w->msg_len + (w->msg_text ? 1 : 0);
  if (len && weblox_instance) {
    payload = w2c_WebClient_malloc(weblox_instance, (u32)len);
    if (payload) {
      unsigned char* dst = guest_ptr(payload, (u32)len);
      if (dst) {
        memcpy(dst, w->msg, w->msg_len);
        if (w->msg_text) dst[w->msg_len] = 0;
      }
    }
  }
  unsigned char* ep = guest_ptr(ev, 16);
  if (ep) {
    memcpy(ep + 4, &payload, 4);
    u32 n = (u32)len;
    memcpy(ep + 8, &n, 4);
    ep[12] = (unsigned char)(w->msg_text != 0);
  }
  invoke(w->onmessage, w->user_message, ev);
  if (payload && weblox_instance) w2c_WebClient_free(weblox_instance, payload);
  free_event(ev);
  /* The handler may have deleted this socket (its buffers are freed) or a
   * new socket may now own the slot: touch nothing in either case. */
  if (!alive(w, gen)) return 0;
  w->msg_len = 0;
  w->msg_text = 0;
  return 1;
}

/* 1: buffered/delivered, 0: error (caller reports it), -1: the socket was
 * deleted or replaced by the message handler (caller must stop using it). */
static int append_message(ws_t* w, const void* data, size_t len, int text,
                          int fin) {
  if (w->msg_len + len > WS_MSG_MAX) {
    w->msg_len = 0;
    return 0;
  }
  if (!w->msg_len) w->msg_text = text;
  unsigned char* p = realloc(w->msg, w->msg_len + len);
  if (!p) return 0;
  w->msg = p;
  memcpy(w->msg + w->msg_len, data, len);
  w->msg_len += len;
  if (fin && !deliver_message(w)) return -1;
  return 1;
}

u32 w2c_env_emscripten_websocket_new(struct w2c_env* env, u32 attrs) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_websocket_new",
                           (u64)(uintptr_t)env, (u64)attrs);
  (void)env;
#if !WEBLOX_HAVE_WS
  (void)attrs;
  return (u32)-1;
#else
  // Diagnostic: the Deno client's realtime socket fails immediately
  // (`WebSocket error`) and the engine still joins, while the C host's socket
  // completes the upgrade and the engine then waits 16 s for a SignalR
  // handshake that never arrives.  WC_WS_FAIL=1 reproduces the oracle's
  // failure mode to see whether the stalled socket is what holds up the join.
  if (getenv("WC_WS_FAIL")) {
    (void)attrs;
    return (u32)-1;
  }
  const unsigned char* p = guest_ptr(attrs, 8);
  if (!p) return (u32)-5;
  u32 url_ptr = 0, proto_ptr = 0;
  memcpy(&url_ptr, p, 4);
  memcpy(&proto_ptr, p + 4, 4);
  if (!url_ptr) return (u32)-5;
  const char* url = guest_str(url_ptr);
  if (!*url) return (u32)-5;
  fprintf(stderr, "[ws] new %s on_main=%d\n", url,
          weblox_fiber_on_main_thread());

  int slot = -1;
  for (int i = 0; i < WS_MAX; ++i)
    if (!g_ws[i].state) {
      slot = i;
      break;
    }
  if (slot < 0) return (u32)-1;

  ws_t* w = &g_ws[slot];
  memset(w, 0, sizeof *w);
  w->handle = (u32)(slot + 1);
  if (++g_ws_gen == 0) ++g_ws_gen;
  w->gen = g_ws_gen;
  if (getenv("WC_WS_FAKE")) {
    w->fake = 1;
    w->state = 2;
    return (u32)(slot + 1);
  }
  w->easy = curl_easy_init();
  if (!w->easy) return (u32)-1;
  /* The browser supplies the UA on the upgrade request; curl must not send
   * its own `curl/x.y` string. */
  curl_easy_setopt(w->easy, CURLOPT_USERAGENT, weblox_user_agent());
  w->url = dup_string(url);
  if (!w->url) {
    cleanup(w);
    return (u32)-1;
  }
  if (proto_ptr) {
    char header[512];
    snprintf(header, sizeof header, "Sec-WebSocket-Protocol: %s",
             guest_str(proto_ptr));
    w->headers = curl_slist_append(NULL, header);
  }
  // A browser WebSocket upgrade carries the page's credentials: the cookie
  // jar and the page's Origin.  Measured 2026-12-03 against the SignalR hub:
  // without them the upgrade is answered 401 and curl reports error 22
  // (CURLE_HTTP_RETURNED_ERROR), so the engine never gets a realtime
  // session.
  if (strstr(url, ".roblox.com") || strstr(url, ".rbxcdn.com")) {
    const char* jar = weblox_http_cookie();
    if (jar && *jar) {
      size_t n = strlen(jar) + 40;
      char* text = (char*)malloc(n);
      if (text) {
        if (!strncmp(jar, ".ROBLOSECURITY=", 15))
          snprintf(text, n, "Cookie: %s", jar);
        else
          snprintf(text, n, "Cookie: .ROBLOSECURITY=%s", jar);
        struct curl_slist* next = curl_slist_append(w->headers, text);
        if (next) w->headers = next;
        free(text);
      }
    }
    struct curl_slist* next = curl_slist_append(w->headers, "Origin: https://play.roblox.com");
    if (next) w->headers = next;
    next = curl_slist_append(w->headers, "Referer: https://play.roblox.com/");
    if (next) w->headers = next;
  }
  if (w->headers) curl_easy_setopt(w->easy, CURLOPT_HTTPHEADER, w->headers);
  curl_easy_setopt(w->easy, CURLOPT_URL, w->url);
  curl_easy_setopt(w->easy, CURLOPT_CONNECT_ONLY, 2L);
  curl_easy_setopt(w->easy, CURLOPT_NOSIGNAL, 1L);
  w->state = 1;
  return (u32)(slot + 1);
#endif
}

u32 w2c_env_emscripten_websocket_send_binary(struct w2c_env* env, u32 socket,
                                             u32 ptr, u32 len) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_websocket_send_binary",
                           (u64)(uintptr_t)env, (u64)socket, (u64)ptr,
                           (u64)len);
  (void)env;
  ws_t* w = get_socket(socket);
  if (!w || w->state != 2) return (u32)-3;
  const void* data = guest_ptr(ptr, len);
  if (!data && len) return (u32)-3;
  fprintf(stderr, "[ws] send-binary %u B\n", len);
#if WEBLOX_HAVE_WS
  size_t off = 0;
  while (off < len) {
    size_t sent = 0;
    CURLcode rc = curl_ws_send(w->easy, (const char*)data + off, len - off,
                               &sent, 0, CURLWS_BINARY);
    if (rc != CURLE_OK || !sent) return (u32)-3;
    off += sent;
  }
#endif
  return 0;
}

u32 w2c_env_emscripten_websocket_send_utf8_text(struct w2c_env* env,
                                                u32 socket, u32 ptr) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_websocket_send_utf8_text",
                           (u64)(uintptr_t)env, (u64)socket, (u64)ptr);
  (void)env;
  ws_t* w = get_socket(socket);
  if (!w || w->state != 2) return (u32)-3;
  const char* text = guest_str(ptr);
  size_t len = strlen(text);
  {
    char preview[81];
    size_t n = 0;
    for (size_t i = 0; i < len && n < sizeof preview - 1; ++i) {
      unsigned char c = (unsigned char)text[i];
      preview[n++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
    preview[n] = 0;
    fprintf(stderr, "[ws] send %zu B \"%s\"\n", len, preview);
  }
#if WEBLOX_HAVE_WS
  size_t off = 0;
  while (off < len) {
    size_t sent = 0;
    CURLcode rc = curl_ws_send(w->easy, text + off, len - off, &sent, 0,
                               CURLWS_TEXT);
    if (rc != CURLE_OK || !sent) return (u32)-3;
    off += sent;
  }
#else
  (void)len;
#endif
  return 0;
}

u32 w2c_env_emscripten_websocket_close(struct w2c_env* env, u32 socket,
                                       u32 code, u32 reason_ptr) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_websocket_close",
                           (u64)(uintptr_t)env, (u64)socket, (u64)code,
                           (u64)reason_ptr);
  (void)env;
  ws_t* w = get_socket(socket);
  if (!w) return (u32)-3;
#if WEBLOX_HAVE_WS
  unsigned char payload[125];
  size_t n = 0;
  if (code) {
    payload[0] = (unsigned char)((code >> 8) & 0xff);
    payload[1] = (unsigned char)(code & 0xff);
    n = 2;
    const char* reason = reason_ptr ? guest_str(reason_ptr) : "";
    size_t rn = strlen(reason);
    if (rn > sizeof payload - 2) rn = sizeof payload - 2;
    memcpy(payload + 2, reason, rn);
    n += rn;
  }
  size_t sent = 0;
  curl_ws_send(w->easy, payload, n, &sent, 0, CURLWS_CLOSE);
#endif
  w->state = 3;
  return 0;
}

u32 w2c_env_emscripten_websocket_delete(struct w2c_env* env, u32 socket) {
  WEBLOX_IMPORT_TRACE_CALL("w2c_env_emscripten_websocket_delete",
                           (u64)(uintptr_t)env, (u64)socket);
  (void)env;
  ws_t* w = get_socket(socket);
  if (!w) return (u32)-3;
  cleanup(w);
  return 0;
}

#define WS_SETTER(name, field, user_field)                                    \
  u32 w2c_env_##name(struct w2c_env* env, u32 socket, u32 user, u32 callback,  \
                     u32 thread) {                                            \
    WEBLOX_IMPORT_TRACE_CALL("w2c_env_" #name, (u64)(uintptr_t)env,            \
                             (u64)socket, (u64)user, (u64)callback,            \
                             (u64)thread);                                     \
    (void)env;                                                                 \
    (void)thread;                                                              \
    ws_t* w = get_socket(socket);                                              \
    fprintf(stderr, "[ws] set " #name " socket=%u thread=%u on_main=%d\n",    \
            socket, thread, weblox_fiber_on_main_thread());                   \
    if (!w) return (u32)-3;                                                    \
    w->field = callback;                                                       \
    w->user_field = user;                                                      \
    return 0;                                                                  \
  }

WS_SETTER(emscripten_websocket_set_onopen_callback_on_thread, onopen, user_open)
WS_SETTER(emscripten_websocket_set_onerror_callback_on_thread, onerror, user_error)
WS_SETTER(emscripten_websocket_set_onclose_callback_on_thread, onclose, user_close)
WS_SETTER(emscripten_websocket_set_onmessage_callback_on_thread, onmessage, user_message)

void weblox_websocket_pump(void) {
#if !WEBLOX_HAVE_WS
  return;
#else
  if (!g_multi) g_multi = curl_multi_init();
  if (!g_multi) return;

  for (int i = 0; i < WS_MAX; ++i) {
    ws_t* w = &g_ws[i];
    if (!w->fake || w->fake_opened || w->state != 2) continue;
    w->fake_opened = 1;
    fprintf(stderr, "[ws] fake-open %s\n", w->url ? w->url : "(null)");
    u32 ev = alloc_socket_event(w);
    invoke(w->onopen, w->user_open, ev);
    free_event(ev);
  }

  int connecting = 0;
  for (int i = 0; i < WS_MAX; ++i) {
    ws_t* w = &g_ws[i];
    if (w->state == 1 && !w->added) {
      if (curl_multi_add_handle(g_multi, w->easy) == CURLM_OK) w->added = 1;
    }
    if (w->state == 1) ++connecting;
  }

  if (connecting) {
    int running = 0;
    curl_multi_perform(g_multi, &running);
    CURLMsg* msg;
    int left = 0;
    while ((msg = curl_multi_info_read(g_multi, &left))) {
      if (msg->msg != CURLMSG_DONE) continue;
      /* `msg` does not survive curl_multi_remove_handle: copy it first. */
      CURL* const done_easy = msg->easy_handle;
      const CURLcode result = msg->data.result;
      for (int i = 0; i < WS_MAX; ++i) {
        ws_t* w = &g_ws[i];
        if (w->easy != done_easy) continue;
        if (result != CURLE_OK) {
          curl_multi_remove_handle(g_multi, w->easy);
          w->added = 0;
        }
        // A successful CONNECT_ONLY=2 handle must stay attached to the multi:
        // removing it detaches data->conn, and curl_ws_recv then answers
        // CURLE_BAD_FUNCTION_ARGUMENT (43) on its very first call.  Measured
        // with libcurl 8.14.1; cleanup() removes it when the socket is freed.
        if (result == CURLE_OK) {
          w->state = 2;
          fprintf(stderr, "[ws] open %s (open=%u msg=%u err=%u close=%u)\n",
                  w->url ? w->url : "(null)", w->onopen, w->onmessage,
                  w->onerror, w->onclose);
          u32 ev = alloc_socket_event(w);
          invoke(w->onopen, w->user_open, ev);
          free_event(ev);
        } else {
          /* Stay addressable while onerror runs (the engine deletes the
           * socket from it); only clean up if nobody did, and never clean up
           * a new socket that reused the slot. */
          w->state = 3;
          const u32 gen = w->gen;
          long http = 0;
          curl_easy_getinfo(w->easy, CURLINFO_RESPONSE_CODE, &http);
          fprintf(stderr, "[ws] error %d (http %ld) %s\n",
                  (int)result, http, w->url ? w->url : "(null)");
          fire_error(w);
          if (alive(w, gen)) cleanup(w);
        }
        break;
      }
    }
  }

  for (int i = 0; i < WS_MAX; ++i) {
    ws_t* w = &g_ws[i];
    if (w->state != 2 && w->state != 3) continue;
    const u32 gen = w->gen;
    char buf[16384];
    while (alive(w, gen)) {
      size_t got = 0;
      const struct curl_ws_frame* meta = NULL;
      CURLcode rc = curl_ws_recv(w->easy, buf, sizeof buf, &got, &meta);
      if (rc == CURLE_AGAIN) break;
      if (rc != CURLE_OK) {
        fprintf(stderr, "[ws] recv error %d (%s)\n", (int)rc,
                curl_easy_strerror(rc));
        fire_error(w);
        if (alive(w, gen)) cleanup(w);
        break;
      }
      if (!meta) break;
      if (meta->flags & CURLWS_CLOSE) {
        unsigned code = 0;
        char reason[512] = {0};
        if (got >= 2) {
          code = (unsigned)((unsigned char)buf[0] << 8) |
                 (unsigned char)buf[1];
          size_t rn = got > 2 ? got - 2 : 0;
          if (rn > sizeof reason - 1) rn = sizeof reason - 1;
          memcpy(reason, buf + 2, rn);
        }
        fprintf(stderr, "[ws] closed by server code=%u %s\n", code,
                w->url ? w->url : "(null)");
        fire_close(w, 1, code, reason);
        if (alive(w, gen)) cleanup(w);
        break;
      }
      if (meta->flags & CURLWS_PING) {
        size_t sent = 0;
        curl_ws_send(w->easy, buf, got, &sent, 0, CURLWS_PONG);
        continue;
      }
      int text = (meta->flags & CURLWS_TEXT) != 0;
      int fin = meta->bytesleft == 0;
      const int appended = append_message(w, buf, got, text, fin);
      if (appended < 0) break;  // handler deleted or replaced the socket
      if (!appended) {
        fire_error(w);
        if (alive(w, gen)) cleanup(w);
        break;
      }
    }
  }
#endif
}
