#include "ua.h"

#include <stdio.h>
#include <stdlib.h>

#if defined(WEBLOX_IOS)
/* Safari on an iPhone (iOS 18); "Mobile" is what WasmPlayer.js's
 * isMobileDevice() and the 1.31 pixel-ratio cap key off there. */
#define WEBLOX_DEFAULT_UA                                                    \
  "Mozilla/5.0 (iPhone; CPU iPhone OS 18_0 like Mac OS X) AppleWebKit/605.1.15 " \
  "(KHTML, like Gecko) Version/18.0 Mobile/15E148 Safari/604.1"
#elif defined(__ANDROID__)
/* Chrome on Android with the reduced UA ("Android 10; K" is what Chrome
 * sends for every phone); WasmPlayer.js keys its mobile path off "Android". */
#define WEBLOX_DEFAULT_UA                                                    \
  "Mozilla/5.0 (Linux; Android 10; K) AppleWebKit/537.36 (KHTML, like Gecko) " \
  "Chrome/158.0.0.0 Mobile Safari/537.36"
#else
#define WEBLOX_DEFAULT_UA                                                    \
  "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "  \
  "Chrome/158.0.0.0 Safari/537.36"
#endif

#define WEBLOX_DEFAULT_RBX_UA "Roblox/Web"

const char* weblox_user_agent(void) {
  static char value[512];
  static int loaded;
  if (!loaded) {
    loaded = 1;
    const char* e = getenv("WC_USER_AGENT");
    snprintf(value, sizeof value, "%s",
             (e && *e) ? e : WEBLOX_DEFAULT_UA);
  }
  return value;
}

const char* weblox_rbx_user_agent(void) {
  static char value[128];
  static int loaded;
  if (!loaded) {
    loaded = 1;
    const char* e = getenv("WC_RBX_USER_AGENT");
    snprintf(value, sizeof value, "%s",
             (e && *e) ? e : WEBLOX_DEFAULT_RBX_UA);
  }
  return value;
}
