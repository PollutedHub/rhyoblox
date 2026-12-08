// HTTP/fetch support for the clean C11 host.  Import implementations live in
// http.c and fetch.c; the pump is called by the host event loop so completions
// are delivered asynchronously, like browser XHR callbacks.
#ifndef WEBLOX_HTTP_H
#define WEBLOX_HTTP_H

#include "host.h"

#include <stddef.h>

// Run at most one queued emscripten_fetch completion callback.
// Returns 1 when a callback was invoked, 0 when the queue was empty.
int weblox_http_pump(w2c_WebClient* inst);

// Drop queued completions for a fetch object that is being freed.
void weblox_http_drop(u32 fetch);

// Disk cache for the engine's own GET fetches (emscripten_start_fetch), which
// the browser would keep in its HTTP cache.  Only content-addressed CDN paths
// are cached.  get: 1 when a body was staged in guest memory (`*data` is a
// guest pointer the caller frees); headers: malloc'd response header text or
// NULL; put: store a 200 GET response.
int weblox_fetch_cache_get(const char* url, u32* data, u32* len);
char* weblox_fetch_cache_headers(const char* url);
void weblox_fetch_cache_put(const char* url, const void* bytes, size_t len,
                            const char* headers);

// Blocking GET used by the asset fetcher.  On success returns 0 and transfers
// a NUL-terminated malloc'd buffer to *out (length in *out_len). Returns -1 on
// transport, HTTP >= 400, or size-limit failure.  Inside a fibre it suspends
// the fibre instead of blocking the thread; on the native host stack it waits.
int weblox_http_get(const char* url, size_t max_bytes, char** out, size_t* out_len);

// How many transport waits suspended a fibre and how many blocked the native
// host stack.  Process-wide, so a BENCH line can tell whether the JSPI-style
// path was actually exercised.
void weblox_http_stats(unsigned long* parks, unsigned long* blocks);
/* Totals since start, for the periodic [health] line. */
void weblox_http_counters(unsigned long* ok, unsigned long* failed,
                          unsigned long* retries, int* active);

// The page reads RBXEventTrackerV2 from document.cookie and passes its
// `browserid` to set_browser_tracker_id.  Same source here: WC_COOKIE or the
// cookie file, with WC_BROWSER_TRACKER_ID as an override.  Empty when absent.
const char* weblox_http_browser_tracker_id(void);

// The session cookie, `.ROBLOSECURITY=...` or the bare value.  The browser
// attaches the jar to every same-site request, including a WebSocket upgrade;
// the host needs the same one source for both.
const char* weblox_http_cookie(void);

// Resolve the cookie's account id from /v1/users/authenticated.  This is the
// `authenticatedUserId` the page passes to set_authenticated_user_id before
// the engine runs GameJoinV2.  On success returns 0 and stores a positive id.
int weblox_http_authenticated_user_id(int64_t* out);

// Ask gamejoin for a place and return the pieces WasmPlayer/GameLaunch pass
// into the engine: the joinScript object (with gameFqdn patched in), the
// joinTicket, the jobId and the reply's joinScriptUrl.  All four are malloc'd
// on success.  Retries a fresh attempt when the reply has no usable (odd,
// non-255) UDMUX edge.  Needs WC_COOKIE or WC_COOKIE_FILE; returns -1 with a
// log line when absent.
int weblox_http_prefetch_join(int64_t place, char** join_script,
                              char** join_ticket, char** job_id,
                              char** join_url);

// WC_WT_CONNECT=1 probe: connect the host's own WebTransport client to the
// join the host prefetched, using the real client's URL shape.  Returns 0 when
// the connection was started, -1 when there is no gameFqdn or no backend.
int weblox_http_wt_connect(void);

#endif
