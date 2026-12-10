/* What WasmPlayer.js does before createWebClient(), ported from
 * v2-wasmtime/src/main.rs::prepare and v3-wasm2c/impl/prepare.c.
 *
 * Order follows the proven Rust host: embind configuration first (platform,
 * base URL, channel, tracker id, locales, preloaded settings and place id),
 * then the VFS bootstrap (asset metadata, InExperience preload, appStorage
 * files and the asset base URL).
 */
#include "prepare.h"
#include "embind.h"
#include "fs.h"
#include "vfs.h"
#ifdef WEBLOX_USE_HTTP
#include "http.h"
#include <yyjson.h>
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* WebClientApp settings as the page fetches them, with the two keys the page
 * always overrides.  WC_RAKNET selects the variant that disables the native
 * transport, matching v2-wasmtime/src/main.rs::settings.
 *
 * WasmPlayer.js maps ?renderer=webgpu|webgl to FFlagWasmPreferWebGPU.  Follow
 * the compiled backend: the WebGPU path draws a visible frame against the
 * prebuilt Dawn library (measured 2026-12-06, place 1818, the game rendered),
 * while the WebGL path drew 279k frames into a black window on the same run.
 * A build without Dawn keeps the loader's WebGL value. */
#if defined(WEBLOX_HAVE_DAWN)
#define WEBLOX_WEBGPU_FLAG "True"
#else
#define WEBLOX_WEBGPU_FLAG "False"
#endif
#define WEBLOX_SETTINGS_MIN                                                   \
  "{\"applicationSettings\":{\"BaseUrl\":\"https://www.roblox.com/\","        \
  "\"FIntWasmMemoryPages\":\"32768\",\"FFlagWasmPreferWebGPU\":\""            \
  WEBLOX_WEBGPU_FLAG "\"},"                                                    \
  "\"RobloxLocaleId\":\"en-us\",\"GameLocaleId\":\"en-us\"}"
#define WEBLOX_SETTINGS_MIN_RAK                                               \
  "{\"applicationSettings\":{\"BaseUrl\":\"https://www.roblox.com/\","        \
  "\"FIntWasmMemoryPages\":\"32768\",\"FFlagWasmPreferWebGPU\":\""            \
  WEBLOX_WEBGPU_FLAG "\",\"FFlagUseRbxTransportClient3\":"                      \
  "\"False\",\"FFlagUseRbxTransportServer\":\"False\"},"                      \
  "\"RobloxLocaleId\":\"en-us\",\"GameLocaleId\":\"en-us\"}"

static const char* default_settings(void) {
  const char* e = getenv("WC_RAKNET");
  return (e && *e) ? WEBLOX_SETTINGS_MIN_RAK : WEBLOX_SETTINGS_MIN;
}

#ifdef WEBLOX_USE_HTTP
/* Fetch the full live WebClientApp settings blob from the CDN.
 * Returns a malloc'd NUL-terminated JSON string on success, NULL on failure.
 * The live blob contains all transport flags including WebTransport enablement,
 * FFlags for QUIC/WebTransport, and the full feature set the engine expects.
 * Without this blob the engine falls back to stub settings that lack WebTransport
 * flags, causing Error 256 (server kick) because the connection transport fails.
 *
 * URL measured 2026-12-07: returns 1,450,961 B of JSON.
 * WC_SETTINGS_NO_FETCH=1 disables auto-fetch (use minimal stub instead). */
static char* fetch_live_settings(void) {
  /* Respect opt-out */
  const char* no_fetch = getenv("WC_SETTINGS_NO_FETCH");
  if (no_fetch && *no_fetch && strcmp(no_fetch, "0") != 0) {
    fprintf(stderr, "[prep] WC_SETTINGS_NO_FETCH: using minimal settings stub\n");
    return NULL;
  }
  /* WasmPlayer.js asks for the Android set when the page runs on Android */
  static const char url[] =
#if defined(__ANDROID__)
    "https://clientsettingscdn.roblox.com/v2/settings/application/AndroidWebClientApp";
#elif defined(WEBLOX_IOS)
    "https://clientsettingscdn.roblox.com/v2/settings/application/iOSWebClientApp";
#else
    "https://clientsettingscdn.roblox.com/v2/settings/application/WebClientApp";
#endif
  /* Live blob is ~1.45 MB; allow up to 8 MB for future growth */
  enum { SETTINGS_MAX = 8 * 1024 * 1024 };
  char* buf = NULL;
  size_t len = 0;
  fprintf(stderr, "[prep] fetching live settings from %s\n", url);
  if (weblox_http_get(url, SETTINGS_MAX, &buf, &len) != 0) {
    fprintf(stderr, "[prep] live settings fetch failed; using minimal stub\n");
    return NULL;
  }
  fprintf(stderr, "[prep] live settings fetched: %zu B\n", len);
  return buf;
}
#endif /* WEBLOX_USE_HTTP */

