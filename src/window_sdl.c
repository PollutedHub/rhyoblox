// SDL3 window, GLES context and input pump for the clean C11 host.
//
// Build with WEBLOX_HAVE_SDL3=1 and link SDL3.  Without that define the file
// still compiles: every entry point logs once with a [window] prefix and the
// window layer is inert (useful for headless CI).
//
// Event structs below mirror emscripten/html5.h field-for-field.  They are
// written into guest linear memory through guest.h, and registered wasm
// callbacks are invoked through the engine's own indirect function table (via
// the exported table accessor in WC.h) - no hardcoded indices or addresses.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "host.h"
#include "guest.h"
#include "window.h"
#include "gl.h"
#include "webtransport.h"
#include "webgpu.h"
#include "text_input.h"
#include "websocket.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(WEBLOX_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

#if defined(WEBLOX_HAVE_SDL3)
static SDL_Window* g_window;
static SDL_GLContext g_gl_context;
#endif
static int g_width = 1280, g_height = 720;
/* Android: the canvas is laid out the way Chrome on a phone lays it out.  CSS
 * size = window pixels / screen density, the canvas = CSS size * the
 * effective pixel ratio, which WasmPlayer.js caps at 1.31 on mobile.  The
 * engine renders at the canvas size and the compositor scales it to the
 * screen, so a 2400x1080 phone draws about 1140x510 instead of the whole
 * panel.  Elsewhere CSS size = canvas size and input is in window units. */
static double g_css_w = 1280, g_css_h = 720, g_dpr = 1.0;
static float g_in_scale = 1.0f; /* window units -> CSS px for mouse input */
#if defined(WEBLOX_MOBILE) && defined(WEBLOX_HAVE_SDL3)
static void mobile_layout(void);
#endif
#if defined(__ANDROID__) && defined(WEBLOX_HAVE_SDL3)
static void* g_android_native; /* the ANativeWindow the surface was made on */
static void android_surface_check(void);
#endif
static int g_ready, g_should_close;
// Thread that had the GL context made current.  Recorded through SDL so gl.c
// can tell an engine draw on the context thread from one that is a no-op.
static unsigned long g_gl_thread;

/* ------------------------------------------------------------------------- */
/* Registered engine callbacks                                               */
/* ------------------------------------------------------------------------- */

enum {
  CB_KEYDOWN, CB_KEYUP,
  CB_MOUSEDOWN, CB_MOUSEUP, CB_MOUSEMOVE, CB_MOUSEENTER, CB_MOUSELEAVE, CB_WHEEL,
  CB_TOUCHSTART, CB_TOUCHEND, CB_TOUCHMOVE, CB_TOUCHCANCEL,
  CB_BLUR, CB_FOCUS, CB_POINTERLOCKERROR,
  CB_GAMEPAD_CONNECTED, CB_GAMEPAD_DISCONNECTED, CB_VISIBILITY,
  CB_COUNT
};

static u32 g_callbacks[CB_COUNT];
static u32 g_user_data[CB_COUNT];
/* document.visibilityState: a window is visible until it is minimized or
 * hidden, and visible again once it is restored or shown. */
static int g_visible = 1;
static int g_focused = 1;
/* A keydown that arrives while no text box is focused can open one (`/` or
 * Enter).  The WM_CHAR that follows belongs to that same physical key, and the
 * browser never inserts it into the brand-new input, so drop exactly one text
 * event.  Keyup or a mouse click clears the flag when no character follows. */
static int g_suppress_text_input;

#define WIN_REGISTER(name, kind)                                              \
  u32 w2c_env_##name(struct w2c_env* env, u32 target, u32 user, u32 capture,   \
                     u32 callback, u32 thread) {                              \
    (void)env; (void)target; (void)capture; (void)thread;                      \
    g_callbacks[kind] = callback;                                             \
    g_user_data[kind] = user;                                                 \
    return 0; /* EMSCRIPTEN_RESULT_SUCCESS */                                  \
  }

WIN_REGISTER(emscripten_set_keydown_callback_on_thread, CB_KEYDOWN)
WIN_REGISTER(emscripten_set_keyup_callback_on_thread, CB_KEYUP)
WIN_REGISTER(emscripten_set_mousedown_callback_on_thread, CB_MOUSEDOWN)
WIN_REGISTER(emscripten_set_mouseup_callback_on_thread, CB_MOUSEUP)
WIN_REGISTER(emscripten_set_mousemove_callback_on_thread, CB_MOUSEMOVE)
WIN_REGISTER(emscripten_set_mouseenter_callback_on_thread, CB_MOUSEENTER)
WIN_REGISTER(emscripten_set_mouseleave_callback_on_thread, CB_MOUSELEAVE)
WIN_REGISTER(emscripten_set_wheel_callback_on_thread, CB_WHEEL)
WIN_REGISTER(emscripten_set_touchstart_callback_on_thread, CB_TOUCHSTART)
WIN_REGISTER(emscripten_set_touchend_callback_on_thread, CB_TOUCHEND)
WIN_REGISTER(emscripten_set_touchmove_callback_on_thread, CB_TOUCHMOVE)
WIN_REGISTER(emscripten_set_touchcancel_callback_on_thread, CB_TOUCHCANCEL)
WIN_REGISTER(emscripten_set_blur_callback_on_thread, CB_BLUR)
WIN_REGISTER(emscripten_set_focus_callback_on_thread, CB_FOCUS)
WIN_REGISTER(emscripten_set_pointerlockerror_callback_on_thread, CB_POINTERLOCKERROR)

/* 0.749's loader registers visibilitychange with four arguments
 * (target, callback, userData, thread), not the six the older DOM event
 * helpers take.  There is no DOM, so the target is not validated and the
 * result is always success. */
u32 w2c_env_emscripten_set_visibilitychange_callback_on_thread(
    struct w2c_env* env, u32 target, u32 callback, u32 user_data, u32 thread) {
  (void)env; (void)target; (void)thread;
  g_callbacks[CB_VISIBILITY] = callback;
  g_user_data[CB_VISIBILITY] = user_data;
  return 0;
}

/* WebClient.js returns 1 for `visibilityState === "visible"`, 0 otherwise.
 * In full-headless we LIE and report "visible" — otherwise the engine
 * throttles its own frame pump and input delegate, which broke Test Input
 * and input scripts under --full-headless. There's no canvas to actually
 * show either way, so the lie is harmless. */
u32 w2c_env_emscripten_get_visibility_status(struct w2c_env* env, u32 arg) {
  (void)env; (void)arg;
  if (getenv("WEBLOX_FULL_HEADLESS")) return 1u;
  return g_visible ? 1u : 0u;
}

#define WIN_REGISTER_GAMEPAD(name, kind)                                      \
  u32 w2c_env_##name(struct w2c_env* env, u32 user, u32 capture,               \
                     u32 callback, u32 thread) {                              \
    (void)env; (void)capture; (void)thread;                                   \
    g_callbacks[kind] = callback;                                             \
    g_user_data[kind] = user;                                                 \
    return 0;                                                                 \
  }

WIN_REGISTER_GAMEPAD(emscripten_set_gamepadconnected_callback_on_thread, CB_GAMEPAD_CONNECTED)
WIN_REGISTER_GAMEPAD(emscripten_set_gamepaddisconnected_callback_on_thread, CB_GAMEPAD_DISCONNECTED)

static void window_log_once(const char* what) {
  static char seen[128][96];
  static unsigned n;
  for (unsigned i = 0; i < n; ++i)
    if (!strcmp(seen[i], what)) return;
  if (n < 128) {
    snprintf(seen[n], sizeof seen[n], "%s", what);
    ++n;
  }
  fprintf(stderr, "[window] %s\n", what);
}

/* Invoke a registered wasm callback.  The table comes from the engine's own
 * exported accessor, so no function indices are compiled into this layer. */
#if defined(WEBLOX_HAVE_SDL3)
static void dispatch(u32 kind, int event_type, u32 event_addr) {
  u32 callback = g_callbacks[kind];
  if (!callback || !event_addr || !weblox_instance) return;
  wasm_rt_funcref_table_t* table =
      w2c_WebClient_0x5F_indirect_function_table(weblox_instance);
  if (!table || callback >= table->size) return;
  wasm_rt_funcref_t fn = table->data[callback];
  if (!fn.func) return;
  typedef u32 (*event_cb)(void*, int, u32, u32);
  ((event_cb)fn.func)(fn.module_instance, event_type, event_addr,
                      g_user_data[kind]);
}
#endif /* WEBLOX_HAVE_SDL3 */

/* ------------------------------------------------------------------------- */
/* Guest scratch: event structs are allocated in linear memory per frame      */
/* ------------------------------------------------------------------------- */

#define WIN_SCRATCH 4096
static u32 g_scratch;
static u32 g_scratch_used;

static u32 scratch(u32 n) {
  if (!weblox_instance) return 0;
  if (!g_scratch) g_scratch = w2c_WebClient_malloc(weblox_instance, WIN_SCRATCH);
  if (!g_scratch) return 0;
  if (g_scratch_used + n > WIN_SCRATCH) return 0;
  u32 at = g_scratch + g_scratch_used;
  g_scratch_used += (n + 3u) & ~3u;
  return at;
}

static void put_at(u32 addr, size_t off, const void* src, size_t n) {
  unsigned char* p = guest_ptr(addr + (u32)off, n);
  if (p) memcpy(p, src, n);
}

#if defined(WEBLOX_HAVE_SDL3)
static void put_u32_at(u32 addr, size_t off, u32 v) { put_at(addr, off, &v, 4); }

static void put_i32_at(u32 addr, size_t off, int v) { put_at(addr, off, &v, 4); }
static void put_f64_at(u32 addr, size_t off, double v) { put_at(addr, off, &v, 8); }
static void put_bool_at(u32 addr, size_t off, bool v) { put_at(addr, off, &v, 1); }

static void put_str_at(u32 addr, size_t off, const char* s, size_t cap) {
  unsigned char* p = guest_ptr(addr + (u32)off, cap);
  if (!p) return;
  memset(p, 0, cap);
  if (s) {
    size_t n = strlen(s);
    if (n >= cap) n = cap - 1;
    memcpy(p, s, n);
  }
}
#endif /* WEBLOX_HAVE_SDL3 */

/* emscripten/html5.h layouts (32-bit wasm: double 8, int 4, bool 1). */
typedef struct {
  double timestamp;
  unsigned location;
  bool ctrlKey, shiftKey, altKey, metaKey, repeat;
  unsigned charCode, keyCode, which;
  char key[32], code[32], charValue[32], locale[32];
} EmsKeyboard;

typedef struct {
  double timestamp;
  int screenX, screenY, clientX, clientY;
  bool ctrlKey, shiftKey, altKey, metaKey;
  unsigned short button, buttons;
  int movementX, movementY, targetX, targetY, canvasX, canvasY, padding;
} EmsMouse;

typedef struct {
  EmsMouse mouse;
  double deltaX, deltaY, deltaZ;
  unsigned deltaMode;
} EmsWheel;

typedef struct { char nodeName[128], id[128]; } EmsFocus;

typedef struct {
  int identifier, screenX, screenY, clientX, clientY, pageX, pageY;
  bool isChanged, onTarget;
  int targetX, targetY, canvasX, canvasY;
} EmsTouchPoint;

