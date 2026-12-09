// WebGPU backend behind Dawn's C API.  The 0.749 WC.h declares the wgpu* and
// emwgpu* imports; this facade is the single translation point, so no other
// host file needs to know about Dawn.
#ifndef WEBLOX_WEBGPU_H
#define WEBLOX_WEBGPU_H

#include "host.h"

#include <stdbool.h>

bool webgpu_init(void);
bool webgpu_ready(void);
void webgpu_shutdown(void);

// The browser's event loop calls wgpuInstanceProcessEvents continuously; the
// host loop must do the same or Dawn callbacks never fire.
void webgpu_pump(void);

// Opaque WGPUInstance, for future surface/swap-chain integration.
void* webgpu_instance_handle(void);

// Handle for the device created by webgpu_init(), in the same object table the
// wgpu*/emwgpu* imports use.  This is what `emscripten_webgpu_get_device`
// returns to the engine; 0 means no device.
u32 webgpu_device_handle(void);

// Create a WGPU surface from a native window handle.  `display` is used on
// X11/Wayland and ignored elsewhere.  Returns false when Dawn or the platform
// surface descriptor is unavailable; the layer stays inert in that case.
bool webgpu_create_surface(void* native_window, void* native_display);
void* webgpu_surface_handle(void);
/* Android: the window's surface went away (app left the screen) or came
 * back as a new native window.  Presents are skipped while it is gone; the
 * replacement is configured like the engine's last SurfaceConfigure. */
void webgpu_surface_lost(void);
void webgpu_surface_restore(void); /* iOS: the same layer is back on screen */
bool webgpu_surface_replace(void* native_window, void* native_display);
/* The adapter's vendor/device names (host info gpuVendor/gpuRenderer where
 * there is no GL context to ask). */
const char* webgpu_adapter_vendor(void);
const char* webgpu_adapter_renderer(void);

// True when a WebGPU surface owns the window.  The SDL GL swap must be skipped
// only after WebGPU has actually presented: a created surface with zero
// presents means the engine is still on the GL path, and skipping the swap
// leaves the window black.
bool webgpu_surface_active(void);

// Number of frames webgpu_present() has put on the native surface.
u64 webgpu_presents(void);
/* 1 once the GPU device was lost (not by our own shutdown). */
int webgpu_device_lost(void);
/* Time and counts of shader/pipeline creation since the last call; resets. */
void webgpu_take_create_stats(unsigned long long* ns, unsigned* shaders,
                              unsigned* pipelines);
/* Live engine-visible WebGPU objects, and how many emwgpuDelete released or
 * could not release (no known type), for the periodic [health] line. */
void webgpu_object_stats(unsigned* live, unsigned long long* released,
                         unsigned long long* unreleased);

// presentBrowserFrame: the engine hands the device handle, the texture it
// rendered into and a finished command buffer.  Copies the texture to the
// native surface and presents it.  No-op without a surface.
void webgpu_present(u32 device, u32 texture, u32 command_buffer);
// The launcher's loading screen in this window (WEBLOX_COVER=1): call once per
// host loop turn; it presents the newest cover frame and decides when it ends.
void webgpu_cover_tick(void);

// Generic import entry point: arguments are raw wasm ABI values from WC.h.
// Each u64 holds one argument; f32/f64 arrive as their bit pattern and pointer
// arguments as (uintptr_t)args[i].  Recognised names call the matching Dawn C
// function; unknown names log once and return 0.
u32 webgpu_dispatch(const char* name, const u64* args, u32 argc);

#endif