// WC_SETTINGS may hold the JSON itself or the path to a settings file.
// When unset, attempts to auto-fetch the full live settings blob (kick fix).
static const char* settings_json(char** owned) {
  *owned = NULL;
  const char* value = getenv("WC_SETTINGS");
  if (!value || !*value) {
#ifdef WEBLOX_USE_HTTP
    /* Auto-fetch the live settings blob so the engine gets all transport flags.
     * Without the full blob the QUIC/WebTransport entries are absent and the
     * server kicks with Error Code 256 on every join. */
    char* live = fetch_live_settings();
    if (live) {
      *owned = live;
      return live;
    }
#endif
    return default_settings();
  }
  const char* p = value;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
  if (*p == '{') return value;

  /* The live WebClientApp response was 1,432,291 B on 2026-12-02; a 1 MiB
   * cap truncated it and silently fell back to the minimal blob. */
  enum { CAP = 4 * 1024 * 1024 };
  char* buf = (char*)malloc(CAP);
  if (!buf) return default_settings();
  long n = weblox_fs_read_file(value, buf, CAP - 1);
  if (n <= 0) {
    fprintf(stderr, "[prep] cannot read WC_SETTINGS file %s\n", value);
    free(buf);
    return default_settings();
  }
  buf[n] = 0;
  *owned = buf;
  return buf;
}

#ifdef WEBLOX_USE_HTTP
/* Memory saver (2026-12-09): engine settings that cut what the client keeps in
 * RAM - texture quality and mip levels, terrain texture slices, grass, post
 * effects, voxel lighting, mesh LOD - added to "applicationSettings" the way
 * the WebClientApp settings blob carries every other flag.  Rendering
 * choices only; nothing that changes how the game plays.
 *   WEBLOX_LOW_MEMORY=1  balanced (lowest textures, quality level 1)
 *   WEBLOX_LOW_MEMORY=2  headless (also the smallest mips and no lighting)
 *   WEBLOX_FFLAGS={...}  extra/overriding entries (JSON object), applied last
 * An unknown name is ignored by the engine, as on the desktop client. */
static const char* const k_low_mem_1[][2] = {
    {"DFFlagTextureQualityOverrideEnabled", "True"},
    {"DFIntTextureQualityOverride", "0"},
    {"FIntDebugTextureManagerSkipMips", "2"},
    {"FIntTerrainArraySliceSize", "4"},
    {"FIntFRMMinGrassDistance", "0"},
    {"FIntFRMMaxGrassDistance", "0"},
    {"FIntRenderGrassDetailStrands", "0"},
    {"FFlagDisablePostFx", "True"},
    {"DFIntDebugFRMQualityLevelOverride", "1"},
    {"FIntRomarkStartWithGraphicQualityLevel", "1"},
    {"DFIntCSGLevelOfDetailSwitchingDistance", "0"},
    {"DFIntCSGLevelOfDetailSwitchingDistanceL12", "0"},
    {"DFIntCSGLevelOfDetailSwitchingDistanceL23", "0"},
    {"DFIntCSGLevelOfDetailSwitchingDistanceL34", "0"},
};
static const char* const k_low_mem_2[][2] = {
    {"FIntDebugTextureManagerSkipMips", "8"},
    {"DFFlagDebugPauseVoxelizer", "True"},
    {"FIntRenderShadowIntensity", "0"},
    {"FFlagDebugSkyGray", "True"},
};
/* Level 3: full-headless farming. Guest heap hard-cap + every optional
 * render / world subsystem off. Physics stays on so the character moves,
 * Humanoid alive so the server doesn't kick for inactivity, scripts tick
 * so farming automation still runs. */