typedef struct {
  double timestamp;
  int numTouches;
  bool ctrlKey, shiftKey, altKey, metaKey;
  EmsTouchPoint touches[32];
} EmsTouch;

typedef struct {
  double timestamp;
  int numAxes, numButtons;
  double axis[64], analogButton[64];
  bool digitalButton[64];
  bool connected;
  int index;
  char id[64], mapping[64];
} EmsGamepad;

/* ------------------------------------------------------------------------- */
/* SDL event -> guest event structs                                           */
/* ------------------------------------------------------------------------- */

#if defined(WEBLOX_HAVE_SDL3)
/* DOM keyCode is the legacy US-layout virtual-key value.  It is derived from
 * the physical key, not from the produced character: Shift+1 is still 49, and
 * `;` is 186 on every layout.  Keeping this on the scancode is what makes a
 * binding table work the same on AZERTY and Dvorak. */
static u32 dom_keycode(SDL_Scancode sc, SDL_Keycode key) {
  if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z)
    return (u32)('A' + (sc - SDL_SCANCODE_A));
  if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0)
    return (u32)('1' + (sc - SDL_SCANCODE_1));
  if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12)
    return 112u + (u32)(sc - SDL_SCANCODE_F1);
  switch (sc) {
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_RETURN2:
    case SDL_SCANCODE_KP_ENTER: return 13;
    case SDL_SCANCODE_ESCAPE: return 27;
    case SDL_SCANCODE_BACKSPACE: return 8;
    case SDL_SCANCODE_TAB: return 9;
    case SDL_SCANCODE_SPACE: return 32;
    case SDL_SCANCODE_DELETE: return 46;
    case SDL_SCANCODE_INSERT: return 45;
    case SDL_SCANCODE_HOME: return 36;
    case SDL_SCANCODE_END: return 35;
    case SDL_SCANCODE_PAGEUP: return 33;
    case SDL_SCANCODE_PAGEDOWN: return 34;
    case SDL_SCANCODE_PRINTSCREEN: return 44;
    case SDL_SCANCODE_SCROLLLOCK: return 145;
    case SDL_SCANCODE_PAUSE: return 19;
    case SDL_SCANCODE_NUMLOCKCLEAR: return 144;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 16;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 17;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return 18;
    case SDL_SCANCODE_LGUI: return 91;
    case SDL_SCANCODE_RGUI: return 92;
    case SDL_SCANCODE_APPLICATION: return 93;
    case SDL_SCANCODE_CAPSLOCK: return 20;
    case SDL_SCANCODE_GRAVE: return 192;
    case SDL_SCANCODE_MINUS: return 189;
    case SDL_SCANCODE_EQUALS: return 187;
    case SDL_SCANCODE_LEFTBRACKET: return 219;
    case SDL_SCANCODE_RIGHTBRACKET: return 221;
    case SDL_SCANCODE_BACKSLASH: case SDL_SCANCODE_NONUSHASH: return 220;
    case SDL_SCANCODE_SEMICOLON: return 186;
    case SDL_SCANCODE_APOSTROPHE: return 222;
    case SDL_SCANCODE_COMMA: return 188;
    case SDL_SCANCODE_PERIOD: return 190;
    case SDL_SCANCODE_SLASH: return 191;
    case SDL_SCANCODE_KP_0: return 96;
    case SDL_SCANCODE_KP_1: return 97;
    case SDL_SCANCODE_KP_2: return 98;
    case SDL_SCANCODE_KP_3: return 99;
    case SDL_SCANCODE_KP_4: return 100;
    case SDL_SCANCODE_KP_5: return 101;
    case SDL_SCANCODE_KP_6: return 102;
    case SDL_SCANCODE_KP_7: return 103;
    case SDL_SCANCODE_KP_8: return 104;
    case SDL_SCANCODE_KP_9: return 105;
    case SDL_SCANCODE_KP_MULTIPLY: return 106;
    case SDL_SCANCODE_KP_PLUS: return 107;
    case SDL_SCANCODE_KP_MINUS: return 109;
    case SDL_SCANCODE_KP_PERIOD: return 110;
    case SDL_SCANCODE_KP_DIVIDE: return 111;
    case SDL_SCANCODE_LEFT: return 37;
    case SDL_SCANCODE_UP: return 38;
    case SDL_SCANCODE_RIGHT: return 39;
    case SDL_SCANCODE_DOWN: return 40;
    default: break;
  }
  /* Keys with no legacy code (media keys, browser keys) are 0, as in Chrome. */
  (void)key;
  return 0;
}

static unsigned dom_location(SDL_Scancode sc) {
  switch (sc) {
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_LCTRL:
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_LGUI:
      return 1;
    case SDL_SCANCODE_RSHIFT: case SDL_SCANCODE_RCTRL:
    case SDL_SCANCODE_RALT: case SDL_SCANCODE_RGUI:
      return 2;
    case SDL_SCANCODE_KP_0: case SDL_SCANCODE_KP_1: case SDL_SCANCODE_KP_2:
    case SDL_SCANCODE_KP_3: case SDL_SCANCODE_KP_4: case SDL_SCANCODE_KP_5:
    case SDL_SCANCODE_KP_6: case SDL_SCANCODE_KP_7: case SDL_SCANCODE_KP_8:
    case SDL_SCANCODE_KP_9: case SDL_SCANCODE_KP_MULTIPLY:
    case SDL_SCANCODE_KP_PLUS: case SDL_SCANCODE_KP_MINUS:
    case SDL_SCANCODE_KP_PERIOD: case SDL_SCANCODE_KP_DIVIDE:
    case SDL_SCANCODE_KP_ENTER: case SDL_SCANCODE_KP_EQUALS:
      return 3;
    default:
      return 0;
  }
}

/* DOM KeyboardEvent.code names for physical keys.  SDL_GetScancodeName()
 * returns "W", "Up", "1", but a browser reports "KeyW", "ArrowUp", "Digit1";
 * only names like "Space" coincide.  The engine's control bindings key off
 * `code`, which is why jump (Space) worked while WASD and the arrows did not. */
static const char* dom_code(SDL_Scancode sc) {
  if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
    static const char* const letters[26] = {
        "KeyA", "KeyB", "KeyC", "KeyD", "KeyE", "KeyF", "KeyG", "KeyH",
        "KeyI", "KeyJ", "KeyK", "KeyL", "KeyM", "KeyN", "KeyO", "KeyP",
        "KeyQ", "KeyR", "KeyS", "KeyT", "KeyU", "KeyV", "KeyW", "KeyX",
        "KeyY", "KeyZ"};
    return letters[sc - SDL_SCANCODE_A];
  }
  if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
    static const char* const digits[10] = {
        "Digit1", "Digit2", "Digit3", "Digit4", "Digit5",
        "Digit6", "Digit7", "Digit8", "Digit9", "Digit0"};
    return digits[sc - SDL_SCANCODE_1];
  }
  if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) {
    static const char* const fkeys[12] = {"F1",  "F2",  "F3",  "F4",
                                          "F5",  "F6",  "F7",  "F8",
                                          "F9",  "F10", "F11", "F12"};
    return fkeys[sc - SDL_SCANCODE_F1];
  }
  switch (sc) {
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_RETURN2: return "Enter";
    case SDL_SCANCODE_ESCAPE: return "Escape";
    case SDL_SCANCODE_BACKSPACE: return "Backspace";
    case SDL_SCANCODE_TAB: return "Tab";
    case SDL_SCANCODE_SPACE: return "Space";
    case SDL_SCANCODE_MINUS: return "Minus";
    case SDL_SCANCODE_EQUALS: return "Equal";
    case SDL_SCANCODE_LEFTBRACKET: return "BracketLeft";
    case SDL_SCANCODE_RIGHTBRACKET: return "BracketRight";
    case SDL_SCANCODE_BACKSLASH: return "Backslash";
    case SDL_SCANCODE_NONUSHASH: return "IntlBackslash";
    case SDL_SCANCODE_SEMICOLON: return "Semicolon";
    case SDL_SCANCODE_APOSTROPHE: return "Quote";
    case SDL_SCANCODE_GRAVE: return "Backquote";
    case SDL_SCANCODE_COMMA: return "Comma";
    case SDL_SCANCODE_PERIOD: return "Period";
    case SDL_SCANCODE_SLASH: return "Slash";
    case SDL_SCANCODE_CAPSLOCK: return "CapsLock";
    case SDL_SCANCODE_PRINTSCREEN: return "PrintScreen";
    case SDL_SCANCODE_SCROLLLOCK: return "ScrollLock";
    case SDL_SCANCODE_PAUSE: return "Pause";
    case SDL_SCANCODE_INSERT: return "Insert";
    case SDL_SCANCODE_HOME: return "Home";
    case SDL_SCANCODE_PAGEUP: return "PageUp";
    case SDL_SCANCODE_DELETE: return "Delete";
    case SDL_SCANCODE_END: return "End";
    case SDL_SCANCODE_PAGEDOWN: return "PageDown";
    case SDL_SCANCODE_RIGHT: return "ArrowRight";
    case SDL_SCANCODE_LEFT: return "ArrowLeft";
    case SDL_SCANCODE_DOWN: return "ArrowDown";
    case SDL_SCANCODE_UP: return "ArrowUp";
    case SDL_SCANCODE_NUMLOCKCLEAR: return "NumLock";
    case SDL_SCANCODE_KP_DIVIDE: return "NumpadDivide";
    case SDL_SCANCODE_KP_MULTIPLY: return "NumpadMultiply";
    case SDL_SCANCODE_KP_MINUS: return "NumpadSubtract";
    case SDL_SCANCODE_KP_PLUS: return "NumpadAdd";
    case SDL_SCANCODE_KP_ENTER: return "NumpadEnter";
    case SDL_SCANCODE_KP_PERIOD: return "NumpadDecimal";
    case SDL_SCANCODE_KP_EQUALS: return "NumpadEqual";
    case SDL_SCANCODE_KP_COMMA: return "NumpadComma";
    case SDL_SCANCODE_KP_1: return "Numpad1";
    case SDL_SCANCODE_KP_2: return "Numpad2";
    case SDL_SCANCODE_KP_3: return "Numpad3";
    case SDL_SCANCODE_KP_4: return "Numpad4";
    case SDL_SCANCODE_KP_5: return "Numpad5";
    case SDL_SCANCODE_KP_6: return "Numpad6";
    case SDL_SCANCODE_KP_7: return "Numpad7";
    case SDL_SCANCODE_KP_8: return "Numpad8";
    case SDL_SCANCODE_KP_9: return "Numpad9";
    case SDL_SCANCODE_KP_0: return "Numpad0";
    case SDL_SCANCODE_LCTRL: return "ControlLeft";
    case SDL_SCANCODE_LSHIFT: return "ShiftLeft";
    case SDL_SCANCODE_LALT: return "AltLeft";
    case SDL_SCANCODE_LGUI: return "MetaLeft";
    case SDL_SCANCODE_RCTRL: return "ControlRight";
    case SDL_SCANCODE_RSHIFT: return "ShiftRight";
    case SDL_SCANCODE_RALT: return "AltRight";
    case SDL_SCANCODE_RGUI: return "MetaRight";
    case SDL_SCANCODE_APPLICATION: return "ContextMenu";
    default: return SDL_GetScancodeName(sc);
  }
}

