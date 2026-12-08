#include "host.h"
#include <stdlib.h>
#include <string.h>

// The instance the library's modules reach through host.h.  It is defined here,
// not in the demo executable, because libwebloxhost.a references it: a consumer
// that links the archive must not be required to define it.
w2c_WebClient* weblox_instance;

int weblox_trace(void) {
  static int cached = -1;
  if (cached < 0) {
    const char* e = getenv("WEBLOX_TRACE");
    cached = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
  }
  return cached;
}

#ifndef WEBLOX_HAVE_SDL3
/* No fibers/workers without SDL3: main is the only thread with an instance.
 * With SDL3 this lives in fibers.c and returns the thread's own instance. */
w2c_WebClient* weblox_current_instance(void) { return weblox_instance; }
#endif

void* weblox_mem_base(void) { return (void*)g_mem.data; }

uint64_t weblox_mem_size(void) { return g_mem.size; }
