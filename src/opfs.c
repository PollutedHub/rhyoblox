// OPFS (Origin Private File System) imports.  The Rust oracle implements these
// against data/opfs; Roblox uses them for its /cache storage.  Stubbing them
// made RbxStorage report "Function not implemented" and stall the join flow.
#include "host.h"
#include "guest.h"
#include "fs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* SDL_CreateDirectory makes the directory and any missing parents on every
   platform, so no mkdir/_mkdir pair is needed. */
#include <SDL3/SDL.h>

static const char* opfs_root(void) {
  const char* e = getenv("WC_OPFS");
  return (e && *e) ? e : "data/opfs";
}

static int opfs_path(const char* name, char* out, size_t cap) {
  if (!name || !*name || strstr(name, "..") || strchr(name, '\r') ||
      strchr(name, '\n'))
    return 0;
  int n = snprintf(out, cap, "%s/%s", opfs_root(), name);
  return n > 0 && (size_t)n < cap;
}

static void ensure_root(void) { (void)SDL_CreateDirectory(opfs_root()); }

static unsigned char* load(const char* name, size_t* len) {
  char path[1024];
  if (!opfs_path(name, path, sizeof path)) return NULL;
  FILE* f = fopen(path, "rb");
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
  long size = ftell(f);
  if (size < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
  unsigned char* buf = (unsigned char*)malloc((size_t)size ? (size_t)size : 1);
  if (!buf) { fclose(f); return NULL; }
  size_t got = fread(buf, 1, (size_t)size, f);
  fclose(f);
  if (got != (size_t)size) { free(buf); return NULL; }
  *len = (size_t)size;
  return buf;
}

static u32 malloc_copy(const unsigned char* data, size_t len, u32 out_len) {
  w2c_WebClient* inst = weblox_current_instance();
  if (!inst || len > 0xffffffffu) { guest_put_u32(out_len, 0); return 0; }
  u32 ptr = w2c_WebClient_malloc(inst, (u32)(len ? len : 1));
  if (!ptr || !data) { guest_put_u32(out_len, 0); return 0; }
  unsigned char* dst = guest_ptr(ptr, len);
  if (!dst) { guest_put_u32(out_len, 0); return 0; }
  memcpy(dst, data, len);
  guest_put_u32(out_len, (u32)len);
  return ptr;
}

/* Guest-side allocation that is not tied to an out-length parameter. */
static u32 alloc_guest(const void* data, size_t len, int nul) {
  w2c_WebClient* inst = weblox_current_instance();
  if (!inst || !data) return 0;
  u32 ptr = w2c_WebClient_malloc(inst, (u32)(len + (nul ? 1u : 0u)));
  if (!ptr) return 0;
  unsigned char* dst = guest_ptr(ptr, len + (nul ? 1u : 0u));
  if (!dst) return 0;
  memcpy(dst, data, len);
  if (nul) dst[len] = 0;
  return ptr;
}

/* ---- directory enumeration --------------------------------------------
 * The browser's OPFS layer has one directory per category
 * (`rbx-storage-<category>`), files directly inside it, and skips empty files
 * in every listing.  The host mirrors that with subdirectories of opfs_root().
 * SDL_EnumerateDirectory keeps this free of POSIX/Win32 pairs. */

typedef struct {
  char* buf;
  size_t len, cap;
  u64 total;
  u32 count;
  int sized;
  const char* prefix; /* category name for the "category/file" form */
} opfs_list;

static void list_add(opfs_list* L, u64 size, const char* file) {
  char line[1200];
  int n = L->sized ? snprintf(line, sizeof line, "%llu\t%s/%s",
                             (unsigned long long)size, L->prefix, file)
                   : snprintf(line, sizeof line, "%s/%s", L->prefix, file);
  if (n <= 0 || (size_t)n >= sizeof line) return;
  size_t need = L->len + (L->len ? 1u : 0u) + (size_t)n + 1u;
  if (need > L->cap) {
    size_t cap = L->cap ? L->cap : 8192;
    while (cap < need) cap *= 2;
    char* grown = (char*)realloc(L->buf, cap);
    if (!grown) return;
    L->buf = grown;
    L->cap = cap;
  }
  if (L->len) L->buf[L->len++] = '\n';
  memcpy(L->buf + L->len, line, (size_t)n);
  L->len += (size_t)n;
  L->buf[L->len] = 0;
  L->total += size;
  ++L->count;
}

static void opfs_rm_rf(const char* path);

static SDL_EnumerationResult rm_entry(void* userdata, const char* dirname,
                                     const char* fname) {
  (void)userdata;
  char path[1024];
  int n = snprintf(path, sizeof path, "%s%s", dirname, fname);
  if (n <= 0 || (size_t)n >= sizeof path) return SDL_ENUM_CONTINUE;
  opfs_rm_rf(path);
  return SDL_ENUM_CONTINUE;
}

static void opfs_rm_rf(const char* path) {
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(path, &info)) return;
  if (info.type == SDL_PATHTYPE_DIRECTORY) SDL_EnumerateDirectory(path, rm_entry, NULL);
  SDL_RemovePath(path);
}