/* DOM KeyboardEvent.key is the produced character for printable keys and a
 * named value ("ArrowUp", "Enter", " ") otherwise.  SDL_GetKeyFromScancode
 * applies the OS layout and the modifiers; SDL_GetKeyName alone only names the
 * physical key ("W"/"Up"/"Space""). */
/* SDL's keycode table does not expose the shifted punctuation keys on every
 * platform (Shift+1 comes back as SDLK_1, not `!`).  The DOM value is the
 * produced character, so fill the US ASCII pairs explicitly; `code` remains
 * the physical key and is what game bindings use. */
static const char* us_key_char(SDL_Scancode sc, bool shift) {
  switch (sc) {
    case SDL_SCANCODE_MINUS: return shift ? "_" : "-";
    case SDL_SCANCODE_EQUALS: return shift ? "+" : "=";
    case SDL_SCANCODE_LEFTBRACKET: return shift ? "{" : "[";
    case SDL_SCANCODE_RIGHTBRACKET: return shift ? "}" : "]";
    case SDL_SCANCODE_BACKSLASH: return shift ? "|" : "\\";
    case SDL_SCANCODE_SEMICOLON: return shift ? ":" : ";";
    case SDL_SCANCODE_APOSTROPHE: return shift ? "\"" : "'";
    case SDL_SCANCODE_GRAVE: return shift ? "~" : "`";
    case SDL_SCANCODE_COMMA: return shift ? "<" : ",";
    case SDL_SCANCODE_PERIOD: return shift ? ">" : ".";
    case SDL_SCANCODE_SLASH: return shift ? "?" : "/";
    case SDL_SCANCODE_1: return shift ? "!" : "1";
    case SDL_SCANCODE_2: return shift ? "@" : "2";
    case SDL_SCANCODE_3: return shift ? "#" : "3";
    case SDL_SCANCODE_4: return shift ? "$" : "4";
    case SDL_SCANCODE_5: return shift ? "%" : "5";
    case SDL_SCANCODE_6: return shift ? "^" : "6";
    case SDL_SCANCODE_7: return shift ? "&" : "7";
    case SDL_SCANCODE_8: return shift ? "*" : "8";
    case SDL_SCANCODE_9: return shift ? "(" : "9";
    case SDL_SCANCODE_0: return shift ? ")" : "0";
    default: return NULL;
  }
}

static void dom_key_value(const SDL_KeyboardEvent* ke, char* out, size_t cap) {
  if (!out || !cap) return;
  out[0] = 0;
  const bool shift = (ke->mod & SDL_KMOD_SHIFT) != 0;
  const char* ascii = us_key_char(ke->scancode, shift);
  if (ascii) {
    snprintf(out, cap, "%s", ascii);
    return;
  }
  switch (ke->key) {
    case SDLK_SPACE: snprintf(out, cap, " "); return;
    case SDLK_RETURN: case SDLK_RETURN2: case SDLK_KP_ENTER:
      snprintf(out, cap, "Enter"); return;
    case SDLK_ESCAPE: snprintf(out, cap, "Escape"); return;
    case SDLK_BACKSPACE: snprintf(out, cap, "Backspace"); return;
    case SDLK_TAB: snprintf(out, cap, "Tab"); return;
    case SDLK_DELETE: snprintf(out, cap, "Delete"); return;
    case SDLK_INSERT: snprintf(out, cap, "Insert"); return;
    case SDLK_HOME: snprintf(out, cap, "Home"); return;
    case SDLK_END: snprintf(out, cap, "End"); return;
    case SDLK_PAGEUP: snprintf(out, cap, "PageUp"); return;
    case SDLK_PAGEDOWN: snprintf(out, cap, "PageDown"); return;
    case SDLK_LEFT: snprintf(out, cap, "ArrowLeft"); return;
    case SDLK_RIGHT: snprintf(out, cap, "ArrowRight"); return;
    case SDLK_UP: snprintf(out, cap, "ArrowUp"); return;
    case SDLK_DOWN: snprintf(out, cap, "ArrowDown"); return;
    case SDLK_LSHIFT: case SDLK_RSHIFT: snprintf(out, cap, "Shift"); return;
    case SDLK_LCTRL: case SDLK_RCTRL: snprintf(out, cap, "Control"); return;
    case SDLK_LALT: case SDLK_RALT: snprintf(out, cap, "Alt"); return;
    case SDLK_LGUI: case SDLK_RGUI: snprintf(out, cap, "Meta"); return;
    case SDLK_CAPSLOCK: snprintf(out, cap, "CapsLock"); return;
    case SDLK_NUMLOCKCLEAR: snprintf(out, cap, "NumLock"); return;
    case SDLK_SCROLLLOCK: snprintf(out, cap, "ScrollLock"); return;
    case SDLK_PAUSE: snprintf(out, cap, "Pause"); return;
    case SDLK_PRINTSCREEN: snprintf(out, cap, "PrintScreen"); return;
    case SDLK_APPLICATION: snprintf(out, cap, "ContextMenu"); return;
    case SDLK_KP_0: snprintf(out, cap, "0"); return;
    case SDLK_KP_1: snprintf(out, cap, "1"); return;
    case SDLK_KP_2: snprintf(out, cap, "2"); return;
    case SDLK_KP_3: snprintf(out, cap, "3"); return;
    case SDLK_KP_4: snprintf(out, cap, "4"); return;
    case SDLK_KP_5: snprintf(out, cap, "5"); return;
    case SDLK_KP_6: snprintf(out, cap, "6"); return;
    case SDLK_KP_7: snprintf(out, cap, "7"); return;
    case SDLK_KP_8: snprintf(out, cap, "8"); return;
    case SDLK_KP_9: snprintf(out, cap, "9"); return;
    case SDLK_KP_DIVIDE: snprintf(out, cap, "/"); return;
    case SDLK_KP_MULTIPLY: snprintf(out, cap, "*"); return;
    case SDLK_KP_MINUS: snprintf(out, cap, "-"); return;
    case SDLK_KP_PLUS: snprintf(out, cap, "+"); return;
    case SDLK_KP_PERIOD: snprintf(out, cap, "."); return;
    case SDLK_KP_EQUALS: snprintf(out, cap, "="); return;
    case SDLK_KP_COMMA: snprintf(out, cap, ","); return;
    default: break;
  }
  SDL_Keycode produced = SDL_GetKeyFromScancode(ke->scancode, ke->mod, true);
  const char* name = SDL_GetKeyName(produced ? produced : ke->key);
  if (!name) name = "";
  if (name[0] >= 'A' && name[0] <= 'Z' && name[1] == 0) {
    const bool shift = (ke->mod & SDL_KMOD_SHIFT) != 0;
    const bool caps = ((ke->mod | SDL_GetModState()) & SDL_KMOD_CAPS) != 0;
    out[0] = (char)((shift != caps) ? name[0] : name[0] - 'A' + 'a');
    out[1] = 0;
    return;
  }
  snprintf(out, cap, "%s", name);
}

static void fill_keyboard(u32 at, bool down, const SDL_KeyboardEvent* ke) {
  u32 kc = dom_keycode(ke->scancode, ke->key);
  const unsigned loc = dom_location(ke->scancode);
  put_f64_at(at, offsetof(EmsKeyboard, timestamp), (double)ke->timestamp / 1e6);
  put_u32_at(at, offsetof(EmsKeyboard, location), loc);
  put_bool_at(at, offsetof(EmsKeyboard, ctrlKey), (ke->mod & SDL_KMOD_CTRL) != 0);
  put_bool_at(at, offsetof(EmsKeyboard, shiftKey), (ke->mod & SDL_KMOD_SHIFT) != 0);
  put_bool_at(at, offsetof(EmsKeyboard, altKey), (ke->mod & SDL_KMOD_ALT) != 0);
  put_bool_at(at, offsetof(EmsKeyboard, metaKey), (ke->mod & SDL_KMOD_GUI) != 0);
  put_bool_at(at, offsetof(EmsKeyboard, repeat), ke->repeat != 0);
  put_u32_at(at, offsetof(EmsKeyboard, charCode), down && kc >= 32 && kc < 127 ? kc : 0);
  put_u32_at(at, offsetof(EmsKeyboard, keyCode), kc);
  put_u32_at(at, offsetof(EmsKeyboard, which), kc);
  char keybuf[32];
  dom_key_value(ke, keybuf, sizeof keybuf);
  const char* code = dom_code(ke->scancode);
  put_str_at(at, offsetof(EmsKeyboard, key), keybuf, 32);
  put_str_at(at, offsetof(EmsKeyboard, code), code, 32);
  /* WC_KEY_LOG=1 shows the exact DOM fields the guest receives. */
  if (getenv("WC_KEY_LOG"))
    fprintf(stderr, "[key] %s key=%s code=%s keyCode=%u charCode=%u loc=%u repeat=%d\n",
            down ? "down" : "up", keybuf, code, kc,
            down && kc >= 32 && kc < 127 ? kc : 0, loc, ke->repeat ? 1 : 0);
}

static u32 dom_button(Uint8 button) {
  if (button == 1) return 0; /* left */
  if (button == 2) return 1; /* middle */
  if (button == 3) return 2; /* right */
  return (u32)(button ? button - 1 : 0);
}

static u32 dom_buttons(void) {
  Uint32 mask = SDL_GetMouseState(NULL, NULL);
  u32 bits = 0;
  if (mask & SDL_BUTTON_LMASK) bits |= 1;
  if (mask & SDL_BUTTON_MMASK) bits |= 2;
  if (mask & SDL_BUTTON_RMASK) bits |= 4;
  return bits;
}

static void fill_mouse(u32 at, int x, int y, int dx, int dy, Uint16 button, Uint64 timestamp) {
  put_f64_at(at, offsetof(EmsMouse, timestamp), (double)timestamp / 1e6);
  put_i32_at(at, offsetof(EmsMouse, screenX), x);
  put_i32_at(at, offsetof(EmsMouse, screenY), y);
  put_i32_at(at, offsetof(EmsMouse, clientX), x);
  put_i32_at(at, offsetof(EmsMouse, clientY), y);
  put_bool_at(at, offsetof(EmsMouse, ctrlKey), (SDL_GetModState() & SDL_KMOD_CTRL) != 0);
  put_bool_at(at, offsetof(EmsMouse, shiftKey), (SDL_GetModState() & SDL_KMOD_SHIFT) != 0);
  put_bool_at(at, offsetof(EmsMouse, altKey), (SDL_GetModState() & SDL_KMOD_ALT) != 0);
  put_bool_at(at, offsetof(EmsMouse, metaKey), (SDL_GetModState() & SDL_KMOD_GUI) != 0);
  put_at(at, offsetof(EmsMouse, button), &button, 2);
  Uint16 buttons = (Uint16)dom_buttons();
  put_at(at, offsetof(EmsMouse, buttons), &buttons, 2);
  put_i32_at(at, offsetof(EmsMouse, movementX), dx);
  put_i32_at(at, offsetof(EmsMouse, movementY), dy);
  put_i32_at(at, offsetof(EmsMouse, targetX), x);
  put_i32_at(at, offsetof(EmsMouse, targetY), y);
}

/* Fingers currently down.  A browser touch event lists every touch on the
 * screen with isChanged on the ones this event is about (emscripten's
 * EmscriptenTouchEvent), and the engine's thumbstick and camera drag each
 * follow their own finger, so the list has to hold all of them. */
typedef struct { SDL_FingerID id; float x, y; } live_finger;
static live_finger g_fingers[32];
static int g_nfingers;