static const char* const k_low_mem_3[][2] = {
    /* Hard cap the wasm heap. Default is 32768 (2 GiB). 8192 = 512 MiB,
     * enough for most simulator/farming games. If a game needs more the
     * engine OOMs - raise WEBLOX_FFLAGS={"FIntWasmMemoryPages":"16384"}. */
    {"FIntWasmMemoryPages", "8192"},
    /* Terrain, trees, grass, particles, decals, shadows - all off. */
    {"FFlagDebugDisableTerrain", "True"},
    {"DFIntDebugFRMQualityLevelOverride", "0"},
    {"FIntRenderShadowIntensity", "0"},
    {"FFlagDebugRenderingSetDeterministicFrameRate", "False"},
    {"FFlagDisableParticleEmission", "True"},
    {"FFlagDisableAutomaticParticleEmissionCulling", "True"},
    {"FIntDebugParticleMaxParticles", "0"},
    {"FIntRenderMaxParticleCount", "0"},
    {"FIntTerrainMaxDecorationChunksPerFrame", "0"},
    /* No lighting / no reflections / no bloom. */
    {"DFFlagDebugPauseVoxelizer", "True"},
    {"FFlagEnvMapSkybox", "False"},
    {"FFlagDisablePostFx", "True"},
    {"FFlagRenderGuiAsAtlas", "True"},
    /* Humanoid animations: keep on (farming scripts depend on them firing). */
    /* Audio, video and sound services out. */
    {"FFlagSoundServiceDisabled", "True"},
    {"FFlagDisableSound", "True"},
    {"FIntVoiceChatSampleRate", "0"},
    /* Chat / notification UI off (saves PlayerGui heap). */
    {"FFlagDisableChatBar", "True"},
    {"FFlagDebugDisableNotificationsService", "True"},
    /* Analytics / telemetry off (saves a bunch of periodic HTTP work). */
    {"FFlagDebugDisableTelemetryEphemeralCounter", "True"},
    {"FFlagDebugDisableTelemetryEventIngest", "True"},
    {"FFlagDebugDisableTelemetryV2Counter", "True"},
    {"FFlagDebugDisableTelemetryV2Event", "True"},
    {"FFlagDebugDisableTelemetryV2Stat", "True"},
    {"FFlagEnableAnalyticsForTracking", "False"},
    /* InExperience OTA patch system off (saves 15 MB rbxm download). */
    {"DFFlagInExperienceOTAEnabled", "False"},
};

static void set_flag(yyjson_mut_doc* d, yyjson_mut_val* obj, const char* k,
                     const char* v) {
  yyjson_mut_obj_remove_str(obj, k);
  yyjson_mut_obj_add(obj, yyjson_mut_strcpy(d, k), yyjson_mut_strcpy(d, v));
}

/* Returns the settings to use: `in` unchanged, or a new malloc'd JSON (then
 * *owned is replaced and the old one freed). */