static SDL_EnumerationResult list_file(void* userdata, const char* dirname,
                                       const char* fname) {
  opfs_list* L = (opfs_list*)userdata;
  char path[1024];
  int n = snprintf(path, sizeof path, "%s%s", dirname, fname);
  if (n <= 0 || (size_t)n >= sizeof path) return SDL_ENUM_CONTINUE;
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(path, &info)) return SDL_ENUM_CONTINUE;
  if (info.type != SDL_PATHTYPE_FILE || info.size == 0) return SDL_ENUM_CONTINUE;
  list_add(L, info.size, fname);
  return SDL_ENUM_CONTINUE;
}

static SDL_EnumerationResult list_category(void* userdata, const char* dirname,
                                           const char* fname) {
  opfs_list* L = (opfs_list*)userdata;
  char path[1024];
  int n = snprintf(path, sizeof path, "%s%s", dirname, fname);
  if (n <= 0 || (size_t)n >= sizeof path) return SDL_ENUM_CONTINUE;
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(path, &info)) return SDL_ENUM_CONTINUE;
  if (info.type != SDL_PATHTYPE_DIRECTORY) return SDL_ENUM_CONTINUE;
  L->prefix = fname;
  SDL_EnumerateDirectory(path, list_file, L);
  L->prefix = NULL;
  return SDL_ENUM_CONTINUE;
}

static SDL_EnumerationResult clear_category(void* userdata, const char* dirname,
                                            const char* fname) {
  (void)userdata;
  char path[1024];
  int n = snprintf(path, sizeof path, "%s%s", dirname, fname);
  if (n <= 0 || (size_t)n >= sizeof path) return SDL_ENUM_CONTINUE;
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(path, &info)) return SDL_ENUM_CONTINUE;
  if (info.type == SDL_PATHTYPE_DIRECTORY) opfs_rm_rf(path);
  return SDL_ENUM_CONTINUE;
}

/* WebClient.js: `__asyncjs__rbx_opfs_clear` removes every category directory,
 * returns 1, and swallows per-directory errors. */
u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_clear(struct w2c_env* env) {
  (void)env;
  ensure_root();
  SDL_EnumerateDirectory(opfs_root(), clear_category, NULL);
  return 1;
}

/* `rbx_opfs_delete_old_cache` removes the pre-category `rbx-storage` container.
 * NotFoundError is success: there is nothing left to delete. */
u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_delete_old_cache(struct w2c_env* env) {
  (void)env;
  char path[1024];
  int n = snprintf(path, sizeof path, "%s/rbx-storage", opfs_root());
  if (n <= 0 || (size_t)n >= sizeof path) return 0;
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(path, &info)) return 1;
  opfs_rm_rf(path);
  return SDL_GetPathInfo(path, &info) ? 0 : 1;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_contains(struct w2c_env* env, u32 p) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  free(body);
  return body ? 1 : 0;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_file_size(struct w2c_env* env, u32 p) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  free(body);
  return (u32)len;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_get(struct w2c_env* env, u32 p, u32 lenp) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  u32 ptr = malloc_copy(body, len, lenp);
  free(body);
  return ptr;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_get_buffer(struct w2c_env* env, u32 p,
                                                 u32 dst, u32 n) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  if (!body) return 0;
  size_t take = n < len ? n : len;
  unsigned char* out = guest_ptr(dst, take);
  if (out) memcpy(out, body, take);
  free(body);
  return (u32)take;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_get_buffer_offset(
    struct w2c_env* env, u32 p, u32 dst, u32 n, u32 off, u32 limit) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  if (!body) return 0;
  size_t want = limit < n ? limit : n;
  if (off >= len || want == 0) { free(body); return 0; }
  size_t end = off + want < len ? off + want : len;
  size_t take = end - off;
  unsigned char* out = guest_ptr(dst, take);
  if (out) memcpy(out, body + off, take);
  free(body);
  return (u32)take;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_get_offset(struct w2c_env* env, u32 p,
                                                 u32 lenp, u32 off, u32 n) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  if (!body || off >= len) { free(body); guest_put_u32(lenp, 0); return 0; }
  size_t end = off + n < len ? off + n : len;
  size_t take = end - off;
  u32 ptr = malloc_copy(body + off, take, lenp);
  free(body);
  return ptr;
}

/* Both list imports share the loader's contract: zero the i64 total and the
 * u32 count, then return a guest pointer to the newline-joined listing, or 0
 * when there is nothing cached.  `sized` prefixes each line with `<bytes>\t`,
 * which is the only difference between `rbx_opfs_list` and
 * `rbx_opfs_list_sized` in WebClient.js. */