static void put_touch_point(u32 at, int i, int id, float fx, float fy, bool changed) {
  size_t p = offsetof(EmsTouch, touches[0]) + (size_t)i * sizeof(EmsTouchPoint);
  int x, y;
#if defined(WEBLOX_MOBILE)
  x = (int)(fx * (float)g_css_w); y = (int)(fy * (float)g_css_h);
#else
  x = (int)(fx * g_width); y = (int)(fy * g_height);
#endif
  put_i32_at(at, p + offsetof(EmsTouchPoint, identifier), id);
  put_i32_at(at, p + offsetof(EmsTouchPoint, screenX), x);
  put_i32_at(at, p + offsetof(EmsTouchPoint, screenY), y);
  put_i32_at(at, p + offsetof(EmsTouchPoint, clientX), x);
  put_i32_at(at, p + offsetof(EmsTouchPoint, clientY), y);
  put_i32_at(at, p + offsetof(EmsTouchPoint, pageX), x);
  put_i32_at(at, p + offsetof(EmsTouchPoint, pageY), y);
  put_bool_at(at, p + offsetof(EmsTouchPoint, isChanged), changed);
  put_bool_at(at, p + offsetof(EmsTouchPoint, onTarget), true);
  put_i32_at(at, p + offsetof(EmsTouchPoint, targetX), x);
  put_i32_at(at, p + offsetof(EmsTouchPoint, targetY), y);
  put_i32_at(at, p + offsetof(EmsTouchPoint, canvasX), x);
  put_i32_at(at, p + offsetof(EmsTouchPoint, canvasY), y);
}

static void fill_touch(u32 at, int type, const SDL_TouchFingerEvent* finger) {
  put_f64_at(at, offsetof(EmsTouch, timestamp), (double)finger->timestamp / 1e6);
  int k = -1;
  for (int i = 0; i < g_nfingers; ++i)
    if (g_fingers[i].id == finger->fingerID) { k = i; break; }
  if (k < 0 && type != SDL_EVENT_FINGER_UP && type != SDL_EVENT_FINGER_CANCELED &&
      g_nfingers < 32) {
    k = g_nfingers++;
    g_fingers[k].id = finger->fingerID;
  }
  if (k >= 0) { g_fingers[k].x = finger->x; g_fingers[k].y = finger->y; }
  int n = 0;
  for (int i = 0; i < g_nfingers && n < 32; ++i, ++n)
    put_touch_point(at, n, (int)g_fingers[i].id, g_fingers[i].x, g_fingers[i].y,
                    g_fingers[i].id == finger->fingerID);
  if (k < 0 && n < 32) /* an up for a finger never seen down */
    put_touch_point(at, n++, (int)finger->fingerID, finger->x, finger->y, true);
  put_i32_at(at, offsetof(EmsTouch, numTouches), n);
  /* the lifted finger is in this event (isChanged) and then leaves the list */
  if ((type == SDL_EVENT_FINGER_UP || type == SDL_EVENT_FINGER_CANCELED) && k >= 0) {
    g_fingers[k] = g_fingers[--g_nfingers];
  }
}

/* The page reads pads through the Gamepad API's "standard" layout, which is
 * not SDL's order: buttons 0-3 A/B/X/Y, 4-5 LB/RB, 6-7 LT/RT (analog), 8-9
 * Back/Start, 10-11 stick clicks, 12-15 d-pad up/down/left/right, 16 Guide;
 * axes 0-3 left x/y, right x/y (triggers are buttons there, not axes).  The
 * host used to copy SDL's indices straight across, so every button past
 * Y and both triggers landed in the wrong slot (2026-12-09). */
#define STD_BUTTONS 17
#define STD_AXES 4
static void fill_std(u32 at, const double* axes, const double* buttons,
                     bool connected, int index, const char* name) {
  put_f64_at(at, offsetof(EmsGamepad, timestamp), (double)SDL_GetTicksNS() / 1e6);
  for (int i = 0; i < STD_AXES; ++i)
    put_f64_at(at, offsetof(EmsGamepad, axis) + sizeof(double) * (size_t)i, axes[i]);
  put_i32_at(at, offsetof(EmsGamepad, numAxes), STD_AXES);
  for (int i = 0; i < STD_BUTTONS; ++i) {
    put_f64_at(at, offsetof(EmsGamepad, analogButton) + sizeof(double) * (size_t)i, buttons[i]);
    put_bool_at(at, offsetof(EmsGamepad, digitalButton) + (size_t)i, buttons[i] > 0.1);
  }
  put_i32_at(at, offsetof(EmsGamepad, numButtons), STD_BUTTONS);
  put_bool_at(at, offsetof(EmsGamepad, connected), connected);
  put_i32_at(at, offsetof(EmsGamepad, index), index);
  put_str_at(at, offsetof(EmsGamepad, id), name ? name : "Gamepad", 64);
  put_str_at(at, offsetof(EmsGamepad, mapping), "standard", 64);
}

static void fill_gamepad(u32 at, SDL_Gamepad* pad, bool connected, int index) {
  if (!pad) return;
  static const SDL_GamepadButton order[STD_BUTTONS] = {
      SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST,
      SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
      SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_INVALID,
      SDL_GAMEPAD_BUTTON_INVALID, SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START,
      SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK,
      SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN,
      SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
      SDL_GAMEPAD_BUTTON_GUIDE};
  double axes[STD_AXES], buttons[STD_BUTTONS];
  axes[0] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) / 32767.0;
  axes[1] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) / 32767.0;
  axes[2] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX) / 32767.0;
  axes[3] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY) / 32767.0;
  for (int i = 0; i < STD_BUTTONS; ++i)
    buttons[i] = order[i] != SDL_GAMEPAD_BUTTON_INVALID && SDL_GetGamepadButton(pad, order[i]) ? 1.0 : 0.0;
  buttons[6] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) / 32767.0;
  buttons[7] = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) / 32767.0;
  fill_std(at, axes, buttons, connected, index, SDL_GetGamepadName(pad));
}

/* Virtual pad (input pipe "pad ..." lines): a standard gamepad that exists
 * once a launcher first uses it, listed after the real ones. */
static SDL_SpinLock g_vpad_lock;
static double g_vpad_axes[STD_AXES], g_vpad_buttons[STD_BUTTONS];
static int g_vpad_on, g_vpad_announced;
static void vpad_snapshot(double* axes, double* buttons) {
  SDL_LockSpinlock(&g_vpad_lock);
  memcpy(axes, g_vpad_axes, sizeof g_vpad_axes);
  memcpy(buttons, g_vpad_buttons, sizeof g_vpad_buttons);
  SDL_UnlockSpinlock(&g_vpad_lock);
}

/* One line per window state change, so a log shows what the user did right
 * before a problem (clicked away, minimised, dragged the window).  Moves are
 * reported once per drag, not per pixel. */
static void log_window_event(const SDL_Event* e) {
  static Uint64 last_move_ns;
  const char* what = NULL;
  switch (e->type) {
    case SDL_EVENT_WINDOW_FOCUS_LOST: what = "focus lost"; break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: what = "focus gained"; break;
    case SDL_EVENT_WINDOW_MINIMIZED: what = "minimized"; break;
    case SDL_EVENT_WINDOW_MAXIMIZED: what = "maximized"; break;
    case SDL_EVENT_WINDOW_RESTORED: what = "restored"; break;
    case SDL_EVENT_WINDOW_HIDDEN: what = "hidden"; break;
    case SDL_EVENT_WINDOW_SHOWN: what = "shown"; break;
    case SDL_EVENT_WINDOW_OCCLUDED: what = "occluded"; break;
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN: what = "fullscreen on"; break;
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: what = "fullscreen off"; break;
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED: what = "moved to another display"; break;
    case SDL_EVENT_WINDOW_MOVED: {
      const Uint64 now = SDL_GetTicksNS();
      if (now - last_move_ns > 1000000000ull) what = "moved";
      last_move_ns = now;
      break;
    }
    default: break;
  }
  if (what) {
    if (e->type == SDL_EVENT_WINDOW_MOVED)
      fprintf(stderr, "[window] %s to %d,%d\n", what, (int)e->window.data1,
              (int)e->window.data2);
    else
      fprintf(stderr, "[window] %s\n", what);
  }
}

static void pump_sdl_events(void) {
  SDL_Event event;
  g_scratch_used = 0;
#if defined(__ANDROID__)
  android_surface_check();
#endif
  if (g_vpad_on != g_vpad_announced) { /* the virtual pad was plugged in / out */
    g_vpad_announced = g_vpad_on;
    int real = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&real);
    if (ids) SDL_free(ids);
    u32 at = scratch(sizeof(EmsGamepad));
    if (at) {
      double axes[STD_AXES], buttons[STD_BUTTONS];
      vpad_snapshot(axes, buttons);
      memset(guest_ptr(at, sizeof(EmsGamepad)), 0, sizeof(EmsGamepad));
      fill_std(at, axes, buttons, g_vpad_on != 0, real, "Rhyolite virtual gamepad");
      dispatch(g_vpad_on ? CB_GAMEPAD_CONNECTED : CB_GAMEPAD_DISCONNECTED,
               g_vpad_on ? 26 : 27, at);
    }
    fprintf(stderr, "[input] virtual gamepad %s\n", g_vpad_on ? "connected" : "removed");
  }
  while (SDL_PollEvent(&event)) {
    log_window_event(&event);
#if defined(__ANDROID__)
    /* the phone's back button: Escape, which opens the game menu like the
     * browser's back gesture does not (SDL would close the activity) */
    if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
        event.key.scancode == SDL_SCANCODE_AC_BACK) {
      event.key.scancode = SDL_SCANCODE_ESCAPE;
      event.key.key = SDLK_ESCAPE;
    }
