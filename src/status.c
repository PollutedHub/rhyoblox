// See status.h.
#include "status.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#define weblox_getpid() ((long)_getpid())
#else
#include <unistd.h>
#define weblox_getpid() ((long)getpid())
#endif

static char g_state[32] = "starting";
static char g_exit_reason[256];
static int g_exit_code = -1;

void weblox_status_set_state(const char* state) {
  if (!state || !*state || !strcmp(g_state, state)) return;
  snprintf(g_state, sizeof g_state, "%s", state);
  fprintf(stderr, "[status] %s\n", g_state);
}

const char* weblox_status_state(void) { return g_state; }

void weblox_status_set_exit(int code, const char* reason) {
  g_exit_code = code;
  snprintf(g_exit_reason, sizeof g_exit_reason, "%s", reason ? reason : "");
}

// JSON string body: quotes, backslashes and control characters escaped.
static void put_json_string(FILE* f, const char* s) {
  fputc('"', f);
  for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; ++p) {
    if (*p == '"' || *p == '\\') {
      fputc('\\', f);
      fputc(*p, f);
    } else if (*p < 0x20) {
      fprintf(f, "\\u%04x", *p);
    } else {
      fputc(*p, f);
    }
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

void weblox_status_write(const weblox_status_numbers* n) {
  const char* path = getenv("WEBLOX_STATUS_FILE");
  if (!path || !*path || !n) return;
  char tmp[1024];
  if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) return;
  FILE* f = fopen(tmp, "wb");
  if (!f) return;
  const char* place = getenv("WC_PLACE");
  const char* job = getenv("WC_JOB_ID");
  const char* title = getenv("WEBLOX_TITLE");
  fprintf(f, "{\"pid\":%ld,\"state\":", weblox_getpid());
  put_json_string(f, g_state);
  int place_ok = place && *place;
  for (const char* p = place; place_ok && *p; ++p)
    if (*p < '0' || *p > '9') place_ok = 0;
  fprintf(f, ",\"place\":%s", place_ok ? place : "0");
  fputs(",\"job\":", f);
  put_json_string(f, job);
  fputs(",\"title\":", f);
  put_json_string(f, title);
  fprintf(f,
          ",\"fps\":%.1f,\"frame_avg_ms\":%.1f,\"frame_worst_ms\":%.0f"
          ",\"mem_ws_gb\":%.2f,\"mem_commit_gb\":%.2f,\"gpu_live\":%u"
          ",\"http_ok\":%lu,\"http_failed\":%lu,\"traps\":%ld,\"threads\":%d"
          ",\"fps_cap\":%d,\"headless\":%s,\"uptime_s\":%lld"
          ",\"exit_code\":%d,\"exit_reason\":",
          n->fps, n->frame_avg_ms, n->frame_worst_ms, n->mem_ws_gb,
          n->mem_commit_gb, n->gpu_live, n->http_ok, n->http_failed, n->traps,
          n->threads, n->fps_cap, n->headless ? "true" : "false", n->uptime_s,
          g_exit_code);
  put_json_string(f, g_exit_reason);
  fputs("}\n", f);
  const int ok = fflush(f) == 0;
  fclose(f);
  if (!ok || replace_file(tmp, path) != 0) remove(tmp);
}
