/* ABI between the rhyoblox host and a tap library (rhyoblox_tap.dll on
 * Windows, librhyoblox_tap.so on Linux, librhyoblox_tap.dylib on macOS).
 *
 * The host loads the library at startup and calls:
 *    int rhyoblox_tap_init(const struct rhyoblox_tap_host_api* api);
 * returning 0 on success, non-zero on failure. On exit it calls:
 *    void rhyoblox_tap_shutdown(void);  (optional)
 *
 * All setters in rhyoblox_tap_host_api are thread-safe and may be called
 * from any thread the tap library owns. They COPY their arguments; the
 * library keeps ownership of its buffers.
 *
 * JSON contracts follow docs/GAME-TAP.md.
 */
#ifndef RHYOBLOX_TAP_API_H
#define RHYOBLOX_TAP_API_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct rhyoblox_tap_host_api {
  unsigned version;  /* currently 1; refuse unknown versions */

  /* 4x4 row-major world-from-local matrix for the local player.
   * Pass NULL to clear. */
  void (*set_self_cframe)(const double matrix[16]);

  /* Local player identity. name=NULL keeps the current name; user_id<=0
   * keeps the current id; health<0 keeps the current health. */
  void (*set_self_identity)(const char* name, long long user_id,
                            double health);

  /* JSON array of player objects. Shape:
   *   [{"name":"...","user_id":123,"team":"#rrggbb",
   *     "cframe":[16 doubles],"health":N,"distance":N}, ...]
   * The host does not parse this; it inlines it into the sidecar. */
  void (*set_players_json)(const char* json, size_t len);

  /* JSON array of on-screen UIs. Shape:
   *   [{"name":"...","class":"ScreenGui|Frame|TextLabel|...",
   *     "visible":true,"abs_x":N,"abs_y":N,"abs_w":N,"abs_h":N,
   *     "text":"..."}, ...] */
  void (*set_uis_json)(const char* json, size_t len);

  /* Human-readable origin for the inspector header, e.g.
   * "rhyoblox_tap.dll (gl-uniform-tap v1)". */
  void (*set_source)(const char* source);

  /* Current error, or "" to clear. The inspector shows this in the header. */
  void (*set_error)(const char* message);
};

#ifdef __cplusplus
}
#endif

#endif