static const char* apply_flag_overrides(const char* in, char** owned) {
  const char* lm = getenv("WEBLOX_LOW_MEMORY");
  const int level = (lm && *lm >= '1' && *lm <= '9') ? *lm - '0' : 0;
  const char* extra = getenv("WEBLOX_FFLAGS");
  if (!level && !(extra && *extra)) return in;
  yyjson_doc* doc = yyjson_read(in, strlen(in), 0);
  if (!doc) { fprintf(stderr, "[prep] settings are not JSON; flags not applied\n"); return in; }
  yyjson_mut_doc* md = yyjson_doc_mut_copy(doc, NULL);
  yyjson_doc_free(doc);
  if (!md) return in;
  yyjson_mut_val* root = yyjson_mut_doc_get_root(md);
  yyjson_mut_val* app = yyjson_mut_obj_get(root, "applicationSettings");
  if (!yyjson_mut_is_obj(app)) {
    app = yyjson_mut_obj(md);
    yyjson_mut_obj_add_val(md, root, "applicationSettings", app);
  }
  int n = 0;
  if (level >= 1)
    for (size_t i = 0; i < sizeof k_low_mem_1 / sizeof *k_low_mem_1; ++i, ++n)
      set_flag(md, app, k_low_mem_1[i][0], k_low_mem_1[i][1]);
  if (level >= 2)
    for (size_t i = 0; i < sizeof k_low_mem_2 / sizeof *k_low_mem_2; ++i, ++n)
      set_flag(md, app, k_low_mem_2[i][0], k_low_mem_2[i][1]);
  if (level >= 3)
    for (size_t i = 0; i < sizeof k_low_mem_3 / sizeof *k_low_mem_3; ++i, ++n)
      set_flag(md, app, k_low_mem_3[i][0], k_low_mem_3[i][1]);
  if (extra && *extra) {
    yyjson_doc* ed = yyjson_read(extra, strlen(extra), 0);
    yyjson_val* eo = ed ? yyjson_doc_get_root(ed) : NULL;
    if (yyjson_is_obj(eo)) {
      size_t idx, max;
      yyjson_val *k, *v;
      yyjson_obj_foreach(eo, idx, max, k, v) {
        char num[64];
        const char* val = yyjson_is_str(v) ? yyjson_get_str(v)
                          : yyjson_is_bool(v) ? (yyjson_get_bool(v) ? "True" : "False")
                          : (snprintf(num, sizeof num, "%lld", (long long)yyjson_get_sint(v)), num);
        set_flag(md, app, yyjson_get_str(k), val);
        ++n;
      }
    } else {
      fprintf(stderr, "[prep] WEBLOX_FFLAGS is not a JSON object; ignored\n");
    }
    yyjson_doc_free(ed);
  }
  char* out = yyjson_mut_write(md, 0, NULL);
  yyjson_mut_doc_free(md);
  if (!out) return in;
  fprintf(stderr, "[prep] %d engine setting(s) applied (memory saver level %d)\n",
          n, level);
  free(*owned);
  *owned = out;
  return out;
}

// The engine's authenticated-user binding is separate from the place id; the
// browser passes the account id from the join/realtime session. 0 means the
// joinScript did not carry one, in which case the binding is left at its
// default.
static int64_t join_user_id(const char* script) {
  if (!script || !*script) return 0;
  yyjson_doc* doc = yyjson_read(script, strlen(script), 0);
  if (!doc) return 0;
  yyjson_val* root = yyjson_doc_get_root(doc);
  yyjson_val* user = yyjson_obj_get(root, "UserId");
  int64_t id = yyjson_is_int(user) ? yyjson_get_sint(user) : 0;
  yyjson_doc_free(doc);
  return id > 0 ? id : 0;
}

// A JSON string literal, quotes included.  yyjson does the escaping so a
// joinScript's own quotes and backslashes survive the settings round trip.
static char* json_string(const char* s) {
  yyjson_mut_doc* doc = yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  yyjson_mut_val* v = yyjson_mut_strcpy(doc, s ? s : "");
  if (!v) {
    yyjson_mut_doc_free(doc);
    return NULL;
  }
  size_t n = 0;
  char* out = yyjson_mut_val_write(v, 0, &n);
  yyjson_mut_doc_free(doc);
  return out;
}

/* GameLaunch writes these into __wasmDevSettings before WasmPlayer is created:
 *   JoinScript         = JSON.stringify(joinScript)
 *   JoinTicket         = joinTicket
 *   JobId              = jobId
 *   AuthenticationTicket = authenticationTicket (empty in the measured
 *                          gamejoin replies; the key is still present)
 *   joinScriptUrl      = the reply's one-shot Join.ashx URL
 * The response wrapper is not written: the engine reads JoinScript as the
 * joinScript object itself and ignores the other top-level fields.
 *
 * `ticket` is raw JSON text: since 2026-12-02 the live reply sends
 * `{SerializedClientFields, EncryptedServerFields}`.  The page hands the
 * object through unchanged, so the default is to embed it as an object;
 * WC_JOIN_TICKET=string embeds the same JSON as a quoted string for
 * comparison.  An empty ticket becomes `{}` / `""`. */
static char* dup_text(const char* s) {
  size_t n = strlen(s ? s : "") + 1;
  char* out = (char*)malloc(n);
  if (out) memcpy(out, s ? s : "", n);
  return out;
}

