/* See full_headless.h. */
#include "full_headless.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int g_state = -1;  /* -1 uninit, 0 off, 1 on */

static int env_truthy(const char* k) {
  const char* v = getenv(k);
  if (!v || !*v) return 0;
  if (!strcmp(v, "0") || !strcmp(v, "false") || !strcmp(v, "no")) return 0;
  return 1;
}

int weblox_full_headless(void) {
  if (g_state < 0) g_state = env_truthy("WEBLOX_FULL_HEADLESS");
  return g_state;
}

/* Case-insensitive ".ext" test. */
static int ends_with(const char* s, const char* suf) {
  size_t ls = strlen(s), lu = strlen(suf);
  if (lu > ls) return 0;
  for (size_t i = 0; i < lu; i++) {
    char a = s[ls - lu + i], b = suf[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    if (a != b) return 0;
  }
  return 1;
}

int weblox_full_headless_skip_asset(const char* url) {
  if (!url || !*url) return 0;
  /* Strip query string for the suffix check. */
  char stripped[2048];
  size_t ul = strlen(url);
  const char* q = strchr(url, '?');
  if (q) {
    size_t n = (size_t)(q - url);
    if (n >= sizeof stripped) n = sizeof stripped - 1;
    memcpy(stripped, url, n);
    stripped[n] = 0;
    url = stripped;
    ul = n;
  }

  /* Textures, images */
  if (ends_with(url, ".png"))  return 1;
  if (ends_with(url, ".jpg"))  return 1;
  if (ends_with(url, ".jpeg")) return 1;
  if (ends_with(url, ".tga"))  return 1;
  if (ends_with(url, ".bmp"))  return 1;
  if (ends_with(url, ".dds"))  return 1;
  if (ends_with(url, ".ktx"))  return 1;
  if (ends_with(url, ".ktx2")) return 1;
  if (ends_with(url, ".tex"))  return 1;
  if (ends_with(url, ".webp")) return 1;
  if (ends_with(url, ".gif"))  return 1;
  if (ends_with(url, ".svg"))  return 1;
  /* Meshes */
  if (ends_with(url, ".mesh")) return 1;
  if (ends_with(url, ".obj"))  return 1;
  if (ends_with(url, ".fbx"))  return 1;
  if (ends_with(url, ".cs"))   return 1;  /* Roblox mesh container */
  /* Sounds */
  if (ends_with(url, ".ogg"))  return 1;
  if (ends_with(url, ".mp3"))  return 1;
  if (ends_with(url, ".wav"))  return 1;
  if (ends_with(url, ".flac")) return 1;
  /* Video */
  if (ends_with(url, ".mp4"))  return 1;
  if (ends_with(url, ".webm")) return 1;
  /* Fonts */
  if (ends_with(url, ".ttf"))  return 1;
  if (ends_with(url, ".otf"))  return 1;
  if (ends_with(url, ".woff")) return 1;
  if (ends_with(url, ".woff2"))return 1;
  /* Shader pack is huge (~30 MB) and only matters for rendering. */
  if (ends_with(url, ".pack")) return 1;
  /* Path-based: anything under /textures/, /sounds/, /fonts/, /shaders/
   * is render-only regardless of extension. */
  if (strstr(url, "/textures/")) return 1;
  if (strstr(url, "/sounds/"))   return 1;
  if (strstr(url, "/fonts/"))    return 1;
  if (strstr(url, "/shaders/"))  return 1;
  if (strstr(url, "/particles/"))return 1;
  if (strstr(url, "/sky/"))      return 1;
  if (strstr(url, "/materials/"))return 1;
  /* Asset-delivery URLs with asset-type hints. */
  if (strstr(url, "assetdelivery.roblox.com") && (
      strstr(url, "assetType=Image") ||
      strstr(url, "assetType=Mesh")  ||
      strstr(url, "assetType=Audio") ||
      strstr(url, "assetType=Video")))
    return 1;
  (void)ul;
  return 0;
}
