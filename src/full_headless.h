/* Full-headless mode: engine runs physics, scripts, and the replication
 * network, but every GPU draw/present is short-circuited and every
 * render-only asset fetch (textures, meshes, sounds, particles, shader
 * packs, fonts) is served as an empty/placeholder response. This is the
 * shape mass-farming setups use to keep 50-200 MB resident per instance
 * and 1-3% CPU at 2 fps.
 *
 * Enabled by --full-headless CLI flag or WEBLOX_FULL_HEADLESS=1 env var.
 * Also forces WEBLOX_HEADLESS=1 and WEBLOX_NO_AUDIO=1 on startup. */
#ifndef WEBLOX_FULL_HEADLESS_H
#define WEBLOX_FULL_HEADLESS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Cached at init (first call), then branch-free afterwards. */
int weblox_full_headless(void);

/* URL-suffix check for render-only assets. Returns 1 when the URL points
 * at a texture / mesh / sound / shader / font / particle asset that the
 * farming client never needs. The fetch layer short-circuits these to a
 * zero-byte 200 response. */
int weblox_full_headless_skip_asset(const char* url);

#ifdef __cplusplus
}
#endif

#endif