static char* inject_join(const char* settings, const char* script,
                         const char* ticket, const char* job,
                         const char* url) {
  const char* mode = getenv("WC_JOIN_TICKET");
  const int as_string = mode && !strcmp(mode, "string");
  char* s = json_string(script);
  char* t = NULL;
  if (as_string)
    t = json_string(ticket ? ticket : "");
  else if (ticket && *ticket)
    t = dup_text(ticket);
  else
    t = dup_text("{}");
  char* j = json_string(job);
  char* u = json_string(url ? url : "");
  if (!s || !t || !j || !u) {
    free(s);
    free(t);
    free(j);
    free(u);
    return NULL;
  }
  const char* root = strchr(settings, '{');
  if (!root) {
    free(s);
    free(t);
    free(j);
    free(u);
    return NULL;
  }
  const size_t root_off = (size_t)(root - settings) + 1;
  size_t app_off = 0;
  const char* app = strstr(settings, "\"applicationSettings\"");
  if (app) {
    const char* colon = strchr(app, ':');
    const char* brace = colon ? strchr(colon, '{') : NULL;
    if (brace) app_off = (size_t)(brace - settings) + 1;
  }

  /* The injected block is written twice (root and applicationSettings) and
   * names `u` twice (`JoinScriptUrl` and `joinScriptUrl`).  Counting `u` once
   * under-allocated by ~1.5 KB per block; with a 7,702 B ticket the 2.9 KB
   * overrun landed on an unmapped page and killed the run at the second
   * APPEND (found 2026-12-02 under gdb). */
  /* Both spellings: the engine's own key strings include `joinScript`,
   * `joinTicket` and `jobId` lowercase as well as the capitalized names. */
  const size_t add = 2 * (strlen(s) + strlen(t) + strlen(j) + strlen(u)) + 256;
  const size_t cap = strlen(settings) + 2 * add + 1;
  char* out = (char*)malloc(cap);
  if (!out) {
    free(s);
    free(t);
    free(j);
    free(u);
    return NULL;
  }
  size_t w = 0;
#define APPEND(P, N)                                                            \
  do {                                                                          \
    memcpy(out + w, (P), (N));                                                  \
    w += (N);                                                                   \
  } while (0)
  APPEND(settings, root_off);
  int wrote = snprintf(out + w, cap - w,
                       "\"JoinScript\":%s,\"JoinTicket\":%s,\"JobId\":%s,"
                       "\"AuthenticationTicket\":\"\","
                       "\"JoinScriptUrl\":%s,\"joinScriptUrl\":%s,"
                       "\"joinScript\":%s,\"joinTicket\":%s,"
                       "\"jobId\":%s,\"authenticationTicket\":\"\",",
                       s, t, j, u, u, s, t, j);
  if (wrote < 0 || (size_t)wrote >= cap - w) {
    free(out);
    free(s);
    free(t);
    free(j);
    free(u);
    return NULL;
  }
  w += (size_t)wrote;
  if (app_off > root_off) {
    APPEND(settings + root_off, app_off - root_off);
    wrote = snprintf(out + w, cap - w,
                     "\"JoinScript\":%s,\"JoinTicket\":%s,\"JobId\":%s,"
                     "\"AuthenticationTicket\":\"\","
                     "\"JoinScriptUrl\":%s,\"joinScriptUrl\":%s,"
                     "\"joinScript\":%s,\"joinTicket\":%s,"
                     "\"jobId\":%s,\"authenticationTicket\":\"\",",
                     s, t, j, u, u, s, t, j);
    if (wrote < 0 || (size_t)wrote >= cap - w) {
      free(out);
      free(s);
      free(t);
      free(j);
      return NULL;
    }
    w += (size_t)wrote;
    APPEND(settings + app_off, strlen(settings) - app_off);
  } else {
    APPEND(settings + root_off, strlen(settings) - root_off);
  }
  out[w] = 0;
#undef APPEND
  free(s);
  free(t);
  free(j);
  free(u);
  return out;
}
#endif

/* WasmPlayer.js sets `applicationSettings.BaseUrl = "https://" + host`
 * before set_preloaded_flags, so the engine sees the same value the page
 * does.  The live CDN blob carries it too, but only under a different name;
 * writing it explicitly keeps the host independent of that. */
static char* add_application_base_url(const char* settings) {
  if (!settings) return NULL;
  const char* app = strstr(settings, "\"applicationSettings\"");
  if (!app) return NULL;
  const char* brace = strchr(app, '{');
  if (!brace) return NULL;
  static const char kv[] = "\"BaseUrl\":\"https://www.roblox.com\",";
  const size_t n = strlen(settings);
  const size_t at = (size_t)(brace + 1 - settings);
  char* out = (char*)malloc(n + sizeof kv);
  if (!out) return NULL;
  memcpy(out, settings, at);
  memcpy(out + at, kv, sizeof kv - 1);
  memcpy(out + at + sizeof kv - 1, settings + at, n - at + 1);
  return out;
}

