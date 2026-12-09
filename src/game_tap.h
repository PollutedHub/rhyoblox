/* Game-state tap: a sidecar JSON file published next to --status-file, carrying
 * the live state the Rhyolite inspector panel paints (self CFrame, player
 * list, screen-UI list). The public host collects nothing on its own — it
 * exposes setters and ticks the writer. A loaded tap library
 * (rhyoblox_tap.dll / .so / .dylib) fills them.
 *
 * The file is replaced atomically (write PATH.tmp, then rename), so a reader
 * never sees half a JSON object. Cadence: 10 Hz, driven from the main loop.
 *
 * Path is --game-tap-file PATH or WEBLOX_GAME_TAP_FILE; when both are unset
 * and WEBLOX_STATUS_FILE is set, the default is "<status>.game.json".
 */
#ifndef WEBLOX_GAME_TAP_H
#define WEBLOX_GAME_TAP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Startup/teardown. init loads a tap library if one is configured and opens
 * the sidecar path; both are no-ops when no path is set. */
void weblox_game_tap_init(void);
void weblox_game_tap_shutdown(void);

/* Called from the main loop. Writes the sidecar at ~10 Hz. now_ns is the same
 * clock the status writer uses; game_tap_init uses it to debounce. */
void weblox_game_tap_tick(long long now_ns);

/* Setters the tap library calls. All are safe to call from any thread.
 * Each copies its argument; the caller keeps ownership. A setter not called
 * for 2 s marks its field stale in the next sidecar write. */

/* Row-major 4x4 world-from-local matrix for the local player's CFrame.
 * Pass NULL to clear. */
void weblox_game_tap_set_self_cframe(const double matrix[16]);

/* name, user_id and health for the local player. name=NULL clears name;
 * user_id<=0 clears it; health<0 clears it. */
void weblox_game_tap_set_self_identity(const char* name, long long user_id,
                                       double health);

/* Pre-serialized JSON array of player objects. Each element is the
 * inspector's own shape: {"name":"...","user_id":123,"team":"#rrggbb",
 * "cframe":[16 doubles],"health":N,"distance":N}. The host does not parse
 * the array; it writes it into the sidecar as-is. Pass NULL/0 to clear. */
void weblox_game_tap_set_players_json(const char* json, size_t len);

/* Same contract for on-screen UIs. Element shape:
 * {"name":"...","class":"ScreenGui|Frame|TextLabel|...","visible":true,
 *  "abs_x":N,"abs_y":N,"abs_w":N,"abs_h":N,"text":"..."}. */
void weblox_game_tap_set_uis_json(const char* json, size_t len);

/* Tap-library info for the inspector header. source is a human-readable
 * origin such as "rhyoblox_tap.dll" or "builtin"; pass NULL for none. */
void weblox_game_tap_set_source(const char* source);

/* Report an error from the tap library. Empty string clears it. */
void weblox_game_tap_set_error(const char* message);

/* Host-side GPU tap: called from src/webgpu.c on every wgpuQueueWriteBuffer
 * dispatch. Picks out the view matrix and derives the camera world CFrame
 * from it, publishing to self_cframe. No-op when offset != 0 or size < 64
 * or the first 64 bytes don't look like a view matrix. */
void weblox_game_tap_observe_gpu_upload(unsigned offset,
                                        const void* data, size_t len);

/* UI rect tap: called from src/webgpu.c on every RenderPassEncoderSetScissorRect
 * dispatch. Each visible UI element typically gets its own scissor rect, so
 * these are the on-screen UI bounds published as uis[]. */
void weblox_game_tap_observe_ui_rect(unsigned x, unsigned y,
                                     unsigned w, unsigned h);

/* Frame boundary: called once per CommandEncoderFinish or QueueSubmit so the
 * UI tap can publish the frame's rects and clear its buffer. */
void weblox_game_tap_observe_frame_end(void);

/* RNA replication tap: called from src/webtransport.c on every incoming
 * stream payload. Scans for printable ASCII strings that look like Roblox
 * usernames (3-20 chars, alphanumeric + underscore), builds a rolling table
 * of candidate names and augments players[]. */
void weblox_game_tap_observe_rna_rx(const void* data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