#endif
    switch (event.type) {
      case SDL_EVENT_QUIT:
      case SDL_EVENT_TERMINATING:
        g_should_close = 1;
        return;
#if defined(WEBLOX_MOBILE)
      case SDL_EVENT_WILL_ENTER_BACKGROUND:
        /* iOS refuses GPU work from the background (the command buffer
         * fails); Android takes the window's surface away */
        fprintf(stderr, "[window] app going to background\n");
        webgpu_surface_lost();
        break;
      case SDL_EVENT_DID_ENTER_FOREGROUND:
        fprintf(stderr, "[window] app back in foreground\n");
#if defined(__ANDROID__)
        android_surface_check();
#else
        webgpu_surface_restore();
#endif
        break;
      case SDL_EVENT_LOW_MEMORY:
        fprintf(stderr, "[window] the system reports low memory\n");
        break;
      case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
#endif
      case SDL_EVENT_WINDOW_RESIZED: {
        int pw = 0, ph = 0;
        if (g_window) SDL_GetWindowSizeInPixels(g_window, &pw, &ph);
        fprintf(stderr, "[window] resized %dx%d pixels=%dx%d\n",
                (int)event.window.data1, (int)event.window.data2, pw, ph);
#if defined(WEBLOX_MOBILE)
        mobile_layout();
#else
        g_width = event.window.data1;
        g_height = event.window.data2;
        g_css_w = g_width; g_css_h = g_height;
#endif
        break;
      }
      case SDL_EVENT_TEXT_EDITING: {
        if (weblox_text_input_focused() && event.edit.text)
          weblox_text_input_preedit(event.edit.text);
        break;
      }
      case SDL_EVENT_TEXT_INPUT: {
        if (getenv("WC_TI_LOG"))
          fprintf(stderr, "[ti] sdl text=\"%s\" focused=%d composing=%d\n",
                  event.text.text ? event.text.text : "",
                  weblox_text_input_focused(), weblox_text_input_composing());
        if (g_suppress_text_input) {
          g_suppress_text_input = 0;
          if (getenv("WC_TI_LOG")) fprintf(stderr, "[ti] suppressed opening text\n");
          break;
        }
        if (weblox_text_input_focused())
          weblox_text_input_commit(event.text.text);
        break;
      }
      case SDL_EVENT_KEY_DOWN:
      case SDL_EVENT_KEY_UP: {
        bool down = event.type == SDL_EVENT_KEY_DOWN;
        /* An active IME owns the keyboard until it commits or cancels: its
         * candidate-selection keys are not game input.  Escape cancels the
         * composition, which is the browser's default action. */
        if (weblox_text_input_composing()) {
          if (down && event.key.key == SDLK_ESCAPE)
            weblox_text_input_cancel_preedit();
          break;
        }
        // WebKeyboard's DOM <input> handles Enter itself: single-line inputs
        // call on_return_pressed(), multiline ones let the newline reach the
        // text value.  The keydown is swallowed there, so do not send it to
        // the engine as a game key while a text box owns the keyboard.
        if (down && weblox_text_input_focused() &&
            (event.key.key == SDLK_RETURN || event.key.key == SDLK_RETURN2 ||
             event.key.key == SDLK_KP_ENTER)) {
          if (!weblox_text_input_multiline()) {
            if (weblox_instance) {
              if (getenv("WC_TI_LOG")) fprintf(stderr, "[ti] return pressed\n");
              w2c_WebClient_on_return_pressed(weblox_instance);
            }
          } else {
            // A textarea's default action is to insert a newline.
            weblox_text_input_commit("\n");
          }
          break;
        }
        // Default actions of the focused DOM input; the engine only observes
        // the resulting input event in the browser, so edit the shadow value
        // and let the keydown continue to bubble below.
        if (down && weblox_text_input_focused()) {
          bool shift = (event.key.mod & SDL_KMOD_SHIFT) != 0;
          switch (event.key.key) {
            case SDLK_BACKSPACE:
              weblox_text_input_key(WEBLOX_TI_KEY_BACKSPACE, shift);
              break;
            case SDLK_DELETE:
              weblox_text_input_key(WEBLOX_TI_KEY_DELETE, shift);
              break;
            case SDLK_LEFT:
              weblox_text_input_key(WEBLOX_TI_KEY_LEFT, shift);
              break;
            case SDLK_RIGHT:
              weblox_text_input_key(WEBLOX_TI_KEY_RIGHT, shift);
              break;
            case SDLK_HOME:
              weblox_text_input_key(WEBLOX_TI_KEY_HOME, shift);
              break;
            case SDLK_END:
              weblox_text_input_key(WEBLOX_TI_KEY_END, shift);
              break;
            default:
              break;
          }
        }
        u32 at = scratch(sizeof(EmsKeyboard));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsKeyboard)), 0, sizeof(EmsKeyboard));
        fill_keyboard(at, down, &event.key);
        int was_focused = weblox_text_input_focused();
        {
          static unsigned g_key_logs;
          if (g_key_logs < 20) {
            ++g_key_logs;
            fprintf(stderr, "[input] key %s %d -> engine %s%s\n", down ? "down" : "up",
                    (int)event.key.scancode,
                    g_callbacks[down ? CB_KEYDOWN : CB_KEYUP] ? "listening" : "NOT listening",
                    was_focused ? " (a text box has focus)" : "");
          }
        }
        dispatch(down ? CB_KEYDOWN : CB_KEYUP,
                 down ? 2 /* KEYDOWN */ : 3 /* KEYUP */, at);
        if (!down) {
          g_suppress_text_input = 0;
        } else if (!was_focused) {
          // The engine may open a text box in response to this key (`/` or
          // Enter) on a later turn.  Whatever character this key produces is
          // not part of the new input's value, exactly as in the browser.
          g_suppress_text_input = 1;
        }
        break;
      }
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP: {
        weblox_pointer_source_mouse();
        g_suppress_text_input = 0;
        u32 at = scratch(sizeof(EmsMouse));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsMouse)), 0, sizeof(EmsMouse));
        Uint16 button = (Uint16)dom_button(event.button.button);
        fill_mouse(at, (int)(event.button.x * g_in_scale),
                   (int)(event.button.y * g_in_scale), 0, 0, button,
                   event.button.timestamp);
        bool down = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        dispatch(down ? CB_MOUSEDOWN : CB_MOUSEUP,
                 down ? 5 /* MOUSEDOWN */ : 6 /* MOUSEUP */, at);
        break;
      }
      case SDL_EVENT_MOUSE_MOTION: {
        weblox_pointer_source_mouse();
        u32 at = scratch(sizeof(EmsMouse));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsMouse)), 0, sizeof(EmsMouse));
        fill_mouse(at, (int)(event.motion.x * g_in_scale),
                   (int)(event.motion.y * g_in_scale),
                   (int)event.motion.xrel, (int)event.motion.yrel, 0xffffu,
                   event.motion.timestamp);
        dispatch(CB_MOUSEMOVE, 8 /* MOUSEMOVE */, at);
        break;
      }
      case SDL_EVENT_MOUSE_WHEEL: {
        weblox_pointer_source_mouse();
        u32 at = scratch(sizeof(EmsWheel));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsWheel)), 0, sizeof(EmsWheel));
        fill_mouse(at, (int)event.wheel.mouse_x, (int)event.wheel.mouse_y, 0, 0,
                   0xffffu, event.wheel.timestamp);
        put_f64_at(at, offsetof(EmsWheel, deltaX), (double)event.wheel.x * 100.0);
        put_f64_at(at, offsetof(EmsWheel, deltaY), -(double)event.wheel.y * 100.0);
        put_f64_at(at, offsetof(EmsWheel, deltaZ), 0.0);
        put_u32_at(at, offsetof(EmsWheel, deltaMode), 0);
        dispatch(CB_WHEEL, 9 /* WHEEL */, at);
        break;
      }
      case SDL_EVENT_FINGER_DOWN:
      case SDL_EVENT_FINGER_UP:
      case SDL_EVENT_FINGER_CANCELED:
      case SDL_EVENT_FINGER_MOTION: {
        weblox_pointer_source_touch();
        int type = event.type == SDL_EVENT_FINGER_DOWN ? 22 :
                   event.type == SDL_EVENT_FINGER_UP ? 23 :
                   event.type == SDL_EVENT_FINGER_CANCELED ? 25 : 24;
        u32 kind = event.type == SDL_EVENT_FINGER_DOWN ? CB_TOUCHSTART :
                   event.type == SDL_EVENT_FINGER_UP ? CB_TOUCHEND :
                   event.type == SDL_EVENT_FINGER_CANCELED ? CB_TOUCHCANCEL : CB_TOUCHMOVE;
        u32 at = scratch(sizeof(EmsTouch));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsTouch)), 0, sizeof(EmsTouch));
        fill_touch(at, (int)event.type, &event.tfinger);
        dispatch(kind, type, at);
        break;
      }
      case SDL_EVENT_PEN_DOWN:
        weblox_pointer_source_pen(1);
        break;
      case SDL_EVENT_PEN_UP:
      case SDL_EVENT_PEN_PROXIMITY_OUT:
        weblox_pointer_source_pen(0);
        break;
      case SDL_EVENT_PEN_MOTION:
      case SDL_EVENT_PEN_AXIS:
      case SDL_EVENT_PEN_BUTTON_DOWN:
      case SDL_EVENT_PEN_BUTTON_UP:
        weblox_pointer_source_pen(-1);
        break;
      case SDL_EVENT_WINDOW_MINIMIZED:
      case SDL_EVENT_WINDOW_HIDDEN:
      case SDL_EVENT_WINDOW_RESTORED:
      case SDL_EVENT_WINDOW_SHOWN: {
        int visible = event.type == SDL_EVENT_WINDOW_RESTORED ||
                      event.type == SDL_EVENT_WINDOW_SHOWN;
        if (visible == g_visible) break;
        g_visible = visible;
        u32 at = scratch(sizeof(EmsFocus));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsFocus)), 0, sizeof(EmsFocus));
        put_str_at(at, offsetof(EmsFocus, nodeName), "document", 128);
        dispatch(CB_VISIBILITY, 21 /* visibilitychange */, at);
        break;
      }
      case SDL_EVENT_WINDOW_FOCUS_GAINED:
      case SDL_EVENT_WINDOW_FOCUS_LOST: {
        u32 at = scratch(sizeof(EmsFocus));
        if (!at) break;
        memset(guest_ptr(at, sizeof(EmsFocus)), 0, sizeof(EmsFocus));
        put_str_at(at, offsetof(EmsFocus, nodeName), "canvas", 128);
        put_str_at(at, offsetof(EmsFocus, id), "canvas", 128);
        bool gained = event.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
        g_focused = gained ? 1 : 0;
        if (!gained) {
          /* The browser drops focus, pointer lock and any IME composition
           * when the page loses focus; do the same instead of leaving the
           * engine with a stuck mouse-look or a half-typed candidate. */
          weblox_text_input_cancel_preedit();
          if (g_window) {
            SDL_SetWindowRelativeMouseMode(g_window, false);
            SDL_ShowCursor();
            SDL_StopTextInput(g_window);
          }
        } else if (g_window && weblox_text_input_focused()) {
          /* The engine still considers the box focused; restart the OS text
           * input that the blur above stopped. */
          SDL_StartTextInput(g_window);
        }
        dispatch(gained ? CB_FOCUS : CB_BLUR, gained ? 13 : 12, at);
        break;
      }
      case SDL_EVENT_GAMEPAD_ADDED:
      case SDL_EVENT_GAMEPAD_REMOVED: {
        SDL_Gamepad* pad = SDL_GetGamepadFromID(event.gdevice.which);
        u32 at = scratch(sizeof(EmsGamepad));
        if (at) {
          memset(guest_ptr(at, sizeof(EmsGamepad)), 0, sizeof(EmsGamepad));
          fill_gamepad(at, pad, event.type == SDL_EVENT_GAMEPAD_ADDED, 0);
          dispatch(event.type == SDL_EVENT_GAMEPAD_ADDED ? CB_GAMEPAD_CONNECTED
                                                        : CB_GAMEPAD_DISCONNECTED,
                   event.type == SDL_EVENT_GAMEPAD_ADDED ? 26 : 27, at);
        }
        if (pad) SDL_CloseGamepad(pad);
        break;
      }
      default:
        break;
    }
  }
}
#endif /* WEBLOX_HAVE_SDL3 */

/* ------------------------------------------------------------------------- */
/* Canvas / capability imports                                                */
/* ------------------------------------------------------------------------- */

u32 w2c_env_emscripten_get_canvas_element_size(struct w2c_env* env, u32 target,
                                                u32 width_ptr, u32 height_ptr) {
  (void)env; (void)target;
  guest_put_u32(width_ptr, (u32)g_width);
  guest_put_u32(height_ptr, (u32)g_height);
  return 0;
}