static int64_t place_id(void) {
  const char* e = getenv("WC_PLACE");
  if (!e || !*e) return 189707;
  char* end = NULL;
  long long v = strtoll(e, &end, 10);
  if (end == e || v <= 0) return 189707;
  return (int64_t)v;
}

// A UUID v4 string, the shape the page's crypto.randomUUID() produces for the
// session tracking id.  /dev/urandom where available, rand() otherwise.
static void make_uuid(char out[37]) {
  unsigned char b[16];
  size_t got = 0;
  FILE* f = fopen("/dev/urandom", "rb");
  if (f) {
    got = fread(b, 1, sizeof b, f);
    fclose(f);
  }
  if (got != sizeof b) {
    for (size_t i = 0; i < sizeof b; ++i) b[i] = (unsigned char)(rand() & 0xff);
  }
  b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
  b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
  snprintf(out, 37,
           "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
           b[11], b[12], b[13], b[14], b[15]);
}

static int call(w2c_WebClient* inst, const char* name, weblox_arg arg) {
  int ok = weblox_embind_call(inst, name, arg, WEBLOX_ARG_END);
  if (!ok) fprintf(stderr, "[prep] embind call %s failed\n", name);
  return ok;
}

// Implemented in deferred.c; rAF turns must not run before page setup.
extern void weblox_deferred_enable_turns(void);

