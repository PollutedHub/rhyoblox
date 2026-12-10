// Port of v3-wasm2c/fetch.c: js_fetch_file serves rbxasset content from a
// local tree and mirrors CDN misses into it.  libcurl does the download via
// weblox_http_get(); stdio does the local reads/writes.
#include "http.h"
#include "guest.h"
#include "fs.h"
#include "full_headless.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FETCH (256u << 20)

static const char* content_root(void) {
  const char* e = getenv("WC_CONTENT");
  return (e && *e) ? e : "data/content";
}

static int resolve(const char* url, char* out, size_t cap) {
  if (!strncmp(url, "rbxasset://", 11)) url += 11;
  while (*url == '/') ++url;
  if (!*url || strstr(url, "..")) return 0;
  int n = snprintf(out, cap, "%s/%s", content_root(), url);
  return n > 0 && (size_t)n < cap;
}

// The CDN hands out asset URLs with a per-request query: `?__token__=exp=…`
// (contentdelivery) or `?encoding=zstd&version=1&__token__=…` (fts).  The
// token is different on every join, so a mirror keyed by the whole URL never
// hits.  The path alone identifies the bytes.
static int resolve_url_path(const char* rel, char* out, size_t cap) {
  char key[1024];
  const size_t n = strcspn(rel, "?#");
  if (n == 0 || n >= sizeof key) return 0;
  memcpy(key, rel, n);
  key[n] = 0;
  return resolve(key, out, cap);
}

static int read_local(const char* path, u32 dst, u32 want) {
  FILE* f = fopen(path, "rb");
  if (!f) return -2;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -2; }
  long size = ftell(f);
  if (size < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -2; }
  if (want && (u32)size != want) { fclose(f); return -1; }
  if ((uint64_t)size > MAX_FETCH) { fclose(f); return -1; }
  unsigned char* out = guest_ptr(dst, (size_t)size);
  if (!out) { fclose(f); return -1; }
  size_t got = fread(out, 1, (size_t)size, f);
  fclose(f);
  return got == (size_t)size ? 0 : -1;
}

static int fetch_remote(const char* url, const char* cache, u32 dst, u32 want) {
  char* bytes = NULL;
  size_t len = 0;
  // The engine joins a base URL ending in '/' with a path beginning in '/'.
  // Roblox's CDN rejects the resulting double slash, so collapse it.
  const char* scheme = strstr(url, "://");
  char normalized[2048];
  if (scheme) {
    size_t prefix = (size_t)(scheme + 3 - url);
    if (prefix >= sizeof normalized) return -1;
    memcpy(normalized, url, prefix);
    size_t out = prefix;
    const char* p = scheme + 3;
    int last_slash = 0;
    while (*p && out + 1 < sizeof normalized) {
      if (*p == '/' && last_slash) { ++p; continue; }
      normalized[out++] = *p;
      last_slash = (*p == '/');
      ++p;
    }
    normalized[out] = 0;
    url = normalized;
  }
  if (weblox_http_get(url, MAX_FETCH, &bytes, &len) != 0) return -1;
  if (want && len != want) { free(bytes); return -1; }
  unsigned char* out = guest_ptr(dst, len);
  if (!out) { free(bytes); return -1; }
  memcpy(out, bytes, len);
  if (cache && *cache && weblox_fs_write_file(cache, bytes, len))
    fprintf(stderr, "[fetch] cached %zu bytes -> %s\n", len, cache);
  free(bytes);
  return 0;
}

/* ------------------------- engine-fetch disk cache ----------------------- */
/* The engine downloads textures and meshes through `emscripten_start_fetch`,
 * not through js_fetch_file, and the browser keeps those in its HTTP cache.
 * Without an equivalent every launch re-downloads every asset (measured
 * 2026-12-06: 86 CDN GETs in a 40 s run with the content mirror already warm).
 *
 * Only content-addressed CDN paths are cached: `sc0/1/3/<hash>` and
 * `v2/sc1/<hash>` name the bytes, so the query token (a fresh `exp`/`hmac` on
 * every join) is not part of the key.  Everything else still goes to the
 * network. */
static int host_tail_is(const char* host, size_t len, const char* tail) {
  const size_t n = strlen(tail);
  return len >= n && !strncmp(host + len - n, tail, n);
}

static int cache_path_for(const char* url, char* out, size_t cap) {
  const char* scheme = strstr(url, "://");
  if (!scheme) return 0;
  const char* host = scheme + 3;
  const size_t host_len = strcspn(host, "/:?#");
  const int cdn = host_tail_is(host, host_len, ".rbxcdn.com") ||
                  (host_len == strlen("contentdelivery.roblox.com") &&
                   !strncmp(host, "contentdelivery.roblox.com", host_len));
  if (!cdn) return 0;
  const char* rel = strchr(host, '/');
  if (!rel || !*++rel) return 0;
  return resolve_url_path(rel, out, cap);
}