static u32 list_files(u32 totalp, u32 countp, int sized) {
  guest_put_u64(totalp, 0);
  guest_put_u32(countp, 0);
  ensure_root();
  opfs_list L;
  memset(&L, 0, sizeof L);
  L.sized = sized;
  SDL_EnumerateDirectory(opfs_root(), list_category, &L);
  u32 ptr = 0;
  if (L.count) {
    ptr = alloc_guest(L.buf ? L.buf : "", L.len, 1);
    if (ptr) {
      guest_put_u64(totalp, L.total);
      guest_put_u32(countp, L.count);
    }
  }
  free(L.buf);
  return ptr;
}

/* `__asyncjs__rbx_opfs_category_list(name, with_paths, totalp, countp)` walks
 * one category.  It always reports size and count; the pointer is only
 * returned when `with_paths` is set and the category has files. */
u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_category_list(struct w2c_env* env,
                                                    u32 namep, u32 with_paths,
                                                    u32 totalp, u32 countp) {
  (void)env;
  guest_put_u64(totalp, 0);
  guest_put_u32(countp, 0);
  const char* name = guest_str(namep);
  if (!name || !*name || strchr(name, '/') || strchr(name, '\\') ||
      strstr(name, ".."))
    return 0;
  char dir[1024];
  int n = snprintf(dir, sizeof dir, "%s/%s", opfs_root(), name);
  if (n <= 0 || (size_t)n >= sizeof dir) return 0;
  SDL_PathInfo info;
  if (!SDL_GetPathInfo(dir, &info) || info.type != SDL_PATHTYPE_DIRECTORY)
    return 0;
  opfs_list L;
  memset(&L, 0, sizeof L);
  L.prefix = name;
  SDL_EnumerateDirectory(dir, list_file, &L);
  guest_put_u64(totalp, L.total);
  guest_put_u32(countp, L.count);
  u32 ptr = 0;
  if (with_paths && L.count) {
    ptr = alloc_guest(L.buf ? L.buf : "", L.len, 1);
    /* WebClient.js reports -1 in the count when the listing cannot be
     * allocated, so the caller does not treat the category as empty. */
    if (!ptr) guest_put_u32(countp, (u32)-1);
  }
  free(L.buf);
  return ptr;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_list(struct w2c_env* env, u32 totalp,
                                            u32 countp) {
  (void)env;
  return list_files(totalp, countp, 0);
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_list_sized(struct w2c_env* env,
                                                  u32 totalp, u32 countp) {
  (void)env;
  return list_files(totalp, countp, 1);
}

void w2c_env_0x5F_asyncjs_0x5Frbx_opfs_open(struct w2c_env* env, u32 p, u32 w) {
  (void)env; (void)p; (void)w;
  ensure_root();
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_remove(struct w2c_env* env, u32 p) {
  (void)env;
  char path[1024];
  if (!opfs_path(guest_str(p), path, sizeof path)) return 0;
  return remove(path) == 0 ? 1 : 0;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_remove_batch(struct w2c_env* env,
                                                    u32 listp) {
  (void)env;
  const char* list = guest_str(listp);
  if (!list) return 0;
  unsigned count = 0;
  char name[512];
  const char* p = list;
  while (*p) {
    size_t n = 0;
    while (*p && *p != '\n' && n + 1 < sizeof name) name[n++] = *p++;
    name[n] = 0;
    if (*p == '\n') ++p;
    if (!n) continue;
    char path[1024];
    if (opfs_path(name, path, sizeof path) && remove(path) == 0) ++count;
  }
  return count;
}

u32 w2c_env_0x5F_asyncjs_0x5Frbx_opfs_set(struct w2c_env* env, u32 p, u32 data,
                                          u32 n) {
  (void)env;
  if (!n) return 0;
  const unsigned char* src = guest_ptr(data, n);
  if (!src) return 0;
  char path[1024];
  if (!opfs_path(guest_str(p), path, sizeof path)) return 0;
  ensure_root();
  FILE* f = fopen(path, "wb");
  if (!f) return 0;
  size_t put = fwrite(src, 1, n, f);
  int ok = put == n && fclose(f) == 0;
  return ok ? 1 : 0;
}

void w2c_env_rbx_opfs_close(struct w2c_env* env, u32 p) {
  (void)env; (void)p;
}

void w2c_env_rbx_opfs_free(struct w2c_env* env, u32 p) {
  (void)env;
  w2c_WebClient* inst = weblox_current_instance();
  if (inst && p) w2c_WebClient_free(inst, p);
}

void w2c_env_rbx_opfs_install_helpers(struct w2c_env* env, u32 a, u32 b,
                                     u32 c) {
  (void)env; (void)a; (void)b; (void)c;
}

u32 w2c_env_rbx_opfs_read_sync_if_cached(struct w2c_env* env, u32 p, u32 dst,
                                         u32 off, u32 n) {
  (void)env;
  size_t len = 0;
  unsigned char* body = load(guest_str(p), &len);
  if (!body) return (u32)-1;
  if (off >= len) { free(body); return 0; }
  size_t end = off + n < len ? off + n : len;
  size_t take = end - off;
  unsigned char* out = guest_ptr(dst, take);
  if (out) memcpy(out, body + off, take);
  free(body);
  return (u32)take;
}