u32 w2c_env_emscripten_set_canvas_element_size(struct w2c_env* env, u32 target,
                                               u32 width, u32 height) {
  (void)env; (void)target;
  if (width > 1 && height > 1) {
#if defined(WEBLOX_MOBILE)
    /* the canvas size follows the screen (mobile_layout); the engine
     * writing it back must not resize the phone's window */
    (void)width; (void)height;
#else
    g_width = (int)width;
    g_height = (int)height;
    g_css_w = g_width; g_css_h = g_height;
#if defined(WEBLOX_HAVE_SDL3)
    if (g_window) SDL_SetWindowSize(g_window, g_width, g_height);
#endif
#endif
  }
  return 0;
}

u32 w2c_env_emscripten_get_element_css_size(struct w2c_env* env, u32 target,
                                            u32 width_ptr, u32 height_ptr) {
  (void)env; (void)target;
#if defined(WEBLOX_MOBILE)
  double w = g_css_w, h = g_css_h;
#else
  double w = (double)g_width, h = (double)g_height;
#endif
  put_at(width_ptr, 0, &w, 8);
  put_at(height_ptr, 0, &h, 8);
  return 0;
}

f64 w2c_env_emscripten_get_device_pixel_ratio(struct w2c_env* env) {
  (void)env;
#if defined(WEBLOX_MOBILE)
  return g_dpr;
#elif defined(WEBLOX_HAVE_SDL3)
  float scale = g_window ? SDL_GetWindowDisplayScale(g_window) : 1.0f;
  return (f64)scale;
#else
  return 1.0;
#endif
}

f64 w2c_env_get_effective_device_pixel_ratio(struct w2c_env* env) {
  return w2c_env_emscripten_get_device_pixel_ratio(env);
}

#if defined(WEBLOX_MOBILE)
/* a phone: the engine shows its touch controls, as in the phone's browser */
u32 w2c_env_has_keyboard(struct w2c_env* env) { (void)env; return 0; }
u32 w2c_env_has_mouse(struct w2c_env* env) { (void)env; return 0; }
#else
u32 w2c_env_has_keyboard(struct w2c_env* env) { (void)env; return 1; }
u32 w2c_env_has_mouse(struct w2c_env* env) { (void)env; return 1; }
#endif

u32 w2c_env_applyPendingCanvasResize(struct w2c_env* env, u32 a, u32 b) {
  (void)env; (void)a; (void)b;
  return 0;
}

u32 w2c_env_emscripten_request_pointerlock(struct w2c_env* env, u32 target, u32 defer) {
  (void)env; (void)target; (void)defer;
  if (!g_window) return -5; /* EMSCRIPTEN_RESULT_FAILED_NOT_ALLOWED */
  if (!SDL_SetWindowRelativeMouseMode(g_window, true)) {
    fprintf(stderr, "[window] pointer lock failed: %s\n", SDL_GetError());
    return -5;
  }
  /* Chrome hides the OS cursor while pointer lock is active; the game draws
   * its own cursor.  SDL's relative mode hides it on most backends, but not
   * on every X11/Wayland setup. */
  SDL_HideCursor();
  fprintf(stderr, "[window] pointer lock on (relative mouse)\n");
  return 0;
}

u32 w2c_env_emscripten_exit_pointerlock(struct w2c_env* env) {
  (void)env;
  if (g_window) SDL_SetWindowRelativeMouseMode(g_window, false);
  SDL_ShowCursor();
  return 0;
}

u32 w2c_env_emscripten_sample_gamepad_data(struct w2c_env* env) {
  (void)env;
  return 0;
}

u32 w2c_env_emscripten_get_num_gamepads(struct w2c_env* env) {
  (void)env;
#if defined(WEBLOX_HAVE_SDL3)
  int count = 0;
  SDL_JoystickID* pads = SDL_GetGamepads(&count);
  if (pads) SDL_free(pads);
  if (count < 0) count = 0;
  return (u32)count + (g_vpad_announced ? 1u : 0u);
#else
  return 0;
#endif
}

u32 w2c_env_emscripten_get_gamepad_status(struct w2c_env* env, u32 index, u32 out) {
  (void)env;
  u32 at = scratch(sizeof(EmsGamepad));
  if (!at) return -8; /* EMSCRIPTEN_RESULT_INVALID_PARAM */
  memset(guest_ptr(at, sizeof(EmsGamepad)), 0, sizeof(EmsGamepad));
#if defined(WEBLOX_HAVE_SDL3)
  int count = 0;
  SDL_JoystickID* ids = SDL_GetGamepads(&count);
  if (ids && index < (u32)count) {
    SDL_Gamepad* pad = SDL_GetGamepadFromID(ids[index]);
    fill_gamepad(at, pad, true, (int)index);
    if (pad) SDL_CloseGamepad(pad);
  } else if (g_vpad_announced && index == (u32)(count > 0 ? count : 0)) {
    double axes[STD_AXES], buttons[STD_BUTTONS];
    vpad_snapshot(axes, buttons);
    fill_std(at, axes, buttons, true, (int)index, "Rhyolite virtual gamepad");
  }
  if (ids) SDL_free(ids);
#endif
  unsigned char* dst = guest_ptr(out, sizeof(EmsGamepad));
  if (dst) memcpy(dst, guest_ptr(at, sizeof(EmsGamepad)), sizeof(EmsGamepad));
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Public window API                                                          */
/* ------------------------------------------------------------------------- */

#if defined(WEBLOX_HAVE_SDL3) && defined(_WIN32)
/* Background input (2026-12-09).  With WEBLOX_INPUT_PIPE=1 the client reads
 * input lines from \\.\pipe\rhyoblox-input-<pid> and feeds them through the
 * same SDL event path as the real keyboard and mouse, so a launcher (Rhyolite)
 * can drive a WebClient that is behind other windows, minimised or headless -
 * the engine sees exactly what it would see from the user.  The pipe takes
 * local connections only, and only its owner (the same Windows user) may
 * write.  One line per event:
 *   key down|up <SDL scancode>        e.g. "key down 44" (Space)
 *   mouse move <fx> <fy>              position as 0..1 of the window
 *   mouse rel <dx> <dy>               relative movement in pixels (camera)
 *   mouse warp <fx> <fy>              set the position, no movement event
 *   mouse down|up <1|2|3> <fx> <fy>   left, middle, right
 *   wheel <dy>                        +1 = one notch up
 *   pad button <0-16> <0..1>          virtual standard gamepad (6/7 = LT/RT)
 *   pad axis <0-3> <-1..1>            left x/y, right x/y
 *   pad off                           unplug the virtual gamepad */
static SDL_Keymod g_pipe_mod;
static float g_pipe_x, g_pipe_y;

static void pipe_line(char* line) {
  /* the first lines and then every 200th, so a log shows input arriving */
  static unsigned long g_pipe_lines;
  ++g_pipe_lines;
  if (g_pipe_lines <= 20 || g_pipe_lines % 200 == 0)
    fprintf(stderr, "[input] pipe #%lu: %s%s\n", g_pipe_lines, line,
            g_window ? "" : " (dropped: no window)");
  if (!g_window) return;
  SDL_Event e;
  SDL_zero(e);
  const SDL_WindowID wid = SDL_GetWindowID(g_window);
  char verb[16] = {0}, what[16] = {0};
  float a = 0, b = 0;
  int n = 0;
  if (sscanf(line, "key %15s %d", verb, &n) == 2 && n > 0 && n < SDL_SCANCODE_COUNT) {
    const bool down = !strcmp(verb, "down");
    SDL_Keymod bit = 0;
    switch ((SDL_Scancode)n) {
      case SDL_SCANCODE_LSHIFT: bit = SDL_KMOD_LSHIFT; break;
      case SDL_SCANCODE_RSHIFT: bit = SDL_KMOD_RSHIFT; break;
      case SDL_SCANCODE_LCTRL: bit = SDL_KMOD_LCTRL; break;
      case SDL_SCANCODE_RCTRL: bit = SDL_KMOD_RCTRL; break;
      case SDL_SCANCODE_LALT: bit = SDL_KMOD_LALT; break;
      case SDL_SCANCODE_RALT: bit = SDL_KMOD_RALT; break;
      default: break;
    }
    if (bit) g_pipe_mod = down ? (SDL_Keymod)(g_pipe_mod | bit) : (SDL_Keymod)(g_pipe_mod & ~bit);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.timestamp = SDL_GetTicksNS();
    e.key.windowID = wid;
    e.key.scancode = (SDL_Scancode)n;
    e.key.key = SDL_GetKeyFromScancode((SDL_Scancode)n, g_pipe_mod, false);
    e.key.mod = g_pipe_mod;
    e.key.down = down;
    SDL_PushEvent(&e);
    return;
  }
  if (sscanf(line, "mouse rel %f %f", &a, &b) == 2) {
    /* relative movement in pixels: what turns the camera (movementX/Y) */
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.timestamp = SDL_GetTicksNS();
    e.motion.windowID = wid;
    g_pipe_x += a; g_pipe_y += b;
    e.motion.x = g_pipe_x; e.motion.y = g_pipe_y;
    e.motion.xrel = a; e.motion.yrel = b;
    SDL_PushEvent(&e);
    return;
  }
  if (sscanf(line, "mouse warp %f %f", &a, &b) == 2) {
    /* put the pointer somewhere without a movement event (no camera turn) */
    g_pipe_x = a * (float)g_width; g_pipe_y = b * (float)g_height;
    return;
  }
  if (sscanf(line, "mouse move %f %f", &a, &b) == 2) {
    const float x = a * (float)g_width, y = b * (float)g_height;
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.timestamp = SDL_GetTicksNS();
    e.motion.windowID = wid;
    e.motion.x = x; e.motion.y = y;
    e.motion.xrel = x - g_pipe_x; e.motion.yrel = y - g_pipe_y;
    g_pipe_x = x; g_pipe_y = y;
    SDL_PushEvent(&e);
    return;
  }
  if (sscanf(line, "mouse %15s %d %f %f", what, &n, &a, &b) == 4 && n >= 1 && n <= 3) {
    const bool down = !strcmp(what, "down");
    e.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    e.button.timestamp = SDL_GetTicksNS();
    e.button.windowID = wid;
    e.button.button = (Uint8)n;
    e.button.down = down;
    e.button.clicks = 1;
    e.button.x = a * (float)g_width; e.button.y = b * (float)g_height;
    g_pipe_x = e.button.x; g_pipe_y = e.button.y;
    SDL_PushEvent(&e);
    return;
  }
  if (!strncmp(line, "pad ", 4)) {
    int idx = 0;
    if (sscanf(line, "pad button %d %f", &idx, &a) == 2 && idx >= 0 && idx < STD_BUTTONS) {
      SDL_LockSpinlock(&g_vpad_lock);
      g_vpad_buttons[idx] = a < 0 ? 0 : a > 1 ? 1 : a;
      SDL_UnlockSpinlock(&g_vpad_lock);
      g_vpad_on = 1;
    } else if (sscanf(line, "pad axis %d %f", &idx, &a) == 2 && idx >= 0 && idx < STD_AXES) {
      SDL_LockSpinlock(&g_vpad_lock);
      g_vpad_axes[idx] = a < -1 ? -1 : a > 1 ? 1 : a;
      SDL_UnlockSpinlock(&g_vpad_lock);
      g_vpad_on = 1;
    } else if (!strcmp(line, "pad off")) {
      SDL_LockSpinlock(&g_vpad_lock);
      memset(g_vpad_axes, 0, sizeof g_vpad_axes);
      memset(g_vpad_buttons, 0, sizeof g_vpad_buttons);
      SDL_UnlockSpinlock(&g_vpad_lock);
      g_vpad_on = 0;
    }
    return;
  }
  if (sscanf(line, "wheel %f", &a) == 1) {
    e.type = SDL_EVENT_MOUSE_WHEEL;
    e.wheel.timestamp = SDL_GetTicksNS();
    e.wheel.windowID = wid;
    e.wheel.y = a;
    e.wheel.mouse_x = g_pipe_x; e.wheel.mouse_y = g_pipe_y;
    SDL_PushEvent(&e);
    return;
  }
}

static int SDLCALL input_pipe_main(void* arg) {
  (void)arg;
  char name[64];
  snprintf(name, sizeof name, "\\\\.\\pipe\\rhyoblox-input-%lu", (unsigned long)GetCurrentProcessId());
  fprintf(stderr, "[input] background input pipe %s\n", name);
  for (;;) {
    HANDLE h = CreateNamedPipeA(name, PIPE_ACCESS_INBOUND,
                                PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                1, 0, 4096, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "[input] pipe failed (%lu)\n", (unsigned long)GetLastError());
      return 0;
    }
    if (ConnectNamedPipe(h, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
      char buf[4096];
      size_t used = 0;
      DWORD got = 0;
      while (ReadFile(h, buf + used, (DWORD)(sizeof buf - 1 - used), &got, NULL) && got) {
        used += got;
        buf[used] = 0;
        char* start = buf;
        char* nl;
        while ((nl = strchr(start, '\n')) != NULL) {
          *nl = 0;
          if (nl > start && nl[-1] == '\r') nl[-1] = 0;
          pipe_line(start);
          start = nl + 1;
        }
        used = (size_t)(buf + used - start);
        memmove(buf, start, used);
        if (used >= sizeof buf - 1) used = 0; /* a line that long is not input */
      }
    }
    DisconnectNamedPipe(h);
    CloseHandle(h);
  }
}
#endif

#if defined(WEBLOX_MOBILE) && defined(WEBLOX_HAVE_SDL3)
/* See g_css_w above.  WEBLOX_ANDROID_DENSITY is the launcher's
 * DisplayMetrics.density (SDL's display scale is the fallback);
 * WEBLOX_RENDER_SCALE multiplies the 1.31 cap, like WasmPlayer's
 * ?renderScale= (0.5 = faster and blurrier, 2 = sharper and heavier). */
static void mobile_layout(void) {
  int pw = 0, ph = 0;
  if (!g_window || !SDL_GetWindowSizeInPixels(g_window, &pw, &ph) || pw < 2 || ph < 2)
    return;
  double density = 0;
  const char* d = getenv("WEBLOX_ANDROID_DENSITY");
  if (d && *d) density = atof(d);
  if (!(density > 0.5 && density < 8)) density = SDL_GetWindowDisplayScale(g_window);
  if (!(density > 0.5 && density < 8)) density = 1.0;
  double scale = 1.0;
  const char* r = getenv("WEBLOX_RENDER_SCALE");
  if (r && *r) scale = atof(r);
  if (!(scale >= 0.25 && scale <= 3.0)) scale = 1.0;
  double dpr = (density < 1.31 ? density : 1.31) * scale;
  g_css_w = pw / density;
  g_css_h = ph / density;
  g_dpr = dpr;
  g_width = (int)(g_css_w * dpr + 0.5);
  g_height = (int)(g_css_h * dpr + 0.5);
  if (g_width > pw) g_width = pw;   /* never more pixels than the panel */
  if (g_height > ph) g_height = ph;
  g_in_scale = (float)(g_css_w / pw);
  fprintf(stderr, "[window] phone screen %dx%d density %.2f -> css %.0fx%.0f, canvas %dx%d (dpr %.2f)\n",
          pw, ph, density, g_css_w, g_css_h, g_width, g_height, dpr);
}
#endif

#if defined(__ANDROID__) && defined(WEBLOX_HAVE_SDL3)
/* Android hands the app a new native window each time it comes back on
 * screen and takes it away when it leaves; the WebGPU surface goes with it. */
static void android_surface_check(void) {
  if (!g_window) return;
  SDL_PropertiesID props = SDL_GetWindowProperties(g_window);
  void* native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
  if (native == g_android_native) return;
  g_android_native = native;
  if (!native) {
    webgpu_surface_lost();
    return;
  }
  mobile_layout();
  if (webgpu_surface_replace(native, NULL))
    fprintf(stderr, "[window] new android surface\n");
}
#endif

bool weblox_window_init(int width, int height) {
  if (width > 0) g_width = width;
  if (height > 0) g_height = height;
  /* WC_WINDOW_SIZE=WxH overrides the initial canvas/window size.  Useful when
   * diagnosing swapchain recreation after the engine resizes the canvas. */
  const char* want = getenv("WC_WINDOW_SIZE");
  int ow = 0, oh = 0;
  if (want && sscanf(want, "%dx%d", &ow, &oh) == 2 && ow > 1 && oh > 1) {
    g_width = ow;
    g_height = oh;
  }
#if defined(WEBLOX_HAVE_SDL3)
  // Keep SIGTERM/SIGINT available to the host so bounded test runs can be
  // killed; SDL otherwise installs graceful shutdown handlers for them.
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
  /* Prefer X11 (XWayland) on Linux: the WebGPU surface and the engine's
   * renderer both work there.  Fall back to Wayland if X11 is unavailable. */
#if defined(__ANDROID__)
  /* Landscape like the Roblox app; touches are not also sent as mouse
   * events (the engine would see every tap twice); the back button reaches
   * the pump (Escape) instead of closing the activity.  With
   * WEBLOX_ANDROID_BACKGROUND=1 the game keeps running while another app is
   * on screen (the launcher holds a foreground service for that). */
  {
    const char* o = getenv("WEBLOX_ANDROID_ORIENTATION");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, o && *o ? o : "LandscapeLeft LandscapeRight");
    const char* bg = getenv("WEBLOX_ANDROID_BACKGROUND");
    SDL_SetHint(SDL_HINT_ANDROID_BLOCK_ON_PAUSE, bg && *bg == '1' ? "0" : "1");
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
  }
#elif defined(WEBLOX_IOS)
  /* iPhone: landscape, touches only as touches, the home indicator dims
   * until swiped twice so a swipe near the edge stays game input */
  {
    const char* o = getenv("WEBLOX_ANDROID_ORIENTATION");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, o && *o ? o : "LandscapeLeft LandscapeRight");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    SDL_SetHint(SDL_HINT_IOS_HIDE_HOME_INDICATOR, "2");
  }