// 1 when a cached body was staged in guest memory (caller owns `*data`).
int weblox_fetch_cache_get(const char* url, u32* data, u32* len) {
  *data = 0;
  *len = 0;
  char path[1024];
  if (!cache_path_for(url, path, sizeof path)) return 0;
  FILE* f = fopen(path, "rb");
  if (!f) return 0;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
  long size = ftell(f);
  if (size <= 0 || (uint64_t)size > MAX_FETCH ||
      fseek(f, 0, SEEK_SET) != 0 || !weblox_current_instance()) {
    fclose(f);
    return 0;
  }
  w2c_WebClient* inst = weblox_current_instance();  // caller's thread
  u32 buf = w2c_WebClient_malloc(inst, (u32)size);
  unsigned char* dst = buf ? guest_ptr(buf, (size_t)size) : NULL;
  if (!dst) {
    fclose(f);
    return 0;
  }
  const size_t got = fread(dst, 1, (size_t)size, f);
  fclose(f);
  if (got != (size_t)size) {
    w2c_WebClient_free(inst, buf);
    return 0;
  }
  *data = buf;
  *len = (u32)size;
  return 1;
}

// Response headers saved beside the body, malloc'd; NULL when absent.
char* weblox_fetch_cache_headers(const char* url) {
  char path[1024];
  if (!cache_path_for(url, path, sizeof path)) return NULL;
  char sidecar[1100];
  int n = snprintf(sidecar, sizeof sidecar, "%s.hdr", path);
  if (n <= 0 || (size_t)n >= sizeof sidecar) return NULL;
  FILE* f = fopen(sidecar, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long size = ftell(f);
  if (size <= 0 || (uint64_t)size > MAX_FETCH) { fclose(f); return NULL; }
  char* text = (char*)malloc((size_t)size + 1);
  if (!text) { fclose(f); return NULL; }
  if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); free(text); return NULL; }
  const size_t got = fread(text, 1, (size_t)size, f);
  fclose(f);
  if (got != (size_t)size) { free(text); return NULL; }
  text[size] = 0;
  return text;
}

void weblox_fetch_cache_put(const char* url, const void* bytes, size_t len,
                            const char* headers) {
  char path[1024];
  if (!cache_path_for(url, path, sizeof path)) return;
  if (!weblox_fs_write_file(path, bytes, len)) return;
  char sidecar[1100];
  int n = snprintf(sidecar, sizeof sidecar, "%s.hdr", path);
  if (headers && *headers && n > 0 && (size_t)n < sizeof sidecar)
    weblox_fs_write_file(sidecar, headers, strlen(headers));
}

u32 w2c_env_js_fetch_file(struct w2c_env* env, u32 urlp, u32 dst, u32 want) {
  (void)env;
  const char* url = guest_str(urlp);
  if (weblox_trace()) fprintf(stderr, "[fetch] js_fetch_file %s want=%u\n",
          (url && *url) ? url : "(null)", want);
  if (!url || !*url) return (u32)-1;
  if (!strncmp(url, "data:", 5) || !strncmp(url, "rbxthumb://", 11))
    return (u32)-1;
  /* Full-headless: render-only assets (textures, meshes, sounds, shaders,
   * fonts) are served as empty success. The engine skips the render step
   * silently; nothing in gameplay depends on the bytes. Massive bandwidth
   * and RAM win for mass-farming instances. */
  if (weblox_full_headless() && weblox_full_headless_skip_asset(url)) {
    static int once = 0;
    if (!once) {
      fprintf(stderr, "[fetch] full-headless: dropping render-only assets (%s …)\n", url);
      once = 1;
    }
    (void)dst; (void)want;
    return 0;  /* zero bytes read, 'success' */
  }

  char path[1024];
  int is_http = !strncmp(url, "http://", 7) || !strncmp(url, "https://", 8);
  if (!is_http) {
    if (!resolve(url, path, sizeof path)) {
      fprintf(stderr, "[fetch] %s -> no local resolve\n", url);
      return (u32)-2;
    }
    int result = read_local(path, dst, want);
    if (result == -1) weblox_fs_remove_file(path);  // stale size
    if (result != -2) return (u32)result;
    // Local copy missing: try the optional mirrored CDN base.
    const char* base = getenv("WC_BASE_URL");
    if (!base || !*base) return (u32)result;
    const char* rel = url;
    while (*rel == '/') ++rel;
    if (!strncmp(rel, "rbxasset://", 11)) rel += 11;
    while (*rel == '/') ++rel;
    char remote[2048];
    int n = snprintf(remote, sizeof remote, "%s%s", base, rel);
    if (n < 0 || (size_t)n >= sizeof remote) return (u32)-1;
    return (u32)fetch_remote(remote, path, dst, want);
  }

  // For absolute URLs use the path portion as the cache key.  The mirror is
  // authoritative when it already holds the exact asset the engine asked for:
  // the CDN path is versioned but can be republished with a different body,
  // and a stale CDN copy would break the engine's size/hash verification.
  path[0] = 0;
  const char* after_scheme = strstr(url, "://");
  const char* rel = after_scheme ? after_scheme + 3 : url;
  rel = strchr(rel, '/');
  if (rel && *++rel && resolve_url_path(rel, path, sizeof path)) {
    int local = read_local(path, dst, want);
    if (local == 0) {
      if (weblox_trace()) fprintf(stderr, "[fetch] local hit %s want=%u\n", path, want);
      return 0;
    }
    /* A mirrored file whose size no longer matches is stale, not fatal: drop
     * it and let the CDN answer instead of failing this asset for good. */
    if (local == -1) weblox_fs_remove_file(path);
  }
  return (u32)fetch_remote(url, path[0] ? path : NULL, dst, want);
}
