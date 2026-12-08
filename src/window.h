// SDL3 window/input layer for the clean C11 host.
//
// The host owns no C++ objects: this header exposes plain C functions that
// main.c can call around engine instantiation and its main loop.  The GL ES
// context is created here; GL entry points are loaded by gl.c through the
// loader returned by weblox_window_gl_loader().
#ifndef WEBLOX_WINDOW_H
#define WEBLOX_WINDOW_H

#include <stdbool.h>
#include <stdint.h>

typedef void* (*weblox_gl_proc_fn)(const char* name);

// Create the SDL window and a GLES 3 context, make it current and load GL.
bool weblox_window_init(int width, int height);

// Drain SDL events, dispatch them to the input imports the engine registered,
// and pump the WebTransport event loop.  Returns false on SDL_EVENT_QUIT.
bool weblox_window_pump(void);

// Swap the SDL GL buffers (present the frame the engine just rendered).
void weblox_window_present(void);

// Sleep between idle host turns without exposing SDL headers to main.c.
void weblox_window_sleep_ms(int ms);

// Current drawable size, in pixels.
void weblox_window_size(int* width, int* height);

// The SDL window's real drawable size, in pixels, independent of the canvas
// size the engine asked for.  Used by the present path to detect a swapchain
// that no longer matches the window.
void weblox_window_pixel_size(int* width, int* height);

// Native SDL_Window pointer, or NULL in headless builds.  Used by the text
// input layer to start/stop SDL text events; callers must not free it.
void* weblox_window_handle(void);

// True after the user requested a quit.
bool weblox_window_should_close(void);

// Ask the main loop to end (the engine left the experience, the GPU was lost).
void weblox_window_request_close(void);

// True while the window is focused and not minimised/hidden.  Used for the
// background FPS cap; always false for a headless (hidden) window.
bool weblox_window_active(void);

// Release GL, the window and SDL.
void weblox_window_shutdown(void);

// SDL_GL_GetProcAddress, used by gl.c to populate the GLAD/GLES dispatch table.
weblox_gl_proc_fn weblox_window_gl_loader(void);

// True when the calling thread has the SDL GL context current.  A draw on a
// thread that does not own the context is a no-op that still counts as a draw,
// which is one measured cause of a black frame with a live GL path.
bool weblox_window_gl_current(void);

// Thread identities for that diagnostic: the thread that owns the GL context
// and the calling thread.
unsigned long weblox_window_gl_thread(void);
unsigned long weblox_window_current_thread(void);

// Offline contract test for the DOM keyboard fields and the text-input editing
// state machine.  Needs no engine, window or guest memory; returns 0 on
// success and prints INPUT_OK.
int weblox_input_self_test(void);

#endif