#endif
#if defined(__linux__) && !defined(__ANDROID__)
  if (!SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "x11") ||
      !SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
    SDL_Quit();
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
      fprintf(stderr, "[window] SDL_Init failed: %s\n", SDL_GetError());
      return false;
    }
  }
#else
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMEPAD)) {
    fprintf(stderr, "[window] SDL_Init failed: %s\n", SDL_GetError());
    return false;
  }
#endif
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
  SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
  /* --title (WEBLOX_TITLE) names the window, e.g. after the account, so a
   * launcher can tell several clients apart.  --headless (WEBLOX_HEADLESS)
   * keeps the window hidden: the engine still runs and renders into the
   * surface, nothing is shown. */
  const char* title_opt = getenv("WEBLOX_TITLE");
  char title[256];
  if (title_opt && *title_opt)
    snprintf(title, sizeof title, "%s - rhyoblox", title_opt);
  else
    snprintf(title, sizeof title, "rhyoblox");
  const char* headless_opt = getenv("WEBLOX_HEADLESS");
  const int headless = headless_opt && *headless_opt && strcmp(headless_opt, "0") != 0;
#if defined(__ANDROID__)
  /* No GLES context: an Android window takes one GPU producer, and Dawn's
   * Vulkan swapchain is it.  The GL imports only answer name queries. */
  SDL_WindowFlags wflags = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE;
  (void)headless;
#elif defined(WEBLOX_IOS)
  /* iPhone: a Metal view (Dawn's backend there), full pixel density */
  SDL_WindowFlags wflags = SDL_WINDOW_FULLSCREEN | SDL_WINDOW_RESIZABLE |
                           SDL_WINDOW_METAL | SDL_WINDOW_HIGH_PIXEL_DENSITY;
  (void)headless;
#else
  SDL_WindowFlags wflags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
  if (headless) wflags |= SDL_WINDOW_HIDDEN;
#endif
  g_window = SDL_CreateWindow(title, g_width, g_height, wflags);
  if (!g_window) {
    fprintf(stderr, "[window] SDL_CreateWindow failed: %s\n", SDL_GetError());
    return false;
  }
#if defined(_WIN32)
  {
    const char* ip = getenv("WEBLOX_INPUT_PIPE");
    if (ip && *ip == '1') {
      SDL_Thread* t = SDL_CreateThread(input_pipe_main, "rbx-input-pipe", NULL);
      if (t) SDL_DetachThread(t);
    }
  }
#endif
#if defined(WEBLOX_MOBILE)
  g_gl_thread = (unsigned long)SDL_GetCurrentThreadID();
  mobile_layout();
#else
  g_gl_context = SDL_GL_CreateContext(g_window);
  if (!g_gl_context || !SDL_GL_MakeCurrent(g_window, g_gl_context)) {
    fprintf(stderr, "[window] GLES context failed: %s\n", SDL_GetError());
    return false;
  }
  g_gl_thread = (unsigned long)SDL_GetCurrentThreadID();
  SDL_GL_SetSwapInterval(1);
  if (!gl_init(weblox_window_gl_loader())) {
    fprintf(stderr, "[window] GL loader failed\n");
    return false;
  }
#endif
#if defined(WEBLOX_HAVE_DAWN)
  /* WebGPU is optional: a failed adapter/device/surface only logs, it never
   * prevents the GLES window (or the smoke test) from running. */
  if (webgpu_init()) {
    void* native = NULL;
    void* display = NULL;
    SDL_PropertiesID props = SDL_GetWindowProperties(g_window);
#if defined(_WIN32)
    native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
#elif defined(__ANDROID__)
    native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    g_android_native = native;
#elif defined(WEBLOX_IOS)
    /* Dawn's Metal surface takes the CAMetalLayer of SDL's Metal view */
    (void)props;
    {
      SDL_MetalView mv = SDL_Metal_CreateView(g_window);
      native = mv ? SDL_Metal_GetLayer(mv) : NULL;
      if (!native) fprintf(stderr, "[window] no Metal layer: %s\n", SDL_GetError());
    }
#elif defined(__APPLE__)
    native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, NULL);
#elif defined(__linux__)
    native = (void*)(uintptr_t)SDL_GetNumberProperty(
        props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL);
    if (!native) {
      /* Fall back to Wayland when X11/XWayland is unavailable. */
      native = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
      display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    }
#endif
    if (native) webgpu_create_surface(native, display);
  }
#endif
#if defined(WEBLOX_MOBILE)
  if (0) {
#else
  if (headless) {
#endif
    g_visible = 0;
    g_focused = 0;
    fprintf(stderr, "[window] headless: window stays hidden\n");
  } else {
    SDL_ShowWindow(g_window);
  }
  g_ready = 1;
  fprintf(stderr, "[window] SDL3 GLES window %dx%d ready\n", g_width, g_height);
  return true;
#else
  window_log_once("SDL3 not compiled in (headless mode)");
  return false;
#endif
}

