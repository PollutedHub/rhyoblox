// Live status for a launcher (Rhyolite's WebClient tab).
//
// --status-file PATH (WEBLOX_STATUS_FILE) makes the client rewrite PATH every
// 2 s with one JSON object: pid, state, place, job, title, fps, frame times,
// memory, GPU objects, HTTP totals, traps, uptime and the exit reason once it
// is known.  The file is replaced atomically (write PATH.tmp, then rename), so
// a reader never sees half a file.
#ifndef WEBLOX_STATUS_H
#define WEBLOX_STATUS_H

typedef struct {
  double fps;
  double frame_avg_ms;
  double frame_worst_ms;
  double mem_ws_gb;
  double mem_commit_gb;
  unsigned gpu_live;
  unsigned long http_ok;
  unsigned long http_failed;
  long traps;
  int threads;
  int fps_cap;
  int headless;
  long long uptime_s;
} weblox_status_numbers;

// "starting", "loading", "in-game", "left", "gpu-lost", "exiting".
void weblox_status_set_state(const char* state);
const char* weblox_status_state(void);

// Why the client is ending (shown by the launcher); empty while running.
void weblox_status_set_exit(int code, const char* reason);

// Rewrite the status file now (no-op without --status-file).
void weblox_status_write(const weblox_status_numbers* n);

#endif
