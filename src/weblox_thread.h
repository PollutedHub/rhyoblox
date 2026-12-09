/* SDL_CreateThread with a desktop-sized stack on phones.  iOS gives a new
 * thread 512 KiB and Android 1 MiB, desktops 8 MiB, which is what the
 * engine's threads were measured with; the iPhone's worker threads died at
 * start-up with 512 KiB (2026-12-09).  Elsewhere this is SDL_CreateThread. */
#ifndef WEBLOX_THREAD_H
#define WEBLOX_THREAD_H
#include "host.h"
#include <SDL3/SDL.h>

static inline SDL_Thread* weblox_create_thread(SDL_ThreadFunction fn, const char* name, void* data) {
#if defined(WEBLOX_MOBILE)
  SDL_PropertiesID p = SDL_CreateProperties();
  SDL_SetPointerProperty(p, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, (void*)fn);
  SDL_SetStringProperty(p, SDL_PROP_THREAD_CREATE_NAME_STRING, name);
  SDL_SetPointerProperty(p, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, data);
  SDL_SetNumberProperty(p, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 16 * 1024 * 1024);
  SDL_Thread* t = SDL_CreateThreadWithProperties(p);
  SDL_DestroyProperties(p);
  return t;
#else
  return SDL_CreateThread(fn, name, data);
#endif
}
#endif