bool weblox_window_pump(void) {
  weblox_websocket_pump();
  wt_pump();
#if defined(WEBLOX_HAVE_SDL3)
  if (g_ready) pump_sdl_events();
#endif
  return !g_should_close;
}

// WC_SCREENSHOT=<path> [WC_SCREENSHOT_FRAME=N]: read the default framebuffer
// on present N (default 1) and write a binary PPM.  Wayland sessions deny
// external screenshot tools, so the only reliable capture is inside the GL
// context.  Diagnostic only; unset means no work.
static void screenshot_if_requested(void) {
#if defined(WEBLOX_HAVE_SDL3)
  static unsigned long frame;
  static int done;
  const char* path = getenv("WC_SCREENSHOT");
  if (!path || !*path || done) {
    ++frame;
    return;
  }
  const char* want_s = getenv("WC_SCREENSHOT_FRAME");
  const unsigned long want = want_s ? strtoul(want_s, NULL, 10) : 1;
  if (++frame < want) return;
  done = 1;
  int w = 0, h = 0;
  SDL_GetWindowSizeInPixels(g_window, &w, &h);
  if (w <= 0 || h <= 0) return;
  unsigned char* px = malloc((size_t)w * (size_t)h * 4u);
  typedef void (*read_pixels_fn)(int, int, int, int, unsigned, unsigned, void*);
  read_pixels_fn read_pixels =
      (read_pixels_fn)SDL_GL_GetProcAddress("glReadPixels");
  if (!px || !read_pixels) {
    free(px);
    return;
  }
  typedef void (*clear_color_fn)(float, float, float, float);
  typedef void (*clear_fn)(unsigned);
  typedef unsigned (*get_error_fn)(void);
  if (getenv("WC_CLEAR_RED")) {
    clear_color_fn clear_color =
        (clear_color_fn)SDL_GL_GetProcAddress("glClearColor");
    clear_fn clear = (clear_fn)SDL_GL_GetProcAddress("glClear");
    if (clear_color && clear) {
      clear_color(1.0f, 0.0f, 0.0f, 1.0f);
      clear(0x4000u /* GL_COLOR_BUFFER_BIT */);
    }
  }
  typedef void (*pixel_store_fn)(unsigned, int);
  pixel_store_fn pixel_store =
      (pixel_store_fn)SDL_GL_GetProcAddress("glPixelStorei");
  get_error_fn get_error = (get_error_fn)SDL_GL_GetProcAddress("glGetError");
  /* A stale error from the engine is not evidence that readPixels failed. */
  if (get_error)
    for (int i = 0; i < 32 && get_error() != 0; ++i) {
    }
  if (pixel_store) pixel_store(0x0D05u /* GL_PACK_ALIGNMENT */, 1);
  read_pixels(0, 0, w, h, 0x1908u /* GL_RGBA */, 0x1401u /* GL_UNSIGNED_BYTE */,
              px);
  fprintf(stderr, "[gl] readpixels %dx%d err=%u px0=%02x%02x%02x\n", w, h,
          get_error ? get_error() : 0u, px[0], px[1], px[2]);
  FILE* f = fopen(path, "wb");
  if (f) {
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; --y)
      for (int x = 0; x < w; ++x)
        fwrite(px + ((size_t)y * (size_t)w + (size_t)x) * 4u, 1, 3, f);
    fclose(f);
    fprintf(stderr, "[gl] screenshot %dx%d frame=%lu -> %s\n", w, h, frame,
            path);
  }
  free(px);
#endif
}

void weblox_window_present(void) {
#if defined(WEBLOX_HAVE_SDL3)
  /* With WebGPU the engine presented into the Vulkan surface already.  A GL
   * swap here would put a black GL backbuffer in front of it; the GL drawable
   * was created at the initial window width, which is why only the rightmost
   * 1366-1280 = 86 px of the Vulkan image used to show (measured 2026-12-05).
   * A created surface is not enough: on 2026-12-06 the engine created one and
   * then drew 279k GL frames with presents=0, and this early return left the
   * window black.  Skip the swap only once WebGPU has put a frame on screen. */
  /* On Wayland, skip the GL swap to avoid compositor issues. */
  static int is_wayland = -1;
  if (is_wayland < 0) {
    const char* drv = SDL_GetCurrentVideoDriver();
    is_wayland = (drv && !strcmp(drv, "wayland")) ? 1 : 0;
  }
  if (is_wayland) return;
  if (webgpu_surface_active() && webgpu_presents() > 0) return;
#if defined(WEBLOX_MOBILE)
  return; /* no GL context to swap */
#endif
  screenshot_if_requested();
  if (g_ready && g_window) SDL_GL_SwapWindow(g_window);
#else
  window_log_once("present (no window)");
#endif
}

void weblox_window_sleep_ms(int ms) {
#if defined(WEBLOX_HAVE_SDL3)
  if (ms > 0) SDL_Delay((Uint32)ms);
#else
  (void)ms;
#endif
}

void weblox_window_size(int* width, int* height) {
  if (width) *width = g_width;
  if (height) *height = g_height;
}

void weblox_window_pixel_size(int* width, int* height) {
  int w = 0, h = 0;
#if defined(WEBLOX_HAVE_SDL3)
  if (g_window) SDL_GetWindowSizeInPixels(g_window, &w, &h);
#endif
  if (width) *width = w;
  if (height) *height = h;
}

void* weblox_window_handle(void) {
#if defined(WEBLOX_HAVE_SDL3)
  return (void*)g_window;
#else
  return NULL;
#endif
}

bool weblox_window_should_close(void) { return g_should_close != 0; }

void weblox_window_request_close(void) { g_should_close = 1; }

bool weblox_window_active(void) { return g_visible && g_focused; }

void weblox_window_shutdown(void) {
#if defined(WEBLOX_HAVE_SDL3)
  gl_shutdown();
  webgpu_shutdown();
  wt_shutdown();
  if (g_gl_context) {
    SDL_GL_MakeCurrent(NULL, NULL);
    SDL_GL_DestroyContext(g_gl_context);
    g_gl_context = NULL;
  }
  if (g_window) {
    SDL_DestroyWindow(g_window);
    g_window = NULL;
  }
  if (g_scratch && weblox_instance) {
    w2c_WebClient_free(weblox_instance, g_scratch);
    g_scratch = 0;
  }
  SDL_Quit();
#else
  window_log_once("shutdown (no window)");
#endif
  memset(g_callbacks, 0, sizeof g_callbacks);
  g_ready = 0;
}

bool weblox_window_gl_current(void) {
#if defined(WEBLOX_HAVE_SDL3)
  return SDL_GL_GetCurrentContext() != NULL;
#else
  return false;
#endif
}

unsigned long weblox_window_gl_thread(void) { return g_gl_thread; }

unsigned long weblox_window_current_thread(void) {
#if defined(WEBLOX_HAVE_SDL3)
  return (unsigned long)SDL_GetCurrentThreadID();
#else
  return 0;
#endif
}

weblox_gl_proc_fn weblox_window_gl_loader(void) {
#if defined(WEBLOX_HAVE_SDL3)
  return (weblox_gl_proc_fn)SDL_GL_GetProcAddress;
#else
  window_log_once("GL loader unavailable (SDL3 not compiled in)");
  return NULL;
#endif
}

/* ------------------------------------------------------------------------- */
/* Offline contract test                                                     */
/* ------------------------------------------------------------------------- */

#if defined(WEBLOX_HAVE_SDL3)
typedef struct {
  SDL_Scancode sc;
  SDL_Keycode key;
  SDL_Keymod mod;
  const char* code;
  const char* keyv;
  u32 keycode;
  unsigned location;
} dom_key_case;

static int key_case_fails(const dom_key_case* c) {
  SDL_KeyboardEvent ev;
  memset(&ev, 0, sizeof ev);
  ev.scancode = c->sc;
  ev.key = c->key;
  ev.mod = c->mod;
  char keybuf[32];
  dom_key_value(&ev, keybuf, sizeof keybuf);
  const char* code = dom_code(c->sc);
  const u32 kc = dom_keycode(c->sc, c->key);
  const unsigned loc = dom_location(c->sc);
  int fails = 0;
  if (strcmp(code, c->code)) {
    fprintf(stderr, "[input-test] sc=%d code=%s want %s\n", (int)c->sc, code,
            c->code);
    ++fails;
  }
  if (strcmp(keybuf, c->keyv)) {
    fprintf(stderr, "[input-test] sc=%d key=%s want %s\n", (int)c->sc, keybuf,
            c->keyv);
    ++fails;
  }
  if (kc != c->keycode) {
    fprintf(stderr, "[input-test] sc=%d keyCode=%u want %u\n", (int)c->sc, kc,
            c->keycode);
    ++fails;
  }
  if (loc != c->location) {
    fprintf(stderr, "[input-test] sc=%d location=%u want %u\n", (int)c->sc,
            loc, c->location);
    ++fails;
  }
  return fails;
}
#endif /* WEBLOX_HAVE_SDL3 */

int weblox_input_self_test(void) {
  int fails = 0;
#if defined(WEBLOX_HAVE_SDL3)
  /* SDL_GetKeyFromScancode needs the keyboard keymap; the event subsystem is
   * enough and works headless. */
  const bool sdl_was_init = SDL_WasInit(SDL_INIT_EVENTS) != 0;
  if (!sdl_was_init && !SDL_Init(SDL_INIT_EVENTS)) {
    fprintf(stderr, "[input-test] SDL_Init: %s\n", SDL_GetError());
    return 1;
  }
  static const dom_key_case cases[] = {
      {SDL_SCANCODE_W, SDLK_W, 0, "KeyW", "w", 87, 0},
      {SDL_SCANCODE_W, SDLK_W, SDL_KMOD_SHIFT, "KeyW", "W", 87, 0},
      {SDL_SCANCODE_1, SDLK_1, SDL_KMOD_SHIFT, "Digit1", "!", 49, 0},
      {SDL_SCANCODE_SLASH, SDLK_SLASH, 0, "Slash", "/", 191, 0},
      {SDL_SCANCODE_SEMICOLON, SDLK_SEMICOLON, 0, "Semicolon", ";", 186, 0},
      {SDL_SCANCODE_SPACE, SDLK_SPACE, 0, "Space", " ", 32, 0},
      {SDL_SCANCODE_LEFT, SDLK_LEFT, 0, "ArrowLeft", "ArrowLeft", 37, 0},
      {SDL_SCANCODE_KP_1, SDLK_KP_1, 0, "Numpad1", "1", 97, 3},
      {SDL_SCANCODE_F5, SDLK_F5, 0, "F5", "F5", 116, 0},
      {SDL_SCANCODE_RETURN, SDLK_RETURN, 0, "Enter", "Enter", 13, 0},
      {SDL_SCANCODE_BACKSPACE, SDLK_BACKSPACE, 0, "Backspace", "Backspace", 8, 0},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i)
    fails += key_case_fails(&cases[i]);
  if (!sdl_was_init) SDL_QuitSubSystem(SDL_INIT_EVENTS);
#endif
  fails += weblox_text_input_self_test();
  if (!fails) printf("INPUT_OK\n");
  return fails ? 1 : 0;
}