int weblox_prepare(w2c_WebClient* inst) {
  if (!inst) {
    fprintf(stderr, "[prep] no instance\n");
    return -1;
  }
  weblox_deferred_enable_turns();

  char* owned_settings = NULL;
  const char* settings = settings_json(&owned_settings);
#ifdef WEBLOX_USE_HTTP
  settings = apply_flag_overrides(settings, &owned_settings);
#endif
  const int64_t place = place_id();
  int failures = 0;
  const char* no_bind = getenv("WC_NOBIND");

  // The engine's own GameJoinV2 path performs the gamejoin fetch, exactly as
  // the page's XHR does in the browser.  The host must not pre-join: with the
  // join data injected the engine skips its own request (measured 2026-12-03:
  // no `[http]` request, `joinGameSucceeded` never fires, no
  // `NetworkClient:Create`).  `WC_PREJOIN=1` keeps the old diagnostic path,
  // which is only useful for inspecting the reply by hand.
  char* injected = NULL;
  char* launch_json = NULL;
  int64_t auth_user_id = 0;
#ifdef WEBLOX_USE_HTTP
  const char* cookie_file = getenv("WC_COOKIE_FILE");
  const char* cookie_inline = getenv("WC_COOKIE");
  const char* prejoin_env = getenv("WC_PREJOIN");
  const int prejoin = prejoin_env && !strcmp(prejoin_env, "1");
  if (prejoin &&
      ((cookie_file && *cookie_file) || (cookie_inline && *cookie_inline))) {
    char* join_script = NULL;
    char* join_ticket = NULL;
    char* job_id = NULL;
    char* join_url = NULL;
    if (weblox_http_prefetch_join(place, &join_script, &join_ticket, &job_id,
                                  &join_url) == 0) {
      injected = inject_join(settings, join_script, join_ticket, job_id,
                             join_url);
      auth_user_id = join_user_id(join_script);
      if (injected) {
        fprintf(stderr,
                "[prep] gamejoin injected: JoinScript=%zu B JobId=%s "
                "JoinTicket=%zu B JoinScriptUrl=%zu B\n",
                strlen(join_script), job_id, strlen(join_ticket),
                join_url ? strlen(join_url) : 0);
        settings = injected;
      }
    }
    free(join_script);
    free(join_ticket);
    free(job_id);
    free(join_url);
  }
  if (!prejoin) {
    int64_t uid = 0;
    if (weblox_http_authenticated_user_id(&uid) == 0) {
      auth_user_id = uid;
      fprintf(stderr, "[prep] authenticated user %lld\n", (long long)uid);
    } else {
      fprintf(stderr, "[prep] authenticated user unavailable\n");
    }
  }
#endif

  /* Do NOT synthesise launch params for a normal place join.  Measured
   * 2026-12-04: passing {"userId":"<me>","placeId":"1818"} puts the engine
   * on `POST gamejoin.roblox.com/v1/play-with-user`, which answers 403
   * "Not authorized to join this experience".  With no launch JSON the same
   * build posts `/v1/join-game` and reaches joinGameSucceeded.  A deep link
   * still sets `launch_json` above; nothing else should. */
  {
    char* based = add_application_base_url(settings);
    if (based) {
      if (injected) free(injected);
      injected = based;
      settings = based;
    }
  }

  if (!no_bind || !*no_bind) {
    {
      /* WasmPlayer.js: set_pretend_platform(isAndroid ? "mobile" : "desktop");
       * Safari on an iPhone is not "Android", so the page says "desktop"
       * there.  WEBLOX_PRETEND_PLATFORM overrides it for testing. */
#if defined(__ANDROID__)
      const char* plat = "mobile";
#else
      const char* plat = "desktop";
#endif
      const char* want = getenv("WEBLOX_PRETEND_PLATFORM");
      if (want && *want) plat = want;
      failures += !call(inst, "set_pretend_platform", weblox_arg_string(plat));
    }
    failures += !call(inst, "set_roblox_base_url",
                      weblox_arg_string("https://www.roblox.com/"));
    failures += !call(inst, "set_channel", weblox_arg_string(""));
    // The page passes the settings blob as a guest std::string struct, then
    // calls set_account_locales; the order matters because the locale lives in
    // the settings that set_preloaded_flags installs.
    failures += !call(inst, "set_preloaded_flags", weblox_arg_string(settings));
    if (!weblox_embind_call(inst, "set_account_locales",
                            weblox_arg_string("en-us"),
                            weblox_arg_string("en-us"), WEBLOX_ARG_END)) {
      fprintf(stderr, "[prep] embind call set_account_locales failed\n");
      ++failures;
    }
    failures += !call(inst, "set_place_id", weblox_arg_i64(place));
    if (launch_json) {
      if (!weblox_embind_call(inst, "set_launch_params",
                              weblox_arg_string(launch_json),
                              WEBLOX_ARG_END)) {
        fprintf(stderr, "[prep] embind call set_launch_params failed\n");
        ++failures;
      } else {
        fprintf(stderr, "[prep] launch params %s\n", launch_json);
      }
    }
    if (auth_user_id > 0)
      failures += !call(inst, "set_authenticated_user_id",
                        weblox_arg_i64(auth_user_id));
    /* The page reads the browserid field of the RBXEventTrackerV2 cookie;
     * an empty id leaves the realtime session URL at `userhub/?id=`. */
    {
      const char* tracker = "";
#ifdef WEBLOX_USE_HTTP
      tracker = weblox_http_browser_tracker_id();
#endif
      fprintf(stderr, "[prep] browser tracker id %s\n",
              *tracker ? "present" : "absent");
      failures += !call(inst, "set_browser_tracker_id",
                        weblox_arg_string(tracker));
    }
    /* The page enables telemetry when the host allows it and then starts a
     * session (FFlagWebSessionTrackingPersistence2 is True in the live
     * settings).  Both calls are conditional in WasmPlayer.js, so a missing
     * binding must not fail the prepare. */
    if (weblox_embind_call(inst, "set_can_store_telemetry", weblox_arg_i32(1),
                           WEBLOX_ARG_END)) {
      char session[37];
      make_uuid(session);
      if (!weblox_embind_call(inst, "set_session_tracking",
                              weblox_arg_string(session),
                              weblox_arg_string("[]"), WEBLOX_ARG_END)) {
        fprintf(stderr, "[prep] embind call set_session_tracking failed\n");
      } else {
        fprintf(stderr, "[prep] session tracking %s\n", session);
      }
    }
  } else {
    fprintf(stderr, "[prep] WC_NOBIND: skipping embind configuration\n");
  }

  failures += weblox_vfs_bootstrap(inst) != 0;

  fprintf(stderr, "[prep] place=%lld settings_bytes=%u bindings=%d failures=%d\n",
          (long long)place, (unsigned)strlen(settings), weblox_embind_count(),
          failures);
  free(injected);
  free(launch_json);
  free(owned_settings);
  return failures ? -1 : 0;
}
