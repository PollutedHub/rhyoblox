// WebGPU facade over a real WebGPU C API (Dawn, or a drop-in such as
// wgpu-native).  WEBLOX_HAVE_DAWN is set by cmake/Dependencies.cmake when a
// webgpu_dawn/wgpu_native library and header are found.
//
// The engine is compiled against emdawnwebgpu's `webgpu.h`, so its objects are
// *table handles*, not host pointers: the browser glue stores every created
// object in `Internals.jsObjects[handle]` and rewrites handles densely.  Two
// families exist in the 0.749 import table:
//
//   emwgpuDeviceCreateBuffer(device, desc, handle)  -> bool
//       the engine chose `handle`; the host stores the object at that slot
//   wgpuDeviceCreateTexture(device, desc)           -> handle
//       the host allocates the slot and returns it
//
// Guest structs use the wasm32 C layout (32-bit pointers, WGPUStringView labels
// of {ptr,len}); they are decoded field by field and never memcpy'd into the
// native structs, whose pointers are 64-bit.
//
// Render/compute pipeline descriptors, colour targets and buffer mapping are
// decoded from the loader's makeRenderPipelineDesc/makeComputePipelineDesc and
// xc/yc bodies.  The pre-initialized-device path (`emscripten_webgpu_get_device`)
// returns the host device-table handle, but the engine has not reached it in a
// measured run yet.  Without a linked library the whole layer stays inert and
// only logs.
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
#include "webgpu.h"
#include "window.h"
#include "status.h"
#include "game_tap.h"
#include "full_headless.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(WEBLOX_HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

#if defined(WEBLOX_HAVE_DAWN)
#include <webgpu/webgpu.h>
#if defined(WEBLOX_HAVE_DAWN_SURFACE)
#include <dawn/webgpu.h>
#endif
#endif

static int g_ready;
static void* g_surface;
#if defined(WEBLOX_HAVE_DAWN)
static WGPUInstance g_instance;
static WGPUAdapter g_adapter;
static WGPUDevice g_device;
static WGPUQueue g_queue;
static u32 g_preinit_device;
static u64 g_shaders, g_pipelines, g_command_buffers, g_submits, g_draws, g_presents;
static u64 g_drop_status, g_drop_handle, g_drop_no_encoder;
static WGPUTextureFormat g_surface_format; /* as last configured (by the engine, or by the cover) */
static u32 g_surface_w, g_surface_h;
static int g_surface_engine;               /* the engine has configured the surface itself */
#if defined(WEBLOX_HAVE_DAWN_SURFACE)
static int cover_active(void);
static void cover_engine_frame(void);
#endif
static int g_stall_log_cached = -1;
static int g_present_drop_log_cached = -1;
static int g_present_clear_cached = -1;
static u64 g_pass_draws;      /* draws recorded in the current render pass */
static u32 g_pass_w, g_pass_h, g_pass_samples;
static int g_pass_big;        /* current pass matches the canvas size range */

static int gpu_trace(void) {
  static int cached = -1;
  if (cached < 0) cached = getenv("WEBLOX_GPU_TRACE") ? 1 : 0;
  return cached;
}
static volatile int g_adapter_done, g_device_done;
static int g_adapter_status = -1, g_device_status = -1;
#endif

static void gpu_log_once(const char* what) {
  static char seen[128][96];
  static unsigned n;
  for (unsigned i = 0; i < n; ++i)
    if (!strcmp(seen[i], what)) return;
  if (n < 128) {
    snprintf(seen[n], sizeof seen[n], "%s", what);
    ++n;
  }
  fprintf(stderr, "[gpu] %s not implemented\n", what);
}

static void gpu_wait_yield(void) {
#if defined(WEBLOX_HAVE_SDL3)
  SDL_Delay(1);
#else
  for (volatile unsigned i = 0; i < 2000u; ++i) { }
#endif
}

static uint64_t gpu_ticks_ms(void) {
#if defined(WEBLOX_HAVE_SDL3)
  return SDL_GetTicks();
#else
  return (uint64_t)clock();
#endif
}

/* Set when the device is lost for any reason but our own shutdown. */
static volatile int g_gpu_lost;
int webgpu_device_lost(void) { return g_gpu_lost; }

/* Time spent inside Dawn creating shader modules and pipelines since the last
 * webgpu_take_create_stats(): shader compilation happens there, and it is the
 * prime suspect for frame spikes the first time a material is drawn. */
static unsigned long long g_create_ns;
static unsigned g_create_shaders, g_create_pipelines;
void webgpu_take_create_stats(unsigned long long* ns, unsigned* shaders,
                              unsigned* pipelines) {
  if (ns) *ns = g_create_ns;
  if (shaders) *shaders = g_create_shaders;
  if (pipelines) *pipelines = g_create_pipelines;
  g_create_ns = 0;
  g_create_shaders = g_create_pipelines = 0;
}

#if defined(WEBLOX_HAVE_DAWN)
/* ------------------------------------------------------------------------- */
/* Object table (the native equivalent of Internals.jsObjects)               */
/* ------------------------------------------------------------------------- */

/* Keys are the engine's own wrapper pointers from the `emwgpuCreate*`
 * exports (the browser's `Internals.jsObjects` is untyped and keyed exactly
 * that way), so they are arbitrary u32 values, not dense small indices.
 *
 * 2026-12-08: this was a linear array searched on every WebGPU call (millions
 * per minute: SetBindGroup, SetPipeline, Draw...), and `emwgpuDelete` dropped
 * the entry without releasing the Dawn object, so every texture, view, bind
 * group and command buffer the engine ever made stayed alive on the GPU.  A
 * ~5 min session ended in `CreateDescriptorHeap failed with E_OUTOFMEMORY`
 * and a lost device.  Now: open-addressing hash table, and each entry carries
 * the Dawn release for its type, called when the engine deletes it (the
 * browser's GC does the same for the JS object). */
typedef void (*gpu_release_fn)(void*);
enum { GPU_KIND_OTHER = 0, GPU_KIND_BUFFER = 1, GPU_KIND_VIEW = 2 };
typedef struct {
  u32 key;
  unsigned char kind;
  void* object;
  gpu_release_fn release;  /* NULL: host-owned (device, main queue) */
} gpu_obj;

#define GPU_TABLE_SIZE (1u << 16)          /* power of two */
#define GPU_OBJ_MAX (GPU_TABLE_SIZE / 2)   /* keep probes short */
static gpu_obj g_objs[GPU_TABLE_SIZE];
static unsigned g_obj_count;
static u32 g_obj_next = 1;
static unsigned long long g_obj_released, g_obj_leaked;

static unsigned gpu_slot(u32 k) {
  k ^= k >> 16;
  k *= 0x7feb352du;
  k ^= k >> 15;
  k *= 0x846ca68bu;
  k ^= k >> 16;
  return k & (GPU_TABLE_SIZE - 1);
}

static gpu_obj* gpu_find(u32 key) {
  if (!key) return NULL;
  for (unsigned i = gpu_slot(key);; i = (i + 1) & (GPU_TABLE_SIZE - 1)) {
    if (g_objs[i].key == key) return &g_objs[i];
    if (!g_objs[i].key) return NULL;
  }
}

static void* gpu_get(u32 handle) {
  gpu_obj* o = gpu_find(handle);
  return o ? o->object : NULL;
}

static u32 gpu_put_kind(void* object, u32 want, gpu_release_fn release,
                        unsigned char kind) {
  if (!object) return 0;
  if (want) {
    gpu_obj* o = gpu_find(want);
    if (o) {
      o->object = object;
      o->release = release;
      o->kind = kind;
      return want;
    }
  } else {
    do {
      want = g_obj_next++;
      if (!want) want = g_obj_next++;
    } while (gpu_find(want));
  }
  if (g_obj_count >= GPU_OBJ_MAX) {
    static unsigned reported;
    if (reported++ < 8)
      fprintf(stderr, "[gpu] object table exhausted (%u live)\n", g_obj_count);
    return 0;
  }
  unsigned i = gpu_slot(want);
  while (g_objs[i].key) i = (i + 1) & (GPU_TABLE_SIZE - 1);
  g_objs[i].key = want;
  g_objs[i].object = object;
  g_objs[i].release = release;
  g_objs[i].kind = kind;
  ++g_obj_count;
  return want;
}

static u32 gpu_put(void* object, u32 want) {
  return gpu_put_kind(object, want, NULL, GPU_KIND_OTHER);
}

/* Remove `handle`, copying the entry out; backward-shift deletion keeps every
 * probe chain intact without tombstones. */
static int gpu_take_entry(u32 handle, gpu_obj* out) {
  gpu_obj* o = gpu_find(handle);
  if (!o) return 0;
  if (out) *out = *o;
  unsigned i = (unsigned)(o - g_objs);
  unsigned j = i;
  for (;;) {
    j = (j + 1) & (GPU_TABLE_SIZE - 1);
    if (!g_objs[j].key) break;
    const unsigned k = gpu_slot(g_objs[j].key);
    const int stays = (i <= j) ? (i < k && k <= j) : (i < k || k <= j);
    if (stays) continue;
    g_objs[i] = g_objs[j];
    i = j;
  }
  memset(&g_objs[i], 0, sizeof g_objs[i]);
  --g_obj_count;
  return 1;
}

static void* gpu_take(u32 handle) {
  gpu_obj e;
  return gpu_take_entry(handle, &e) ? e.object : NULL;
}

#define GPU_RELEASE_FN(Type)                                        \
  static void gpu_release_##Type(void* o) { wgpu##Type##Release((WGPU##Type)o); }
GPU_RELEASE_FN(Buffer)
GPU_RELEASE_FN(Texture)
GPU_RELEASE_FN(TextureView)
GPU_RELEASE_FN(Sampler)
GPU_RELEASE_FN(ShaderModule)
GPU_RELEASE_FN(BindGroup)
GPU_RELEASE_FN(BindGroupLayout)
GPU_RELEASE_FN(PipelineLayout)
GPU_RELEASE_FN(RenderPipeline)
GPU_RELEASE_FN(ComputePipeline)
GPU_RELEASE_FN(QuerySet)
GPU_RELEASE_FN(CommandEncoder)
GPU_RELEASE_FN(CommandBuffer)
GPU_RELEASE_FN(RenderPassEncoder)
GPU_RELEASE_FN(ComputePassEncoder)
GPU_RELEASE_FN(Queue)
GPU_RELEASE_FN(Surface)
#undef GPU_RELEASE_FN

/* ------------------------------------------------------------------------- */
/* Guest struct readers (wasm32 layout)                                       */
/* ------------------------------------------------------------------------- */

static u32 g_u32(u32 addr) {
  u32 v = 0;
  const unsigned char* p = guest_ptr(addr, 4);
  if (p) memcpy(&v, p, 4);
  return v;
}

static u64 g_u64(u32 addr) {
  u64 v = 0;
  const unsigned char* p = guest_ptr(addr, 8);
  if (p) memcpy(&v, p, 8);
  return v;
}

static f32 g_f32(u32 addr) {
  f32 v = 0;
  const unsigned char* p = guest_ptr(addr, 4);
  if (p) memcpy(&v, p, 4);
  return v;
}

static f64 g_f64(u32 addr) {
  f64 v = 0;
  const unsigned char* p = guest_ptr(addr, 8);
  if (p) memcpy(&v, p, 8);
  return v;
}

/* WGPUStringView is {const char* data; size_t length} — 8 bytes on wasm32 and
 * at offset 4 in every descriptor (after nextInChain).  The native API may want
 * a NUL-terminated string or a StringView; both are produced from a small ring
 * of copies so a call can hold two labels at once. */
static char g_labels[128][256];
static unsigned g_label_i;

static const char* g_label_at(u32 sv) {
  u32 ptr = g_u32(sv);
  u32 len = g_u32(sv + 4);
  if (!ptr) return NULL;
  const unsigned char* src;
  if (len == 0xFFFFFFFFu) {
    /* wasm32 WGPU_STRLEN: the guest string is NUL-terminated. */
    src = guest_ptr(ptr, 256);
    if (!src) return NULL;
    size_t n = 0;
    while (n < 255 && src[n]) ++n;
    len = (u32)n;
  } else {
    src = guest_ptr(ptr, len ? len : 1);
    if (!src) return NULL;
  }
  char* out = g_labels[g_label_i++ & 127u];
  size_t n = len < sizeof g_labels[0] - 1 ? len : sizeof g_labels[0] - 1;
  memcpy(out, src, n);
  out[n] = '\0';
  return out;
}

static const char* g_label(u32 desc) {
  return desc ? g_label_at(desc + 4) : NULL;
}

/* Diagnostic map from a Dawn view to its parent texture, so a render pass can
 * report the size of the target it actually draws into. */
typedef struct {
  WGPUTextureView view;
  WGPUTexture texture;
} gpu_view_binding;
static gpu_view_binding g_view_bindings[1024];
static unsigned g_view_binding_count;

static void gpu_view_forget(WGPUTextureView view) {
  for (unsigned i = 0; i < g_view_binding_count; ++i)
    if (g_view_bindings[i].view == view) {
      g_view_bindings[i] = g_view_bindings[--g_view_binding_count];
      return;
    }
}

static WGPUTexture gpu_view_texture(WGPUTextureView view) {
  if (!view) return NULL;
  for (unsigned i = g_view_binding_count; i > 0; --i)
    if (g_view_bindings[i - 1].view == view)
      return g_view_bindings[i - 1].texture;
  return NULL;
}

/* Copy a guest WGPUStringView (ptr at +0, len at +4) into a caller buffer.
 * Unlike g_label_at this is not limited to the label ring and is meant for
 * shader source, which is far larger than a debug label. */
static size_t g_copy_guest_string(u32 sv, char* out, size_t cap) {
  if (!cap) return 0;
  out[0] = '\0';
  u32 ptr = g_u32(sv), len = g_u32(sv + 4);
  if (!ptr) return 0;
  const unsigned char* src;
  size_t n;
  if (len == 0xFFFFFFFFu) {
    src = guest_ptr(ptr, cap);
    if (!src) {
      src = guest_ptr(ptr, 1);
      if (!src) return 0;
      n = 0;
      while (n + 1 < cap && src[n]) { out[n] = (char)src[n]; ++n; }
      out[n] = '\0';
      return n;
    }
    n = 0;
    while (n + 1 < cap && src[n]) { out[n] = (char)src[n]; ++n; }
  } else {
    src = guest_ptr(ptr, len ? len : 1);
    if (!src) return 0;
    n = len < cap - 1 ? len : cap - 1;
    memcpy(out, src, n);
  }
  out[n] = '\0';
  return n;
}

#if defined(WGPU_STRLEN)
static WGPUStringView g_sv(const char* s) {
  WGPUStringView v;
  v.data = s;
  v.length = s ? WGPU_STRLEN : 0;
  return v;
}
#define GPU_LABEL(s) g_sv(s)
#else
#define GPU_LABEL(s) (s)
#endif

static int gpu_label_is_null(const char* s) { return s == NULL; }

/* Pipeline descriptors are deeply nested and hold pointers; the native structs
 * point into these arrays for the duration of one create call.  The guest
 * layout is the one decoded by the loader's makeRenderPipelineDesc (see
 * docs/IMPORTS.md). */
#define GPU_MAX_CONSTANTS 64
#define GPU_MAX_VBUFS 32
#define GPU_MAX_ATTRS 32
#define GPU_MAX_TARGETS 8

static WGPUConstantEntry g_vconst[GPU_MAX_CONSTANTS];
static WGPUConstantEntry g_fconst[GPU_MAX_CONSTANTS];
static WGPUConstantEntry g_cconst[GPU_MAX_CONSTANTS];
static WGPUVertexBufferLayout g_vbufs[GPU_MAX_VBUFS];
static WGPUVertexAttribute g_vattrs[GPU_MAX_VBUFS][GPU_MAX_ATTRS];
static WGPUColorTargetState g_targets[GPU_MAX_TARGETS];
static WGPUBlendState g_blends[GPU_MAX_TARGETS];
static WGPUDepthStencilState g_depth;
static WGPUFragmentState g_fragment;

static size_t gpu_constants(u32 count, u32 ptr, WGPUConstantEntry* out,
                            size_t cap) {
  if (count > cap) count = (u32)cap;
  for (u32 i = 0; i < count; ++i) {
    u32 s = ptr + i * 24;
    memset(&out[i], 0, sizeof out[i]);
    out[i].key = GPU_LABEL(g_label_at(s + 4));
    out[i].value = g_f64(s + 16);
  }
  return count;
}

static void gpu_blend_component(u32 p, WGPUBlendComponent* c) {
  c->operation = (WGPUBlendOperation)g_u32(p);
  c->srcFactor = (WGPUBlendFactor)g_u32(p + 4);
  c->dstFactor = (WGPUBlendFactor)g_u32(p + 8);
}

static size_t gpu_vertex_attrs(u32 count, u32 ptr, WGPUVertexAttribute* out,
                               size_t cap) {
  if (gpu_trace() && count > 8)
    fprintf(stderr, "[gpu] vertex attributes=%u\n", count);
  if (count > cap) {
    static int warned = 0;
    if (!warned) {
      warned = 1;
      fprintf(stderr, "[gpu] vertex attributes %u exceed cap %u\n", count,
              (unsigned)cap);
    }
    count = (u32)cap;
  }
  for (u32 i = 0; i < count; ++i) {
    u32 s = ptr + i * 24;
    memset(&out[i], 0, sizeof out[i]);
    out[i].format = (WGPUVertexFormat)g_u32(s + 4);
    out[i].offset = g_u64(s + 8);
    out[i].shaderLocation = g_u32(s + 16);
  }
  return count;
}

static size_t gpu_vertex_layouts(u32 count, u32 ptr) {
  if (count > GPU_MAX_VBUFS) {
    static int warned = 0;
    if (!warned) {
      warned = 1;
      fprintf(stderr, "[gpu] vertex buffers %u exceed cap %u\n", count,
              (unsigned)GPU_MAX_VBUFS);
    }
    count = GPU_MAX_VBUFS;
  }
  if (gpu_trace() && count > 8)
    fprintf(stderr, "[gpu] vertex buffers=%u\n", count);
  for (u32 i = 0; i < count; ++i) {
    u32 s = ptr + i * 24;
    memset(&g_vbufs[i], 0, sizeof g_vbufs[i]);
    g_vbufs[i].stepMode = (WGPUVertexStepMode)g_u32(s + 4);
    g_vbufs[i].arrayStride = g_u64(s + 8);
    size_t na = gpu_vertex_attrs(g_u32(s + 16), g_u32(s + 20), g_vattrs[i],
                                 GPU_MAX_ATTRS);
    g_vbufs[i].attributeCount = na;
    g_vbufs[i].attributes = na ? g_vattrs[i] : NULL;
  }
  return count;
}

static size_t gpu_color_targets(u32 count, u32 ptr) {
  if (count > GPU_MAX_TARGETS) count = GPU_MAX_TARGETS;
  for (u32 i = 0; i < count; ++i) {
    u32 s = ptr + i * 24;
    memset(&g_targets[i], 0, sizeof g_targets[i]);
    g_targets[i].format = (WGPUTextureFormat)g_u32(s + 4);
    u32 blend = g_u32(s + 8);
    if (blend) {
      memset(&g_blends[i], 0, sizeof g_blends[i]);
      gpu_blend_component(blend, &g_blends[i].color);
      gpu_blend_component(blend + 12, &g_blends[i].alpha);
      g_targets[i].blend = &g_blends[i];
    }
    g_targets[i].writeMask = (WGPUColorWriteMask)g_u32(s + 16);
  }
  return count;
}

static void gpu_stencil_face(u32 p, WGPUStencilFaceState* s) {
  memset(s, 0, sizeof *s);
  s->compare = (WGPUCompareFunction)g_u32(p);
  s->failOp = (WGPUStencilOperation)g_u32(p + 4);
  s->depthFailOp = (WGPUStencilOperation)g_u32(p + 8);
  s->passOp = (WGPUStencilOperation)g_u32(p + 12);
}

static WGPURenderPipelineDescriptor gpu_render_pipeline_desc(u32 p) {
  WGPURenderPipelineDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.layout = (WGPUPipelineLayout)gpu_get(g_u32(p + 12));

  u32 v = p + 16;
  d.vertex.module = (WGPUShaderModule)gpu_get(g_u32(v + 4));
  d.vertex.entryPoint = GPU_LABEL(g_label_at(v + 8));
  size_t nc = gpu_constants(g_u32(v + 16), g_u32(v + 20), g_vconst,
                            GPU_MAX_CONSTANTS);
  d.vertex.constantCount = nc;
  d.vertex.constants = nc ? g_vconst : NULL;
  size_t nb = gpu_vertex_layouts(g_u32(v + 24), g_u32(v + 28));
  d.vertex.bufferCount = nb;
  d.vertex.buffers = nb ? g_vbufs : NULL;

  u32 pr = p + 48;
  d.primitive.topology = (WGPUPrimitiveTopology)g_u32(pr + 4);
  d.primitive.stripIndexFormat = (WGPUIndexFormat)g_u32(pr + 8);
  d.primitive.frontFace = (WGPUFrontFace)g_u32(pr + 12);
  d.primitive.cullMode = (WGPUCullMode)g_u32(pr + 16);
  d.primitive.unclippedDepth = g_u32(pr + 20) != 0;

  u32 ds = g_u32(p + 72);
  if (ds) {
    memset(&g_depth, 0, sizeof g_depth);
    g_depth.format = (WGPUTextureFormat)g_u32(ds + 4);
    g_depth.depthWriteEnabled =
        g_u32(ds + 8) ? WGPUOptionalBool_True : WGPUOptionalBool_False;
    g_depth.depthCompare = (WGPUCompareFunction)g_u32(ds + 12);
    gpu_stencil_face(ds + 16, &g_depth.stencilFront);
    gpu_stencil_face(ds + 32, &g_depth.stencilBack);
    g_depth.stencilReadMask = g_u32(ds + 48);
    g_depth.stencilWriteMask = g_u32(ds + 52);
    g_depth.depthBias = (int32_t)g_u32(ds + 56);
    g_depth.depthBiasSlopeScale = g_f32(ds + 60);
    g_depth.depthBiasClamp = g_f32(ds + 64);
    d.depthStencil = &g_depth;
  }

  u32 ms = p + 76;
  d.multisample.count = g_u32(ms + 4);
  d.multisample.mask = g_u32(ms + 8);
  d.multisample.alphaToCoverageEnabled = g_u32(ms + 12) != 0;

  u32 f = g_u32(p + 92);
  if (f) {
    memset(&g_fragment, 0, sizeof g_fragment);
    g_fragment.module = (WGPUShaderModule)gpu_get(g_u32(f + 4));
    g_fragment.entryPoint = GPU_LABEL(g_label_at(f + 8));
    size_t fc = gpu_constants(g_u32(f + 16), g_u32(f + 20), g_fconst,
                              GPU_MAX_CONSTANTS);
    g_fragment.constantCount = fc;
    g_fragment.constants = fc ? g_fconst : NULL;
    size_t nt = gpu_color_targets(g_u32(f + 24), g_u32(f + 28));
    g_fragment.targetCount = nt;
    g_fragment.targets = nt ? g_targets : NULL;
    d.fragment = &g_fragment;
  }
  return d;
}

static WGPUComputePipelineDescriptor gpu_compute_pipeline_desc(u32 p) {
  WGPUComputePipelineDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.layout = (WGPUPipelineLayout)gpu_get(g_u32(p + 12));
  u32 c = p + 16;
  d.compute.module = (WGPUShaderModule)gpu_get(g_u32(c + 4));
  d.compute.entryPoint = GPU_LABEL(g_label_at(c + 8));
  size_t nc = gpu_constants(g_u32(c + 16), g_u32(c + 20), g_cconst,
                            GPU_MAX_CONSTANTS);
  d.compute.constantCount = nc;
  d.compute.constants = nc ? g_cconst : NULL;
  return d;
}

/* ------------------------------------------------------------------------- */
/* Descriptor decoding                                                        */
/* ------------------------------------------------------------------------- */

static WGPUBufferDescriptor gpu_buffer_desc(u32 p) {
  WGPUBufferDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.usage = (WGPUBufferUsage)g_u64(p + 16);
  d.size = (uint64_t)g_u64(p + 24);
  d.mappedAtCreation = g_u32(p + 32) != 0;
  return d;
}

static void gpu_extent3d(u32 p, WGPUExtent3D* out) {
  out->width = g_u32(p);
  out->height = g_u32(p + 4);
  out->depthOrArrayLayers = g_u32(p + 8);
}

static WGPUTextureDescriptor gpu_texture_desc(u32 p, WGPUTextureFormat* formats,
                                              size_t* nformats) {
  WGPUTextureDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.usage = (WGPUTextureUsage)g_u64(p + 16);
  d.dimension = (WGPUTextureDimension)g_u32(p + 24);
  gpu_extent3d(p + 28, &d.size);
  d.format = (WGPUTextureFormat)g_u32(p + 40);
  d.mipLevelCount = g_u32(p + 44);
  d.sampleCount = g_u32(p + 48);
  u32 count = g_u32(p + 52);
  u32 ptr = g_u32(p + 56);
  if (count > 8) count = 8;
  for (u32 i = 0; i < count; ++i)
    formats[i] = (WGPUTextureFormat)g_u32(ptr + i * 4);
  *nformats = count;
  d.viewFormatCount = count;
  d.viewFormats = count ? formats : NULL;
  return d;
}

static WGPUTextureViewDescriptor gpu_texture_view_desc(u32 p) {
  WGPUTextureViewDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.format = (WGPUTextureFormat)g_u32(p + 12);
  d.dimension = (WGPUTextureViewDimension)g_u32(p + 16);
  d.baseMipLevel = g_u32(p + 20);
  d.mipLevelCount = g_u32(p + 24);
  d.baseArrayLayer = g_u32(p + 28);
  d.arrayLayerCount = g_u32(p + 32);
  d.aspect = (WGPUTextureAspect)g_u32(p + 36);
  d.usage = (WGPUTextureUsage)g_u32(p + 40);
  return d;
}

static WGPUSamplerDescriptor gpu_sampler_desc(u32 p) {
  WGPUSamplerDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.addressModeU = (WGPUAddressMode)g_u32(p + 12);
  d.addressModeV = (WGPUAddressMode)g_u32(p + 16);
  d.addressModeW = (WGPUAddressMode)g_u32(p + 20);
  d.magFilter = (WGPUFilterMode)g_u32(p + 24);
  d.minFilter = (WGPUFilterMode)g_u32(p + 28);
  d.mipmapFilter = (WGPUMipmapFilterMode)g_u32(p + 32);
  d.lodMinClamp = g_f32(p + 36);
  d.lodMaxClamp = g_f32(p + 40);
  d.compare = (WGPUCompareFunction)g_u32(p + 44);
  d.maxAnisotropy = (uint16_t)g_u32(p + 48);
  return d;
}

static WGPUBindGroupLayoutDescriptor gpu_bgl_desc(u32 p, WGPUBindGroupLayoutEntry* e,
                                                  size_t cap, size_t* n) {
  WGPUBindGroupLayoutDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  u32 count = g_u32(p + 12);
  u32 ptr = g_u32(p + 16);
  if (count > cap) count = (u32)cap;
  memset(e, 0, sizeof *e * count);
  for (u32 i = 0; i < count; ++i) {
    /* WebClient.js `i_`: binding at +4, visibility at +8, then inline
     * sub-structs at +24 (buffer), +48 (sampler), +56 (texture) and
     * +72 (storageTexture); entry stride 88.  They are not pointers. */
    u32 s = ptr + i * 88;
    e[i].binding = g_u32(s + 4);
    e[i].visibility = (WGPUShaderStage)g_u32(s + 8);
    e[i].buffer.type = (WGPUBufferBindingType)g_u32(s + 28);
    e[i].buffer.hasDynamicOffset = g_u32(s + 32) != 0;
    e[i].buffer.minBindingSize = g_u64(s + 40);
    e[i].sampler.type = (WGPUSamplerBindingType)g_u32(s + 52);
    e[i].texture.sampleType = (WGPUTextureSampleType)g_u32(s + 60);
    e[i].texture.viewDimension = (WGPUTextureViewDimension)g_u32(s + 64);
    e[i].texture.multisampled = g_u32(s + 68) != 0;
    e[i].storageTexture.access = (WGPUStorageTextureAccess)g_u32(s + 76);
    e[i].storageTexture.format = (WGPUTextureFormat)g_u32(s + 80);
    e[i].storageTexture.viewDimension =
        (WGPUTextureViewDimension)g_u32(s + 84);
  }
  *n = count;
  d.entryCount = count;
  d.entries = count ? e : NULL;
  return d;
}

static WGPUBindGroupDescriptor gpu_bg_desc(u32 p, WGPUBindGroupEntry* e, size_t cap,
                                           size_t* n) {
  WGPUBindGroupDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  d.layout = (WGPUBindGroupLayout)gpu_get(g_u32(p + 12));
  u32 count = g_u32(p + 16);
  u32 ptr = g_u32(p + 20);
  if (count > cap) count = (u32)cap;
  memset(e, 0, sizeof *e * count);
  for (u32 i = 0; i < count; ++i) {
    u32 s = ptr + i * 40;
    e[i].binding = g_u32(s + 4);
    u32 buffer = g_u32(s + 8);
    if (buffer) {
      e[i].buffer = (WGPUBuffer)gpu_get(buffer);
      e[i].offset = g_u64(s + 16);
      e[i].size = g_u64(s + 24);
    } else {
      u32 sampler = g_u32(s + 32);
      u32 view = g_u32(s + 36);
      if (sampler) e[i].sampler = (WGPUSampler)gpu_get(sampler);
      else if (view) e[i].textureView = (WGPUTextureView)gpu_get(view);
    }
  }
  *n = count;
  d.entryCount = count;
  d.entries = count ? e : NULL;
  return d;
}

static WGPUPipelineLayoutDescriptor gpu_pl_desc(u32 p, WGPUBindGroupLayout* l,
                                                size_t cap, size_t* n) {
  WGPUPipelineLayoutDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  u32 count = g_u32(p + 12);
  u32 ptr = g_u32(p + 16);
  if (count > cap) count = (u32)cap;
  for (u32 i = 0; i < count; ++i)
    l[i] = (WGPUBindGroupLayout)gpu_get(g_u32(ptr + i * 4));
  *n = count;
  d.bindGroupLayoutCount = count;
  d.bindGroupLayouts = count ? l : NULL;
  d.immediateSize = g_u32(p + 20);
  return d;
}

static WGPUTexelCopyTextureInfo gpu_texel_copy_texture(u32 p) {
  WGPUTexelCopyTextureInfo t;
  memset(&t, 0, sizeof t);
  t.texture = (WGPUTexture)gpu_get(g_u32(p));
  t.mipLevel = g_u32(p + 4);
  t.origin.x = g_u32(p + 8);
  t.origin.y = g_u32(p + 12);
  t.origin.z = g_u32(p + 16);
  t.aspect = (WGPUTextureAspect)g_u32(p + 20);
  return t;
}

static WGPUTexelCopyBufferInfo gpu_texel_copy_buffer(u32 p) {
  WGPUTexelCopyBufferInfo t;
  memset(&t, 0, sizeof t);
  /* Guest: {offset u64, bytesPerRow u32, rowsPerImage u32, buffer u32}. */
  t.layout.offset = g_u64(p);
  t.layout.bytesPerRow = g_u32(p + 8);
  t.layout.rowsPerImage = g_u32(p + 12);
  t.buffer = (WGPUBuffer)gpu_get(g_u32(p + 16));
  return t;
}

static WGPURenderPassDescriptor gpu_render_pass_desc(u32 p,
    WGPURenderPassColorAttachment* colors, size_t cap,
    WGPURenderPassDepthStencilAttachment* depth) {
  WGPURenderPassDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(p));
  u32 count = g_u32(p + 12);
  u32 ptr = g_u32(p + 16);
  if (count > cap) count = (u32)cap;
  memset(colors, 0, sizeof *colors * count);
  for (u32 i = 0; i < count; ++i) {
    u32 s = ptr + i * 56;
    colors[i].view = (WGPUTextureView)gpu_get(g_u32(s + 4));
    u32 slice = g_u32(s + 8);
    colors[i].depthSlice = slice;
    colors[i].resolveTarget = (WGPUTextureView)gpu_get(g_u32(s + 12));
    colors[i].loadOp = (WGPULoadOp)g_u32(s + 16);
    colors[i].storeOp = (WGPUStoreOp)g_u32(s + 20);
    colors[i].clearValue.r = g_f64(s + 24);
    colors[i].clearValue.g = g_f64(s + 32);
    colors[i].clearValue.b = g_f64(s + 40);
    colors[i].clearValue.a = g_f64(s + 48);
  }
  d.colorAttachmentCount = count;
  d.colorAttachments = count ? colors : NULL;
  u32 ds = g_u32(p + 20);
  if (ds) {
    memset(depth, 0, sizeof *depth);
    depth->view = (WGPUTextureView)gpu_get(g_u32(ds + 4));
    depth->depthLoadOp = (WGPULoadOp)g_u32(ds + 8);
    depth->depthStoreOp = (WGPUStoreOp)g_u32(ds + 12);
    depth->depthClearValue = g_f32(ds + 16);
    depth->depthReadOnly = g_u32(ds + 20) != 0;
    depth->stencilLoadOp = (WGPULoadOp)g_u32(ds + 24);
    depth->stencilStoreOp = (WGPUStoreOp)g_u32(ds + 28);
    depth->stencilClearValue = g_u32(ds + 32);
    depth->stencilReadOnly = g_u32(ds + 36) != 0;
    d.depthStencilAttachment = depth;
  }
  d.occlusionQuerySet = (WGPUQuerySet)gpu_get(g_u32(p + 24));
  return d;
}

static WGPUSurfaceConfiguration gpu_surface_config(u32 p, WGPUTextureFormat* fmt,
                                                   size_t* nfmt) {
  WGPUSurfaceConfiguration c;
  memset(&c, 0, sizeof c);
  c.device = (WGPUDevice)gpu_get(g_u32(p + 4));
  c.format = (WGPUTextureFormat)g_u32(p + 8);
  c.usage = (WGPUTextureUsage)g_u32(p + 16);
  c.width = g_u32(p + 24);
  c.height = g_u32(p + 28);
  u32 count = g_u32(p + 32);
  u32 ptr = g_u32(p + 36);
  if (count > 8) count = 8;
  for (u32 i = 0; i < count; ++i) fmt[i] = (WGPUTextureFormat)g_u32(ptr + i * 4);
  *nfmt = count;
  c.viewFormatCount = count;
  c.viewFormats = count ? fmt : NULL;
  c.alphaMode = (WGPUCompositeAlphaMode)g_u32(p + 40);
  /* WebClient.js `yi` (presentBrowserFrame) copies the engine texture into
   * the canvas' current texture and returns; the browser's compositor owns
   * the swap-chain pacing and the engine never waits for a display.  A native
   * FIFO swap-chain does make the engine wait: `wgpuSurfaceGetCurrentTexture`
   * blocked for ~1 s at a time in the 90 s run of 2026-12-06, which is the
   * random frame freeze.  Mailbox is the closest non-blocking equivalent.
   * WEBLOX_PRESENT_MODE=fifo restores the old behaviour. */
  c.presentMode = WGPUPresentMode_Mailbox;
  {
    const char* mode = getenv("WEBLOX_PRESENT_MODE");
    if (mode && !strcmp(mode, "immediate"))
      c.presentMode = WGPUPresentMode_Immediate;
    else if (mode && !strcmp(mode, "fifo"))
      c.presentMode = WGPUPresentMode_Fifo;
    if (mode) fprintf(stderr, "[gpu] present mode %s -> %d\n", mode,
                      (int)c.presentMode);
  }
  /* The debug readback copies the presented image back to a host buffer.  A
   * surface texture only exposes CopySrc when it is configured with it. */
  if (getenv("WEBLOX_GPU_READBACK")) c.usage |= WGPUTextureUsage_CopySrc;
  return c;
}

/* ------------------------------------------------------------------------- */
/* Device discovery                                                           */
/* ------------------------------------------------------------------------- */

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                       const char* message, void* userdata) {
#if defined(WGPU_STRLEN)
  (void)message;
#endif
  (void)userdata;
  g_adapter = adapter;
  g_adapter_status = (int)status;
  if (message && *message) fprintf(stderr, "[gpu] adapter: %s\n", message);
  g_adapter_done = 1;
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice device,
                      const char* message, void* userdata) {
#if defined(WGPU_STRLEN)
  (void)message;
#endif
  (void)userdata;
  g_device = device;
  g_device_status = (int)status;
  if (message && *message) fprintf(stderr, "[gpu] device: %s\n", message);
  g_device_done = 1;
}

#if defined(WGPU_STRLEN)
static void on_gpu_error(WGPUDevice const* device, WGPUErrorType type,
                         WGPUStringView message, void* u1, void* u2) {
  (void)device; (void)u1; (void)u2;
  fprintf(stderr, "[gpu] uncaptured error %d: %.*s\n", (int)type,
          (int)(message.data ? message.length : 0),
          message.data ? message.data : "");
}

static void on_gpu_lost(WGPUDevice const* device, WGPUDeviceLostReason reason,
                        WGPUStringView message, void* u1, void* u2) {
  (void)device; (void)u1; (void)u2;
  fprintf(stderr, "[gpu] device lost reason=%d: %.*s\n", (int)reason,
          (int)(message.data ? message.length : 0),
          message.data ? message.data : "");
  /* Destroyed is our own shutdown; anything else leaves the client unable
   * to draw again, so the main loop exits with WEBLOX_EXIT_GPU_LOST. */
  if (reason != WGPUDeviceLostReason_Destroyed) g_gpu_lost = 1;
}
#endif

#if defined(WGPU_REQUEST_ADAPTER_CALLBACK_INFO_2_INIT)
static void on_adapter2(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                        const char* message, void* u1, void* u2) {
  (void)u1; (void)u2;
  on_adapter(status, adapter, message, NULL);
}
static void on_device2(WGPURequestDeviceStatus status, WGPUDevice device,
                       const char* message, void* u1, void* u2) {
  (void)u1; (void)u2;
  on_device(status, device, message, NULL);
}
#endif

#if defined(WGPU_STRLEN)
static void on_adapter_sv(WGPURequestAdapterStatus status, WGPUAdapter adapter,
                          WGPUStringView message, void* u1, void* u2) {
  (void)message; (void)u1; (void)u2;
  on_adapter(status, adapter, NULL, NULL);
}
static void on_device_sv(WGPURequestDeviceStatus status, WGPUDevice device,
                         WGPUStringView message, void* u1, void* u2) {
  (void)message; (void)u1; (void)u2;
  on_device(status, device, NULL, NULL);
}
#endif

static int wait_flag(volatile int* flag) {
  uint64_t start = gpu_ticks_ms();
  while (!*flag && gpu_ticks_ms() - start < 5000u) {
    wgpuInstanceProcessEvents(g_instance);
    gpu_wait_yield();
  }
  return *flag != 0;
}
#endif /* WEBLOX_HAVE_DAWN */

bool webgpu_init(void) {
  if (g_ready) return true;
#if defined(WEBLOX_HAVE_DAWN)
  if (!g_instance) {
    WGPUInstanceDescriptor desc;
    memset(&desc, 0, sizeof desc);
    g_instance = wgpuCreateInstance(&desc);
    if (!g_instance) {
      fprintf(stderr, "[gpu] wgpuCreateInstance failed\n");
      return false;
    }
  }
  g_adapter_done = 0;
#if defined(WGPU_STRLEN)
  WGPURequestAdapterCallbackInfo ai;
  memset(&ai, 0, sizeof ai);
  ai.mode = WGPUCallbackMode_AllowSpontaneous;
  ai.callback = on_adapter_sv;
  wgpuInstanceRequestAdapter(g_instance, NULL, ai);
#elif defined(WGPU_REQUEST_ADAPTER_CALLBACK_INFO_2_INIT)
  WGPURequestAdapterCallbackInfo2 ai;
  memset(&ai, 0, sizeof ai);
  ai.mode = WGPUCallbackMode_AllowSpontaneous;
  ai.callback = on_adapter2;
  wgpuInstanceRequestAdapter2(g_instance, NULL, ai);
#else
  wgpuInstanceRequestAdapter(g_instance, NULL, on_adapter, NULL);
#endif
  if (!wait_flag(&g_adapter_done) ||
      g_adapter_status != WGPURequestAdapterStatus_Success || !g_adapter) {
    fprintf(stderr, "[gpu] no adapter (status=%d)\n", g_adapter_status);
    return false;
  }
  g_device_done = 0;
  /* The browser requests texture-compression and float32-filterable at
   * device creation (WasmPlayer.js).  Without them DeviceHasFeature answers
   * false and the renderer never reaches the shader pack.  Requesting every
   * adapter feature fails (Dawn status 3), so use the browser's list and only
   * the ones the adapter reports. */
  WGPUSupportedFeatures feats;
  memset(&feats, 0, sizeof feats);
  wgpuAdapterGetFeatures(g_adapter, &feats);
  static const WGPUFeatureName kWant[] = {
      WGPUFeatureName_TextureCompressionBC,
      WGPUFeatureName_TextureCompressionBCSliced3D,
      WGPUFeatureName_TextureCompressionETC2,
      WGPUFeatureName_TextureCompressionASTC,
      WGPUFeatureName_TextureFormatsTier1,
      WGPUFeatureName_RG11B10UfloatRenderable,
      WGPUFeatureName_Float32Filterable,
      WGPUFeatureName_TimestampQuery,
      /* Chrome exposes these through core-features-and-limits; the engine
       * queries them and stops when they read false. */
      WGPUFeatureName_DepthClipControl,
      WGPUFeatureName_Depth32FloatStencil8,
      WGPUFeatureName_BGRA8UnormStorage,
      WGPUFeatureName_ClipDistances,
  };
  WGPUFeatureName chosen[sizeof kWant / sizeof kWant[0]];
  size_t nchosen = 0;
  for (size_t i = 0; i < sizeof kWant / sizeof kWant[0]; ++i)
    if (wgpuAdapterHasFeature(g_adapter, kWant[i])) chosen[nchosen++] = kWant[i];
  WGPUDeviceDescriptor dd;
  memset(&dd, 0, sizeof dd);
  dd.requiredFeatureCount = nchosen;
  dd.requiredFeatures = chosen;
#if defined(WGPU_STRLEN)
  dd.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
  dd.deviceLostCallbackInfo.callback = on_gpu_lost;
  dd.uncapturedErrorCallbackInfo.callback = on_gpu_error;
#endif
#if defined(WGPU_STRLEN)
  WGPURequestDeviceCallbackInfo di;
  memset(&di, 0, sizeof di);
  di.mode = WGPUCallbackMode_AllowSpontaneous;
  di.callback = on_device_sv;
  wgpuAdapterRequestDevice(g_adapter, &dd, di);
#elif defined(WGPU_REQUEST_ADAPTER_CALLBACK_INFO_2_INIT)
  WGPURequestDeviceCallbackInfo2 di;
  memset(&di, 0, sizeof di);
  di.mode = WGPUCallbackMode_AllowSpontaneous;
  di.callback = on_device2;
  wgpuAdapterRequestDevice2(g_adapter, NULL, di);
#else
  wgpuAdapterRequestDevice(g_adapter, &dd, on_device, NULL);
#endif
  wgpuSupportedFeaturesFreeMembers(feats);
  if (!wait_flag(&g_device_done) ||
      g_device_status != WGPURequestDeviceStatus_Success || !g_device) {
    fprintf(stderr, "[gpu] no device (status=%d)\n", g_device_status);
    return false;
  }
  g_queue = wgpuDeviceGetQueue(g_device);
  g_ready = 1;
  fprintf(stderr, "[gpu] WebGPU instance/adapter/device ready\n");
  return true;
#else
  gpu_log_once("webgpu_init (no WebGPU library linked)");
  return false;
#endif
}

bool webgpu_ready(void) { return g_ready != 0; }

void webgpu_pump(void) {
#if defined(WEBLOX_HAVE_DAWN)
  if (g_instance) wgpuInstanceProcessEvents(g_instance);
#endif
}

void* webgpu_instance_handle(void) {
#if defined(WEBLOX_HAVE_DAWN)
  return (void*)g_instance;
#else
  return NULL;
#endif
}

/* WebClient.js `wc()` builds the preinitialized device with the engine's own
 * exports (`emwgpuCreateQueue` -> `emwgpuCreateDevice`) and calls
 * `wgpuDeviceAddRef` twice on the first call, then once per call.  The return
 * value is a guest pointer to that wrapper, not an opaque host handle: the
 * engine stores it in C++ objects and later releases it, so a small table
 * index becomes a bad `this` pointer and its vtable call traps. */
u32 webgpu_device_handle(void) {
#if defined(WEBLOX_HAVE_DAWN)
  if (!g_ready || !weblox_current_instance()) return 0;
  if (!g_preinit_device) {
    const u32 q = w2c_WebClient_emwgpuCreateQueue(weblox_current_instance(), 0);
    const u32 d = w2c_WebClient_emwgpuCreateDevice(weblox_current_instance(), 0, q);
    if (!d) return 0;
    g_preinit_device = d;
    if (q) gpu_put(g_queue, q);
    gpu_put(g_device, d);
    w2c_WebClient_wgpuDeviceAddRef(weblox_current_instance(), d);
  }
  w2c_WebClient_wgpuDeviceAddRef(weblox_current_instance(), g_preinit_device);
  return g_preinit_device;
#else
  return 0;
#endif
}

bool webgpu_create_surface(void* native_window, void* native_display) {
#if defined(WEBLOX_HAVE_DAWN) && defined(WEBLOX_HAVE_DAWN_SURFACE)
  if (!g_instance || !native_window) return false;
  WGPUSurfaceDescriptor desc;
  memset(&desc, 0, sizeof desc);
#if defined(_WIN32)
#if defined(WGPU_STRLEN)
  WGPUSurfaceSourceWindowsHWND win;
  WGPUSType st = WGPUSType_SurfaceSourceWindowsHWND;
#else
  WGPUSurfaceDescriptorFromWindowsHWND win;
  WGPUSType st = WGPUSType_SurfaceDescriptorFromWindowsHWND;
#endif
  memset(&win, 0, sizeof win);
  win.chain.sType = st;
  win.hwnd = native_window;
  win.hinstance = NULL;
  desc.nextInChain = (WGPUChainedStruct*)&win;
#elif defined(__APPLE__)
#if defined(WGPU_STRLEN)
  WGPUSurfaceSourceMetalLayer metal;
  WGPUSType st = WGPUSType_SurfaceSourceMetalLayer;
#else
  WGPUSurfaceDescriptorFromMetalLayer metal;
  WGPUSType st = WGPUSType_SurfaceDescriptorFromMetalLayer;
#endif
  memset(&metal, 0, sizeof metal);
  metal.chain.sType = st;
  metal.layer = native_window;
  desc.nextInChain = (WGPUChainedStruct*)&metal;
#elif defined(__ANDROID__)
  (void)native_display;
  static WGPUSurfaceSourceAndroidNativeWindow anw;
  memset(&anw, 0, sizeof anw);
  anw.chain.sType = WGPUSType_SurfaceSourceAndroidNativeWindow;
  anw.window = native_window;
  desc.nextInChain = (WGPUChainedStruct*)&anw;
#elif defined(__linux__)
  const char* drv = SDL_GetCurrentVideoDriver();
  if (drv && !strcmp(drv, "wayland")) {
#if defined(WGPU_STRLEN)
    static WGPUSurfaceSourceWaylandSurface wl;
    memset(&wl, 0, sizeof wl);
    wl.chain.sType = WGPUSType_SurfaceSourceWaylandSurface;
#else
    static WGPUSurfaceDescriptorFromWaylandSurface wl;
    memset(&wl, 0, sizeof wl);
    wl.chain.sType = WGPUSType_SurfaceDescriptorFromWaylandSurface;
#endif
    wl.chain.next = NULL;
    wl.display = native_display;
    wl.surface = native_window;
    desc.nextInChain = (WGPUChainedStruct*)&wl;
  } else {
#if defined(WGPU_STRLEN)
    static WGPUSurfaceSourceXlibWindow x11;
#else
    static WGPUSurfaceDescriptorFromXlibWindow x11;
#endif
    memset(&x11, 0, sizeof x11);
#if defined(WGPU_STRLEN)
    x11.chain.sType = WGPUSType_SurfaceSourceXlibWindow;
#else
    x11.chain.sType = WGPUSType_SurfaceDescriptorFromXlibWindow;
#endif
    x11.display = native_display;
    x11.window = (uint64_t)(uintptr_t)native_window;
    desc.nextInChain = (WGPUChainedStruct*)&x11;
  }
#else
  (void)native_display;
  gpu_log_once("webgpu_create_surface (platform descriptor unavailable)");
  return false;
#endif
  WGPUSurface surface = wgpuInstanceCreateSurface(g_instance, &desc);
  if (!surface) {
    fprintf(stderr, "[gpu] wgpuInstanceCreateSurface failed\n");
    return false;
  }
  g_surface = (void*)surface;
  fprintf(stderr, "[gpu] surface created\n");
  return true;
#else
  (void)native_window; (void)native_display;
  gpu_log_once("webgpu_create_surface (surface support not compiled in)");
  return false;
#endif
}

void* webgpu_surface_handle(void) { return g_surface; }

/* The engine's last SurfaceConfigure, kept so a replacement surface (Android
 * destroys the window's surface whenever the app leaves the screen) can be
 * configured the same way without the engine knowing.  The engine keeps its
 * handle to the first surface; SurfaceConfigure and present always use the
 * live one, so the swap is invisible to it. */
static WGPUSurfaceConfiguration g_saved_cfg;
static WGPUTextureFormat g_saved_view_fmts[8];
static int g_saved_cfg_ok;
static volatile int g_surface_gone;

void webgpu_surface_lost(void) {
  if (!g_surface_gone) fprintf(stderr, "[gpu] surface lost (window hidden)\n");
  g_surface_gone = 1;
}

void webgpu_surface_restore(void) {
  if (g_surface_gone) fprintf(stderr, "[gpu] surface back\n");
  g_surface_gone = 0;
}

bool webgpu_surface_replace(void* native_window, void* native_display) {
#if defined(WEBLOX_HAVE_DAWN) && defined(WEBLOX_HAVE_DAWN_SURFACE)
  void* old = g_surface;
  g_surface = NULL;
  if (!webgpu_create_surface(native_window, native_display)) {
    g_surface = old;
    return false;
  }
  if (g_saved_cfg_ok) {
    g_saved_cfg.viewFormats = g_saved_cfg.viewFormatCount ? g_saved_view_fmts : NULL;
    wgpuSurfaceConfigure((WGPUSurface)g_surface, &g_saved_cfg);
  }
  /* the engine still holds its own reference to the old surface (taken in
   * InstanceCreateSurface); this drops only the host's */
  if (old) {
    wgpuSurfaceUnconfigure((WGPUSurface)old);
    wgpuSurfaceRelease((WGPUSurface)old);
  }
  g_surface_gone = 0;
  fprintf(stderr, "[gpu] surface replaced (configured=%d)\n", g_saved_cfg_ok);
  return true;
#else
  (void)native_window; (void)native_display;
  return false;
#endif
}

#if defined(WEBLOX_HAVE_DAWN) && defined(WGPU_STRLEN)
static char g_gpu_vendor[128], g_gpu_renderer[256];
static void gpu_adapter_names(void) {
  static int done;
  if (done || !g_adapter) return;
  done = 1;
  WGPUAdapterInfo info;
  memset(&info, 0, sizeof info);
  if (wgpuAdapterGetInfo(g_adapter, &info) != WGPUStatus_Success) return;
  #define SV_COPY(dst, sv) do { size_t n_ = (sv).data ? ((sv).length == WGPU_STRLEN ? strlen((sv).data) : (sv).length) : 0; \
    if (n_ >= sizeof dst) n_ = sizeof dst - 1; if (n_) memcpy(dst, (sv).data, n_); dst[n_] = 0; } while (0)
  SV_COPY(g_gpu_vendor, info.vendor);
  SV_COPY(g_gpu_renderer, info.device);
  if (!g_gpu_renderer[0]) SV_COPY(g_gpu_renderer, info.description);
  #undef SV_COPY
  wgpuAdapterInfoFreeMembers(info);
  fprintf(stderr, "[gpu] adapter vendor=\"%s\" device=\"%s\"\n", g_gpu_vendor, g_gpu_renderer);
}
const char* webgpu_adapter_vendor(void) {
  gpu_adapter_names();
  return g_gpu_vendor[0] ? g_gpu_vendor : "ARM";
}
const char* webgpu_adapter_renderer(void) {
  gpu_adapter_names();
  return g_gpu_renderer[0] ? g_gpu_renderer : "Mali-G78";
}
#else
const char* webgpu_adapter_vendor(void) { return ""; }
const char* webgpu_adapter_renderer(void) { return ""; }
#endif

static int wc_stall_log(void) {
  if (g_stall_log_cached < 0) g_stall_log_cached = getenv("WC_STALL_LOG") != NULL;
  return g_stall_log_cached;
}
static int wc_present_drop_log(void) {
  if (g_present_drop_log_cached < 0)
    g_present_drop_log_cached = getenv("WC_PRESENT_DROP_LOG") != NULL;
  return g_present_drop_log_cached;
}
bool webgpu_surface_active(void) { return g_surface != NULL; }

void webgpu_object_stats(unsigned* live, unsigned long long* released,
                         unsigned long long* unreleased) {
#if defined(WEBLOX_HAVE_DAWN)
  if (live) *live = g_obj_count;
  if (released) *released = g_obj_released;
  if (unreleased) *unreleased = g_obj_leaked;
#else
  if (live) *live = 0;
  if (released) *released = 0;
  if (unreleased) *unreleased = 0;
#endif
}

u64 webgpu_presents(void) { return g_presents; }

#if defined(WEBLOX_HAVE_DAWN)
typedef struct {
  const char* name;
  u32 want_handle;
  u32 argc;
  const u64* args;
} gpu_call;

/* Buffer mapping.  The browser glue allocates a guest copy in
 * `emwgpuBufferGetConstMappedRange` and frees it on `emwgpuBufferUnmap`
 * (`bufferOnUnmaps` in WebClient-beta.js); mirror that here. */
typedef struct {
  u32 buffer;
  u32 guest;
} gpu_map_alloc;

static gpu_map_alloc g_maps[256];
static unsigned g_map_count;
static volatile int g_map_done;
static int g_map_status;

#if defined(WGPU_STRLEN)
static void on_buffer_map(WGPUMapAsyncStatus status, WGPUStringView message,
                          void* u1, void* u2) {
  (void)message; (void)u1; (void)u2;
  g_map_status = (int)status;
  g_map_done = 1;
}
#endif

static void gpu_unmap_guest_copies(u32 buffer) {
  w2c_WebClient* inst = weblox_current_instance();
  if (!inst) return;
  for (unsigned i = 0; i < g_map_count;) {
    if (g_maps[i].buffer == buffer) {
      w2c_WebClient_free(inst, g_maps[i].guest);
      g_maps[i] = g_maps[--g_map_count];
    } else {
      ++i;
    }
  }
}

static u32 gpu_get_const_mapped_range(u32 handle, u32 offset, u32 size) {
  if (!weblox_current_instance()) return 0;
  WGPUBuffer b = (WGPUBuffer)gpu_get(handle);
  if (!b) return 0;
  size_t map_size = (size == 0xFFFFFFFFu) ? WGPU_WHOLE_MAP_SIZE : (size_t)size;
  const void* src = wgpuBufferGetConstMappedRange(b, offset, map_size);
  if (!src) {
    gpu_log_once("BufferGetConstMappedRange (not mapped)");
    return 0;
  }
  size_t len = (map_size == WGPU_WHOLE_MAP_SIZE)
                   ? (size_t)(wgpuBufferGetSize(b) - offset)
                   : map_size;
  if (!len || len > 256u * 1024u * 1024u) {
    gpu_log_once("BufferGetConstMappedRange (bad size)");
    return 0;
  }
  w2c_WebClient* inst = weblox_current_instance();
  u32 guest = inst ? w2c_WebClient_malloc(inst, (u32)len) : 0;
  if (!guest) return 0;
  unsigned char* dst = guest_ptr(guest, len);
  if (!dst) {
    w2c_WebClient_free(inst, guest);
    return 0;
  }
  memcpy(dst, src, len);
  if (g_map_count < sizeof g_maps / sizeof g_maps[0]) {
    g_maps[g_map_count].buffer = handle;
    g_maps[g_map_count].guest = guest;
    ++g_map_count;
  } else {
    gpu_log_once("buffer map table full");
    w2c_WebClient_free(inst, guest);
    return 0;
  }
  return guest;
}

/* The browser glue allocates every object the engine keeps as a C++ wrapper
 * with the matching `emwgpuCreate*` export and returns that guest pointer.
 * The host table is keyed by the same value, so the engine's release path
 * sees a real vtable instead of a small host index. */
typedef u32 (*gpu_wrap_fn)(w2c_WebClient*, u32);

/* The wrapper export names the object's type, so it also picks the release
 * that `emwgpuDelete` must run. */
static gpu_release_fn gpu_release_for(gpu_wrap_fn wrap, unsigned char* kind) {
  *kind = GPU_KIND_OTHER;
  if (wrap == w2c_WebClient_emwgpuCreateTextureView) {
    *kind = GPU_KIND_VIEW;
    return gpu_release_TextureView;
  }
  if (wrap == w2c_WebClient_emwgpuCreateSampler) return gpu_release_Sampler;
  if (wrap == w2c_WebClient_emwgpuCreateBindGroup) return gpu_release_BindGroup;
  if (wrap == w2c_WebClient_emwgpuCreateBindGroupLayout)
    return gpu_release_BindGroupLayout;
  if (wrap == w2c_WebClient_emwgpuCreatePipelineLayout)
    return gpu_release_PipelineLayout;
  if (wrap == w2c_WebClient_emwgpuCreateRenderPipeline)
    return gpu_release_RenderPipeline;
  if (wrap == w2c_WebClient_emwgpuCreateComputePipeline)
    return gpu_release_ComputePipeline;
  if (wrap == w2c_WebClient_emwgpuCreateQuerySet) return gpu_release_QuerySet;
  if (wrap == w2c_WebClient_emwgpuCreateCommandEncoder)
    return gpu_release_CommandEncoder;
  if (wrap == w2c_WebClient_emwgpuCreateCommandBuffer)
    return gpu_release_CommandBuffer;
  if (wrap == w2c_WebClient_emwgpuCreateRenderPassEncoder)
    return gpu_release_RenderPassEncoder;
  if (wrap == w2c_WebClient_emwgpuCreateComputePassEncoder)
    return gpu_release_ComputePassEncoder;
  if (wrap == w2c_WebClient_emwgpuCreateTexture) return gpu_release_Texture;
  return NULL;
}

static u32 gpu_wrapped(void* object, gpu_wrap_fn wrap) {
  u32 key = 0;
  if (object && weblox_current_instance()) key = wrap(weblox_current_instance(), 0);
  if (!object || !key) {
    /* Never fall back to a dense host index here: the engine stores this as
     * a WGPU object pointer and later makes indirect calls through it. */
    static unsigned failed = 0;
    if (failed < 8) {
      ++failed;
      fprintf(stderr, "[gpu] wrapper alloc failed object=%p key=%u\n",
              object, key);
    }
    return 0;
  }
  unsigned char kind;
  gpu_release_fn release = gpu_release_for(wrap, &kind);
  return gpu_put_kind(object, key, release, kind);
}

/* engine=1 means the engine already allocated a wrapper pointer and passed it
 * as the third import argument.  Register the native object under that exact
 * pointer; allocating a different one leaves the engine's handle unresolved
 * and turns every later command into a silent no-op. */
static u32 gpu_wrapped_at(void* object, gpu_wrap_fn wrap, u32 want, int engine) {
  if (!object) return 0;
  if (engine) {
    if (!want) {
      static unsigned no_want = 0;
      if (no_want < 8) {
        ++no_want;
        fprintf(stderr, "[gpu] engine wrapper missing for object=%p\n", object);
      }
      return 0;
    }
    unsigned char kind;
    gpu_release_fn release = gpu_release_for(wrap, &kind);
    return gpu_put_kind(object, want, release, kind);
  }
  return gpu_wrapped(object, wrap);
}

static u32 gpu_engine_handle(u32 want, gpu_wrap_fn wrap) {
  if (want) return want;
  if (!weblox_current_instance()) return 0;
  return wrap(weblox_current_instance(), 0);
}

/* Creation helpers shared by the wgpu* (host-allocated handle) and emwgpu*
 * (engine-supplied handle) families. */
static u32 gpu_new_buffer(WGPUDevice dev, u32 desc, u32 want) {
  WGPUBufferDescriptor d = gpu_buffer_desc(desc);
  return gpu_put_kind(wgpuDeviceCreateBuffer(dev, &d), want,
                      gpu_release_Buffer, GPU_KIND_BUFFER);
}
static u32 gpu_new_texture(WGPUDevice dev, u32 desc, u32 want) {
  WGPUTextureFormat fmts[8];
  size_t nf = 0;
  WGPUTextureDescriptor d = gpu_texture_desc(desc, fmts, &nf);
  return gpu_put_kind(wgpuDeviceCreateTexture(dev, &d), want,
                      gpu_release_Texture, GPU_KIND_OTHER);
}
static u32 gpu_new_shader(WGPUDevice dev, u32 desc, u32 want) {
  /* ShaderModuleDescriptor: nextInChain is a WGSL descriptor with
   * sType=2 and a StringView at +8; label at +4. */
  WGPUShaderModuleDescriptor d;
  memset(&d, 0, sizeof d);
  d.label = GPU_LABEL(g_label(desc));
  u32 chain = g_u32(desc);
  const char* code = NULL;
  static char code_buf[256 * 1024];
  size_t code_len = 0;
  if (chain) {
    /* The chain is {nextInChain, sType, code StringView}; the view starts at
     * +8.  g_label() would add another 4 and read the length as a pointer. */
    code_len = g_copy_guest_string(chain + 8, code_buf, sizeof code_buf);
  } else {
    code_buf[0] = '\0';
  }
  code = code_len ? code_buf : NULL;
  static unsigned shader_logs = 0;
  if (shader_logs < 4) {
    ++shader_logs;
    fprintf(stderr, "[gpu] shader desc=%u chain=%u code=%zu bytes\n", desc,
            chain, code_len);
  }
  if (code_len == sizeof code_buf - 1)
    fprintf(stderr, "[gpu] shader source truncated at %zu bytes\n",
            (size_t)(sizeof code_buf - 1));
#if defined(WGPU_STRLEN)
  WGPUShaderSourceWGSL wgsl;
  memset(&wgsl, 0, sizeof wgsl);
  wgsl.chain.sType = WGPUSType_ShaderSourceWGSL;
  wgsl.code = g_sv(code_buf);
  d.nextInChain = &wgsl.chain;
#else
  WGPUShaderModuleWGSLDescriptor wgsl;
  memset(&wgsl, 0, sizeof wgsl);
  wgsl.chain.sType = WGPUSType_ShaderModuleWGSLDescriptor;
  wgsl.code = code_buf;
  d.nextInChain = (const WGPUChainedStruct*)&wgsl;
#endif
#if defined(WEBLOX_HAVE_SDL3)
  const u64 shader_start = SDL_GetTicksNS();
#endif
  WGPUShaderModule module = wgpuDeviceCreateShaderModule(dev, &d);
#if defined(WEBLOX_HAVE_SDL3)
  const u64 shader_ns = SDL_GetTicksNS() - shader_start;
  g_create_ns += shader_ns;
  ++g_create_shaders;
  if (wc_stall_log() && shader_ns > 50000000ull)
    fprintf(stderr, "[slow] shader-module %.0f ms bytes=%zu\n",
            (double)shader_ns / 1000000.0, code_len);
#endif
  return gpu_put_kind(module, want, gpu_release_ShaderModule, GPU_KIND_OTHER);
}
#endif

u32 webgpu_dispatch(const char* name, const u64* args, u32 argc) {
  if (!name || !*name) return 0;
#if defined(WEBLOX_HAVE_DAWN)
  const char* n = name;
  if (!strncmp(n, "wgpu", 4) && n[4]) n += 4;
  else if (!strncmp(n, "emwgpu", 6) && n[6]) n += 6;
  const u32 a0 = argc > 0 ? (u32)args[0] : 0;
  const u32 a1 = argc > 1 ? (u32)args[1] : 0;
  const u32 a2 = argc > 2 ? (u32)args[2] : 0;
  const u32 a3 = argc > 3 ? (u32)args[3] : 0;
  const u32 a4 = argc > 4 ? (u32)args[4] : 0;
  const u32 a5 = argc > 5 ? (u32)args[5] : 0;
  WGPUDevice dev = g_device;

  if (!strcmp(n, "InstanceProcessEvents")) {
    if (g_instance) wgpuInstanceProcessEvents(g_instance);
    return 0;
  }
  if (!strcmp(n, "InstanceCreateSurface")) {
    if (!g_instance || !g_surface) return 0;
    /* The engine passes a browser canvas descriptor in guest memory.  This
     * host owns one SDL window and one surface; hand that surface out with
     * an extra reference so the engine's release cannot dangle g_surface.
     * WebClient.js `p_` returns `emwgpuCreateSurface(0)`, a guest wrapper
     * pointer; the engine stores and releases that pointer, so it must not
     * be a dense host index. */
    wgpuSurfaceAddRef((WGPUSurface)g_surface);
    const u32 key = gpu_engine_handle(0, w2c_WebClient_emwgpuCreateSurface);
    if (!key) {
      gpu_log_once("InstanceCreateSurface (no engine wrapper)");
      return 0;
    }
    /* Balances the AddRef above when the engine drops its handle. */
    return gpu_put_kind(g_surface, key, gpu_release_Surface, GPU_KIND_OTHER);
  }
  if (!strcmp(n, "DeviceGetQueue")) {
    if (!dev) { gpu_log_once("DeviceGetQueue (no device)"); return 0; }
    return gpu_put_kind(wgpuDeviceGetQueue(dev), 0, gpu_release_Queue,
                        GPU_KIND_OTHER);
  }
  if (!strcmp(n, "DeviceCreateBuffer")) {
    if (!dev) { gpu_log_once("DeviceCreateBuffer (no device)"); return 0; }
    /* emwgpuDeviceCreateBuffer(device, desc, handle) vs
     * wgpuDeviceCreateBuffer(device, desc). */
    u32 want = (name[0] == 'e') ? a2 : 0;
    if (name[0] == 'e' && !want) {
      gpu_log_once("DeviceCreateBuffer (no engine wrapper)");
      return 0;
    }
    u32 h = gpu_new_buffer(dev, a1, want);
    if (name[0] == 'e' && want) return h ? 1 : 0;
    return h;
  }
  if (!strcmp(n, "DeviceCreateTexture")) {
    if (!dev) { gpu_log_once("DeviceCreateTexture (no device)"); return 0; }
    /* emwgpuDeviceCreateTexture(device, desc, WGPUTexture* out) vs
     * wgpuDeviceCreateTexture(device, desc). */
    u32 want = (name[0] == 'e') ? a2 : 0;
    if (name[0] == 'e' && !want) {
      gpu_log_once("DeviceCreateTexture (no engine wrapper)");
      return 0;
    }
    if (name[0] != 'e')
      want = gpu_engine_handle(want, w2c_WebClient_emwgpuCreateTexture);
    if (!want) return 0;
    u32 h = gpu_new_texture(dev, a1, want);
    if (name[0] == 'e' && want) return h ? 1 : 0;
    return h;
  }
  if (!strcmp(n, "DeviceCreateShaderModule")) {
    if (!dev) { gpu_log_once("DeviceCreateShaderModule (no device)"); return 0; }
    u32 want = (name[0] == 'e') ? a2 : 0;
    if (name[0] == 'e' && !want) {
      gpu_log_once("DeviceCreateShaderModule (no engine wrapper)");
      return 0;
    }
    u32 h = gpu_new_shader(dev, a1, want);
    if (h) ++g_shaders;
    if (name[0] == 'e' && want) return h ? 1 : 0;
    return h;
  }
  if (!strcmp(n, "DeviceCreateSampler")) {
    if (!dev) { gpu_log_once("DeviceCreateSampler (no device)"); return 0; }
    WGPUSamplerDescriptor d = gpu_sampler_desc(a1);
    return gpu_wrapped_at(wgpuDeviceCreateSampler(dev, &d),
                          w2c_WebClient_emwgpuCreateSampler,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceCreateTextureView") || !strcmp(n, "TextureCreateView")) {
    WGPUTexture tex = (WGPUTexture)gpu_get(a0);
    if (!tex) { gpu_log_once("TextureCreateView (bad texture)"); return 0; }
    WGPUTextureViewDescriptor d;
    WGPUTextureViewDescriptor* dp = NULL;
    if (a1) {
      d = gpu_texture_view_desc(a1);
      if (!d.mipLevelCount) d.mipLevelCount = WGPU_MIP_LEVEL_COUNT_UNDEFINED;
      if (!d.arrayLayerCount) d.arrayLayerCount = WGPU_ARRAY_LAYER_COUNT_UNDEFINED;
      dp = &d;
    }
    WGPUTextureView view = wgpuTextureCreateView(tex, dp);
    if (view && g_view_binding_count <
                     sizeof g_view_bindings / sizeof g_view_bindings[0]) {
      g_view_bindings[g_view_binding_count].view = view;
      g_view_bindings[g_view_binding_count].texture = tex;
      ++g_view_binding_count;
    }
    return gpu_wrapped_at(view, w2c_WebClient_emwgpuCreateTextureView,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceCreateBindGroupLayout")) {
    if (!dev) { gpu_log_once("DeviceCreateBindGroupLayout (no device)"); return 0; }
    WGPUBindGroupLayoutEntry e[16];
    size_t ne = 0;
    WGPUBindGroupLayoutDescriptor d = gpu_bgl_desc(a1, e, 16, &ne);
    return gpu_wrapped_at(wgpuDeviceCreateBindGroupLayout(dev, &d),
                          w2c_WebClient_emwgpuCreateBindGroupLayout,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceCreateBindGroup")) {
    if (!dev) { gpu_log_once("DeviceCreateBindGroup (no device)"); return 0; }
    WGPUBindGroupEntry e[16];
    size_t ne = 0;
    WGPUBindGroupDescriptor d = gpu_bg_desc(a1, e, 16, &ne);
    return gpu_wrapped_at(wgpuDeviceCreateBindGroup(dev, &d),
                          w2c_WebClient_emwgpuCreateBindGroup,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceCreatePipelineLayout")) {
    if (!dev) { gpu_log_once("DeviceCreatePipelineLayout (no device)"); return 0; }
    WGPUBindGroupLayout l[16];
    size_t nl = 0;
    WGPUPipelineLayoutDescriptor d = gpu_pl_desc(a1, l, 16, &nl);
    return gpu_wrapped_at(wgpuDeviceCreatePipelineLayout(dev, &d),
                          w2c_WebClient_emwgpuCreatePipelineLayout,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceCreateRenderPipeline")) {
    if (!dev) { gpu_log_once("DeviceCreateRenderPipeline (no device)"); return 0; }
    WGPURenderPipelineDescriptor d = gpu_render_pipeline_desc(a1);
#if defined(WEBLOX_HAVE_SDL3)
    const u64 pipe_start = SDL_GetTicksNS();
#endif
    WGPURenderPipeline pipe = wgpuDeviceCreateRenderPipeline(dev, &d);
#if defined(WEBLOX_HAVE_SDL3)
    g_create_ns += SDL_GetTicksNS() - pipe_start;
    ++g_create_pipelines;
#endif
#if defined(WEBLOX_HAVE_SDL3)
    const u64 pipe_ns = SDL_GetTicksNS() - pipe_start;
    if (wc_stall_log() && pipe_ns > 50000000ull)
      fprintf(stderr, "[slow] render-pipeline %.0f ms\n",
              (double)pipe_ns / 1000000.0);
#endif
    u32 h = gpu_wrapped_at(pipe,
                           w2c_WebClient_emwgpuCreateRenderPipeline,
                           (name[0] == 'e') ? a2 : 0, name[0] == 'e');
    if (h) ++g_pipelines;
    return h;
  }
  if (!strcmp(n, "DeviceCreateComputePipeline")) {
    if (!dev) { gpu_log_once("DeviceCreateComputePipeline (no device)"); return 0; }
    WGPUComputePipelineDescriptor d = gpu_compute_pipeline_desc(a1);
    static unsigned compute_logs = 0;
    if (compute_logs < 8) {
      ++compute_logs;
      fprintf(stderr,
              "[gpu] compute desc p=%u module=%u entry=%u/%u consts=%u/%u\n",
              a1, g_u32(a1 + 20), g_u32(a1 + 24), g_u32(a1 + 28),
              g_u32(a1 + 32), g_u32(a1 + 36));
    }
#if defined(WEBLOX_HAVE_SDL3)
    const u64 cpipe_start = SDL_GetTicksNS();
#endif
    WGPUComputePipeline cpipe = wgpuDeviceCreateComputePipeline(dev, &d);
#if defined(WEBLOX_HAVE_SDL3)
    g_create_ns += SDL_GetTicksNS() - cpipe_start;
    ++g_create_pipelines;
#endif
#if defined(WEBLOX_HAVE_SDL3)
    const u64 cpipe_ns = SDL_GetTicksNS() - cpipe_start;
    if (wc_stall_log() && cpipe_ns > 50000000ull)
      fprintf(stderr, "[slow] compute-pipeline %.0f ms\n",
              (double)cpipe_ns / 1000000.0);
#endif
    u32 h = gpu_wrapped_at(cpipe,
                           w2c_WebClient_emwgpuCreateComputePipeline,
                           (name[0] == 'e') ? a2 : 0, name[0] == 'e');
    if (h) ++g_pipelines;
    return h;
  }
  if (!strcmp(n, "DeviceCreateQuerySet")) {
    if (!dev) { gpu_log_once("DeviceCreateQuerySet (no device)"); return 0; }
    WGPUQuerySetDescriptor d;
    memset(&d, 0, sizeof d);
    d.label = GPU_LABEL(g_label(a1));
    d.type = (WGPUQueryType)g_u32(a1 + 12);
    d.count = g_u32(a1 + 16);
    return gpu_wrapped_at(wgpuDeviceCreateQuerySet(dev, &d),
                          w2c_WebClient_emwgpuCreateQuerySet,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceCreateCommandEncoder")) {
    if (!dev) { gpu_log_once("DeviceCreateCommandEncoder (no device)"); return 0; }
    WGPUCommandEncoderDescriptor d;
    memset(&d, 0, sizeof d);
    d.label = GPU_LABEL(g_label(a1));
    return gpu_wrapped_at(wgpuDeviceCreateCommandEncoder(dev, &d),
                          w2c_WebClient_emwgpuCreateCommandEncoder,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "DeviceDestroy")) {
    if (dev) { wgpuDeviceRelease(dev); g_device = NULL; g_queue = NULL; }
    g_ready = 0;
    return 0;
  }
  if (!strcmp(n, "DeviceHasFeature")) {
    if (!dev) return 0;
    return wgpuDeviceHasFeature(dev, (WGPUFeatureName)a1) ? 1 : 0;
  }
  if (!strcmp(n, "DeviceGetLimits")) {
    /* WebClient.js fillLimitStruct writes the 32-bit guest layout field by
     * field: nextInChain at 0 (left alone), u32 limits from 4, and the three
     * u64 fields at 64/72/96.  A native memcpy would use 64-bit pointers and
     * shift everything.  The engine stops WebGPU bring-up here when the
     * limits are not written. */
    if (!dev || argc < 2) return 1; /* WGPUStatus_Error */
    unsigned char* g = guest_ptr(a1, 152);
    if (!g) return 1;
    WGPULimits lim;
    memset(&lim, 0, sizeof lim);
    if (wgpuDeviceGetLimits(dev, &lim) != WGPUStatus_Success) return 1;
#define GUEST_U32(off, field)                                                    \
  do {                                                                            \
    u32 v_ = (u32)lim.field;                                                      \
    memcpy(g + (off), &v_, sizeof v_);                                            \
  } while (0)
#define GUEST_U64(off, field)                                                    \
  do {                                                                            \
    u64 v_ = (u64)lim.field;                                                      \
    memcpy(g + (off), &v_, sizeof v_);                                            \
  } while (0)
    GUEST_U32(4, maxTextureDimension1D);
    GUEST_U32(8, maxTextureDimension2D);
    GUEST_U32(12, maxTextureDimension3D);
    GUEST_U32(16, maxTextureArrayLayers);
    GUEST_U32(20, maxBindGroups);
    GUEST_U32(24, maxBindGroupsPlusVertexBuffers);
    GUEST_U32(28, maxBindingsPerBindGroup);
    GUEST_U32(32, maxDynamicUniformBuffersPerPipelineLayout);
    GUEST_U32(36, maxDynamicStorageBuffersPerPipelineLayout);
    GUEST_U32(40, maxSampledTexturesPerShaderStage);
    GUEST_U32(44, maxSamplersPerShaderStage);
    GUEST_U32(48, maxStorageBuffersPerShaderStage);
    GUEST_U32(52, maxStorageTexturesPerShaderStage);
    GUEST_U32(56, maxUniformBuffersPerShaderStage);
    GUEST_U64(64, maxUniformBufferBindingSize);
    GUEST_U64(72, maxStorageBufferBindingSize);
    GUEST_U32(80, minUniformBufferOffsetAlignment);
    GUEST_U32(84, minStorageBufferOffsetAlignment);
    GUEST_U32(88, maxVertexBuffers);
    GUEST_U64(96, maxBufferSize);
    GUEST_U32(104, maxVertexAttributes);
    GUEST_U32(108, maxVertexBufferArrayStride);
    GUEST_U32(112, maxInterStageShaderVariables);
    GUEST_U32(116, maxColorAttachments);
    GUEST_U32(120, maxColorAttachmentBytesPerSample);
    GUEST_U32(124, maxComputeWorkgroupStorageSize);
    GUEST_U32(128, maxComputeInvocationsPerWorkgroup);
    GUEST_U32(132, maxComputeWorkgroupSizeX);
    GUEST_U32(136, maxComputeWorkgroupSizeY);
    GUEST_U32(140, maxComputeWorkgroupSizeZ);
    GUEST_U32(144, maxComputeWorkgroupsPerDimension);
    GUEST_U32(148, maxImmediateSize);
#undef GUEST_U32
#undef GUEST_U64
    return 0; /* WGPUStatus_Success */
  }
  if (!strcmp(n, "BufferGetSize")) {
    WGPUBuffer b = (WGPUBuffer)gpu_get(a0);
    return b ? (u32)wgpuBufferGetSize(b) : 0;
  }
  if (!strcmp(n, "BufferRelease")) {
    WGPUBuffer b = (WGPUBuffer)gpu_take(a0);
    if (b) wgpuBufferRelease(b);
    return 0;
  }
  if (!strcmp(n, "TextureRelease")) {
    WGPUTexture t = (WGPUTexture)gpu_take(a0);
    if (t) wgpuTextureRelease(t);
    return 0;
  }
  if (!strcmp(n, "TextureViewRelease")) {
    WGPUTextureView v = (WGPUTextureView)gpu_take(a0);
    if (v) wgpuTextureViewRelease(v);
    return 0;
  }
  if (!strcmp(n, "ShaderModuleRelease")) {
    WGPUShaderModule s = (WGPUShaderModule)gpu_take(a0);
    if (s) wgpuShaderModuleRelease(s);
    return 0;
  }
  if (!strcmp(n, "CommandEncoderRelease")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_take(a0);
    if (e) wgpuCommandEncoderRelease(e);
    return 0;
  }
  if (!strcmp(n, "QueueRelease")) {
    WGPUQueue q = (WGPUQueue)gpu_take(a0);
    if (q) wgpuQueueRelease(q);
    return 0;
  }
  if (!strcmp(n, "QueueSubmit")) {
    if (weblox_full_headless()) {
      /* No GPU work to submit. Still bump the counter so throughput stats
       * look consistent and the frame-end tap fires. */
      ++g_submits;
      weblox_game_tap_observe_frame_end();
      return 0;
    }
    /* Handle 0 is the preinitialized device's default queue: the engine uses
     * device.queue without calling DeviceGetQueue. */
    WGPUQueue q = a0 ? (WGPUQueue)gpu_get(a0) : g_queue;
    if (!q) { gpu_log_once("QueueSubmit (bad queue)"); return 0; }
    u32 count = (u32)args[1];
    WGPUCommandBuffer list[64];
    const u32 ptr = (u32)args[2];
    if (count > 64) count = 64;
    for (u32 i = 0; i < count; ++i)
      list[i] = (WGPUCommandBuffer)gpu_get(g_u32(ptr + i * 4));
#if defined(WEBLOX_HAVE_SDL3)
    const u64 submit_start = SDL_GetTicksNS();
    wgpuQueueSubmit(q, count, list);
    const u64 submit_ns = SDL_GetTicksNS() - submit_start;
    if (wc_stall_log() && submit_ns > 250000000ull)
      fprintf(stderr, "[stall] QueueSubmit %.0f ms count=%u\n",
              (double)submit_ns / 1000000.0, count);
#else
    wgpuQueueSubmit(q, count, list);
#endif
    if (count) ++g_submits;
    /* Frame boundary: publish the frame's accumulated UI rects. */
    weblox_game_tap_observe_frame_end();
    return 0;
  }
  if (!strcmp(n, "QueueWriteBuffer")) {
    WGPUQueue q = a0 ? (WGPUQueue)gpu_get(a0) : g_queue;
    WGPUBuffer b = (WGPUBuffer)gpu_get(a1);
    if (!q || !b) { gpu_log_once("QueueWriteBuffer (bad handle)"); return 0; }
    /* WebClient.js v_: (queue, buffer, bufferOffset, dataPtr, size). */
    const void* src = guest_ptr(a3, (size_t)args[4]);
    if (src) {
      if (!weblox_full_headless())
        wgpuQueueWriteBuffer(q, b, args[2], src, (size_t)args[4]);
      /* Camera CFrame tap: inspect each upload for a view matrix. */
      weblox_game_tap_observe_gpu_upload((unsigned)args[2], src,
                                         (size_t)args[4]);
    }
    return 0;
  }
  if (!strcmp(n, "QueueWriteTexture")) {
    if (weblox_full_headless()) return 0;  /* no texture uploads */
    WGPUQueue q = a0 ? (WGPUQueue)gpu_get(a0) : g_queue;
    if (!q) { gpu_log_once("QueueWriteTexture (bad queue)"); return 0; }
    /* WebClient.js b_: (queue, textureInfo, dataPtr, size, layout, extent). */
    const void* src = guest_ptr(a2, (size_t)args[3]);
    WGPUTexelCopyTextureInfo dst = gpu_texel_copy_texture(a1);
    WGPUTexelCopyBufferLayout layout;
    memset(&layout, 0, sizeof layout);
    layout.offset = g_u64((u32)args[4]);
    layout.bytesPerRow = g_u32((u32)args[4] + 8);
    layout.rowsPerImage = g_u32((u32)args[4] + 12);
    WGPUExtent3D extent;
    gpu_extent3d(a5, &extent);
    if (src) {
#if defined(WEBLOX_HAVE_SDL3)
      const u64 write_start = SDL_GetTicksNS();
      wgpuQueueWriteTexture(q, &dst, src, (size_t)args[3], &layout, &extent);
      const u64 write_ns = SDL_GetTicksNS() - write_start;
      if (wc_stall_log() && write_ns > 250000000ull)
        fprintf(stderr, "[stall] QueueWriteTexture %.0f ms bytes=%llu\n",
                (double)write_ns / 1000000.0,
                (unsigned long long)args[3]);
#else
      wgpuQueueWriteTexture(q, &dst, src, (size_t)args[3], &layout, &extent);
#endif
    }
    return 0;
  }
  if (!strcmp(n, "SurfaceConfigure")) {
    WGPUSurface s = (WGPUSurface)gpu_get(a0);
    if (!s) { gpu_log_once("SurfaceConfigure (bad surface)"); return 0; }
    WGPUTextureFormat fmts[8];
    size_t nf = 0;
    WGPUSurfaceConfiguration c = gpu_surface_config(a1, fmts, &nf);
    c.usage |= WGPUTextureUsage_CopyDst; /* the host copies frames (and the loading cover) into it */
    g_surface_format = c.format; g_surface_w = c.width; g_surface_h = c.height; g_surface_engine = 1;
    if (gpu_trace())
      fprintf(stderr, "[gpu] surface configure %ux%u fmt=%d usage=%x\n",
              c.width, c.height, (int)c.format, (unsigned)c.usage);
    /* remember it for a replacement surface (webgpu_surface_replace) */
    g_saved_cfg = c;
    if (g_saved_cfg.viewFormatCount > 8) g_saved_cfg.viewFormatCount = 8;
    for (size_t i = 0; i < g_saved_cfg.viewFormatCount; ++i)
      g_saved_view_fmts[i] = c.viewFormats[i];
    g_saved_cfg_ok = 1;
    /* the live surface, not the engine's handle: after a replacement they
     * differ and the engine's one is no longer on screen */
    if (g_surface && (void*)s != g_surface) s = (WGPUSurface)g_surface;
    if (g_surface_gone) return 0;
    wgpuSurfaceConfigure(s, &c);
    return 0;
  }
  if (!strcmp(n, "TextureGetUsage")) {
    WGPUTexture t = (WGPUTexture)gpu_get(a0);
    return t ? (u32)wgpuTextureGetUsage(t) : 0;
  }
  if (!strcmp(n, "TextureGetDimension")) {
    WGPUTexture t = (WGPUTexture)gpu_get(a0);
    return t ? (u32)wgpuTextureGetDimension(t) : 0;
  }
  if (!strcmp(n, "TextureGetDepthOrArrayLayers")) {
    WGPUTexture t = (WGPUTexture)gpu_get(a0);
    return t ? wgpuTextureGetDepthOrArrayLayers(t) : 0;
  }
  if (!strcmp(n, "CommandEncoderFinish")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) { gpu_log_once("CommandEncoderFinish (bad encoder)"); return 0; }
    WGPUCommandBufferDescriptor d;
    memset(&d, 0, sizeof d);
    d.label = GPU_LABEL(g_label(a1));
    u32 h = gpu_wrapped_at(wgpuCommandEncoderFinish(e, &d),
                           w2c_WebClient_emwgpuCreateCommandBuffer,
                           (name[0] == 'e') ? a2 : 0, name[0] == 'e');
    if (h) ++g_command_buffers;
    return h;
  }
  if (!strcmp(n, "CommandEncoderBeginRenderPass")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) { gpu_log_once("BeginRenderPass (bad encoder)"); return 0; }
    WGPURenderPassColorAttachment colors[8];
    WGPURenderPassDepthStencilAttachment depth;
    WGPURenderPassDescriptor d = gpu_render_pass_desc(a1, colors, 8, &depth);
    WGPUTexture pass_tex =
        d.colorAttachmentCount ? gpu_view_texture(d.colorAttachments[0].view)
                               : NULL;
    g_pass_draws = 0;
    g_pass_w = pass_tex ? wgpuTextureGetWidth(pass_tex) : 0;
    g_pass_h = pass_tex ? wgpuTextureGetHeight(pass_tex) : 0;
    g_pass_samples = pass_tex ? wgpuTextureGetSampleCount(pass_tex) : 0;
    g_pass_big = g_pass_w >= 512 || g_pass_h >= 512;
    if (g_pass_big && gpu_trace())
      fprintf(stderr,
              "[gpu] pass target=%ux%u samples=%u fmt=%d load0=%d store0=%d "
              "resolve0=%p depth=%p clear=%.3f,%.3f,%.3f,%.3f\n",
              g_pass_w, g_pass_h, g_pass_samples,
              pass_tex ? (int)wgpuTextureGetFormat(pass_tex) : -1,
              d.colorAttachmentCount ? (int)d.colorAttachments[0].loadOp : -1,
              d.colorAttachmentCount ? (int)d.colorAttachments[0].storeOp : -1,
              d.colorAttachmentCount
                  ? (void*)d.colorAttachments[0].resolveTarget
                  : NULL,
              (void*)d.depthStencilAttachment,
              d.colorAttachmentCount ? d.colorAttachments[0].clearValue.r : 0.0,
              d.colorAttachmentCount ? d.colorAttachments[0].clearValue.g : 0.0,
              d.colorAttachmentCount ? d.colorAttachments[0].clearValue.b : 0.0,
              d.colorAttachmentCount ? d.colorAttachments[0].clearValue.a : 0.0);
    if (!g_pass_big && g_pass_w && g_pass_h && gpu_trace()) {
      static unsigned small_logs = 0;
      if (small_logs < 6) {
        ++small_logs;
        fprintf(stderr, "[gpu] pass target=%ux%u samples=%u depth=%p\n",
                g_pass_w, g_pass_h, g_pass_samples,
                (void*)d.depthStencilAttachment);
      }
    }
    return gpu_wrapped_at(wgpuCommandEncoderBeginRenderPass(e, &d),
                          w2c_WebClient_emwgpuCreateRenderPassEncoder,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "CommandEncoderBeginComputePass")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) { gpu_log_once("BeginComputePass (bad encoder)"); return 0; }
    /* Never pass the wasm32 guest descriptor to Dawn: its pointers are 32-bit
     * and a native read of `nextInChain` walks garbage.  WebClient.js `Nd`
     * only uses the label and optional timestampWrites; decode the label and
     * leave timestamp writes unset for now. */
    WGPUComputePassDescriptor d;
    memset(&d, 0, sizeof d);
    if (a1) d.label = GPU_LABEL(g_label(a1));
    return gpu_wrapped_at(wgpuCommandEncoderBeginComputePass(e, &d),
                          w2c_WebClient_emwgpuCreateComputePassEncoder,
                          (name[0] == 'e') ? a2 : 0, name[0] == 'e');
  }
  if (!strcmp(n, "CommandEncoderCopyBufferToBuffer")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) return 0;
    wgpuCommandEncoderCopyBufferToBuffer(
        e, (WGPUBuffer)gpu_get(a1), args[2], (WGPUBuffer)gpu_get((u32)args[3]),
        args[4], args[5]);
    return 0;
  }
  if (!strcmp(n, "CommandEncoderCopyTextureToBuffer")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) return 0;
    WGPUTexelCopyTextureInfo src = gpu_texel_copy_texture(a1);
    WGPUTexelCopyBufferInfo dst = gpu_texel_copy_buffer(a2);
    WGPUExtent3D extent;
    gpu_extent3d(a3, &extent);
    wgpuCommandEncoderCopyTextureToBuffer(e, &src, &dst, &extent);
    return 0;
  }
  if (!strcmp(n, "CommandEncoderCopyTextureToTexture")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) return 0;
    WGPUTexelCopyTextureInfo src = gpu_texel_copy_texture(a1);
    WGPUTexelCopyTextureInfo dst = gpu_texel_copy_texture(a2);
    WGPUExtent3D extent;
    gpu_extent3d(a3, &extent);
    wgpuCommandEncoderCopyTextureToTexture(e, &src, &dst, &extent);
    return 0;
  }
  if (!strcmp(n, "CommandEncoderResolveQuerySet")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (!e) return 0;
    wgpuCommandEncoderResolveQuerySet(
        e, (WGPUQuerySet)gpu_get(a1), (u32)args[2], a3,
        (WGPUBuffer)gpu_get((u32)args[4]), args[5]);
    return 0;
  }
  if (!strcmp(n, "CommandEncoderPushDebugGroup")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (e) wgpuCommandEncoderPushDebugGroup(e, GPU_LABEL(g_label(a1)));
    return 0;
  }
  if (!strcmp(n, "CommandEncoderPopDebugGroup")) {
    WGPUCommandEncoder e = (WGPUCommandEncoder)gpu_get(a0);
    if (e) wgpuCommandEncoderPopDebugGroup(e);
    return 0;
  }

  if (!strcmp(n, "RenderPassEncoderEnd")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderEnd(p);
    if (g_pass_big && gpu_trace())
      fprintf(stderr, "[gpu] pass end target=%ux%u draws=%llu\n", g_pass_w,
              g_pass_h, (unsigned long long)g_pass_draws);
    g_pass_big = 0;
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderDraw")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    /* Full-headless: engine thinks the draw happened; we skip it entirely.
     * Physics/scripts/replication don't need the GPU output. */
    if (weblox_full_headless()) { ++g_draws; ++g_pass_draws; return 0; }
    if (p) { wgpuRenderPassEncoderDraw(p, (u32)args[1], (u32)args[2],
                                       (u32)args[3], (u32)args[4]);
             if (g_pass_big && gpu_trace() && g_pass_draws < 8)
               fprintf(stderr, "[gpu] draw target=%ux%u v=%u/%u inst=%u/%u\n",
                       g_pass_w, g_pass_h, (u32)args[1], (u32)args[2],
                       (u32)args[3], (u32)args[4]);
             ++g_draws; ++g_pass_draws; }
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderDrawIndexed")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (weblox_full_headless()) { ++g_draws; ++g_pass_draws; return 0; }
    if (p) { wgpuRenderPassEncoderDrawIndexed(p, (u32)args[1], (u32)args[2],
                                             (u32)args[3], (u32)args[4],
                                             (u32)args[5]);
             if (g_pass_big && gpu_trace() && g_pass_draws < 8)
               fprintf(stderr,
                       "[gpu] drawidx target=%ux%u i=%u/%u vbase=%u inst=%u/%u\n",
                       g_pass_w, g_pass_h, (u32)args[1], (u32)args[2],
                       (u32)args[3], (u32)args[4], (u32)args[5]);
             ++g_draws; ++g_pass_draws; }
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetPipeline")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    WGPURenderPipeline rp = (WGPURenderPipeline)gpu_get(a1);
    if (!p) gpu_log_once("SetPipeline (bad pass)");
    if (!rp) gpu_log_once("SetPipeline (bad pipeline)");
    if (p && rp) wgpuRenderPassEncoderSetPipeline(p, rp);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetBindGroup")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    u32 count = (u32)args[3];
    const u32* offsets =
        count ? (const u32*)guest_ptr((u32)args[4], count * 4) : NULL;
    if (p) wgpuRenderPassEncoderSetBindGroup(
        p, a1, (WGPUBindGroup)gpu_get(a2), count, offsets);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetVertexBuffer")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderSetVertexBuffer(
        p, a1, (WGPUBuffer)gpu_get(a2), args[3], args[4]);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetIndexBuffer")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderSetIndexBuffer(
        p, (WGPUBuffer)gpu_get(a1), (WGPUIndexFormat)a2, args[3], args[4]);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetViewport")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    /* f32 arguments arrive as their bit patterns in the u64 array. */
    f32 v[6];
    for (int i = 0; i < 6; ++i) memcpy(&v[i], &args[i + 1], 4);
    if (p) wgpuRenderPassEncoderSetViewport(p, v[0], v[1], v[2], v[3], v[4],
                                            v[5]);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetScissorRect")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderSetScissorRect(p, a1, a2, (u32)args[3],
                                              (u32)args[4]);
    /* UI rect tap: record for the frame's uis[] publication. */
    weblox_game_tap_observe_ui_rect((unsigned)a1, (unsigned)a2,
                                    (unsigned)args[3], (unsigned)args[4]);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderSetStencilReference")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderSetStencilReference(p, a1);
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderPushDebugGroup")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderPushDebugGroup(p, GPU_LABEL(g_label(a1)));
    return 0;
  }
  if (!strcmp(n, "RenderPassEncoderPopDebugGroup")) {
    WGPURenderPassEncoder p = (WGPURenderPassEncoder)gpu_get(a0);
    if (p) wgpuRenderPassEncoderPopDebugGroup(p);
    return 0;
  }
  if (!strcmp(n, "ComputePassEncoderDispatchWorkgroups")) {
    WGPUComputePassEncoder p = (WGPUComputePassEncoder)gpu_get(a0);
    if (p) wgpuComputePassEncoderDispatchWorkgroups(p, a1, a2, (u32)args[3]);
    return 0;
  }
  if (!strcmp(n, "ComputePassEncoderEnd")) {
    WGPUComputePassEncoder p = (WGPUComputePassEncoder)gpu_get(a0);
    if (p) wgpuComputePassEncoderEnd(p);
    return 0;
  }
  if (!strcmp(n, "ComputePassEncoderSetPipeline")) {
    WGPUComputePassEncoder p = (WGPUComputePassEncoder)gpu_get(a0);
    if (p) wgpuComputePassEncoderSetPipeline(
        p, (WGPUComputePipeline)gpu_get(a1));
    return 0;
  }
  if (!strcmp(n, "ComputePassEncoderPushDebugGroup")) {
    WGPUComputePassEncoder p = (WGPUComputePassEncoder)gpu_get(a0);
    if (p) wgpuComputePassEncoderPushDebugGroup(p, GPU_LABEL(g_label(a1)));
    return 0;
  }
  if (!strcmp(n, "ComputePassEncoderPopDebugGroup")) {
    WGPUComputePassEncoder p = (WGPUComputePassEncoder)gpu_get(a0);
    if (p) wgpuComputePassEncoderPopDebugGroup(p);
    return 0;
  }
  if (!strcmp(n, "ComputePassEncoderSetBindGroup")) {
    WGPUComputePassEncoder p = (WGPUComputePassEncoder)gpu_get(a0);
    u32 count = (u32)args[3];
    const u32* offsets =
        count ? (const u32*)guest_ptr((u32)args[4], count * 4) : NULL;
    if (p) wgpuComputePassEncoderSetBindGroup(
        p, a1, (WGPUBindGroup)gpu_get(a2), count, offsets);
    return 0;
  }
  if (!strcmp(n, "Delete")) {
    /* The engine's refcount for this wrapper reached zero.  In the page the
     * JS object is then reclaimed by GC, which frees the GPU object; here the
     * entry's typed Dawn release does that.  Dawn keeps anything still in
     * use (a view inside a bind group, a buffer in a pending submit) alive
     * through its own references. */
    gpu_obj e;
    if (gpu_take_entry(a0, &e)) {
      if (e.kind == GPU_KIND_BUFFER) gpu_unmap_guest_copies(a0);
      if (e.kind == GPU_KIND_VIEW) gpu_view_forget((WGPUTextureView)e.object);
      if (e.release) {
        e.release(e.object);
        ++g_obj_released;
      } else {
        ++g_obj_leaked;
      }
    }
    return 0;
  }
  if (!strcmp(n, "BufferUnmap")) {
    WGPUBuffer b = (WGPUBuffer)gpu_get(a0);
    if (b) {
      gpu_unmap_guest_copies(a0);
      wgpuBufferUnmap(b);
    }
    return 0;
  }
  if (!strcmp(n, "BufferMapAsync")) {
#if defined(WGPU_STRLEN)
    WGPUBuffer b = (WGPUBuffer)gpu_get(a0);
    if (!b) {
      if (weblox_current_instance())
        w2c_WebClient_emwgpuOnMapAsyncCompleted(
            weblox_current_instance(), (f64)args[1], (u32)WGPUMapAsyncStatus_Error, 0);
      return 0;
    }
    g_map_done = 0;
    g_map_status = (int)WGPUMapAsyncStatus_Error;
    WGPUBufferMapCallbackInfo cb;
    memset(&cb, 0, sizeof cb);
    cb.mode = WGPUCallbackMode_AllowProcessEvents;
    cb.callback = on_buffer_map;
    size_t map_size = (a4 == 0xFFFFFFFFu) ? WGPU_WHOLE_MAP_SIZE : (size_t)a4;
    wgpuBufferMapAsync(b, (WGPUMapMode)args[2], (size_t)a3, map_size, cb);
    uint64_t start = gpu_ticks_ms();
    while (!g_map_done && gpu_ticks_ms() - start < 5000u) {
      wgpuInstanceProcessEvents(g_instance);
      gpu_wait_yield();
    }
    u32 status = g_map_done ? (u32)g_map_status
                            : (u32)WGPUMapAsyncStatus_Error;
    if (weblox_current_instance())
      w2c_WebClient_emwgpuOnMapAsyncCompleted(weblox_current_instance(), (f64)args[1],
                                              status, 0);
    return 0;
#else
    gpu_log_once("BufferMapAsync (old callback API)");
    return 0;
#endif
  }
  if (!strcmp(n, "BufferGetConstMappedRange")) {
    return gpu_get_const_mapped_range(a0, a1, a2);
  }
  if (!strcmp(n, "ShaderModuleGetCompilationInfo")) {
    /* emwgpuShaderModuleGetCompilationInfo(module, u64 futureId, resultPtr);
     * WebClient.js `Dc` fills count at +4 / array at +8 and then calls
     * `emwgpuOnCompilationInfoCompleted(futureId, 1, resultPtr)`.  The engine
     * waits on that future, so a silent return stalls the render job. */
    if (a2) {
      unsigned char* p = guest_ptr(a2, 12);
      if (p) {
        u32 zero = 0;
        memcpy(p + 4, &zero, 4);
        memcpy(p + 8, &zero, 4);
      }
    }
    if (weblox_current_instance())
      w2c_WebClient_emwgpuOnCompilationInfoCompleted(
          weblox_current_instance(), (f64)(u64)args[1], 1, a2);
    return 0;
  }
  if (!strcmp(n, "GetPreferredFormat")) return 27; /* bgra8unorm */
#else
  (void)args; (void)argc;
#endif
  gpu_log_once(name);
  return 0;
}

/* One-shot frame probe: copy the presented engine texture into a host buffer
 * and count non-black pixels.  This is the only way to verify a frame on a
 * display where X11 screen capture is unavailable. */
static void gpu_probe_texture_tagged(WGPUTexture tex, const char* tag) {
  if (!getenv("WEBLOX_GPU_READBACK")) return;
  if (g_presents < 1 || g_presents > 40) return;
  if (!tex || !g_device || !g_queue) return;
  /* A surface texture is configured CopyDst|RenderAttachment: copying *from*
   * it is a validation error, so only probe textures that allow CopySrc. */
  if (!(wgpuTextureGetUsage(tex) & WGPUTextureUsage_CopySrc)) {
    fprintf(stderr, "[gpu] readback %s skipped: no CopySrc usage\n", tag);
    return;
  }
  u32 w = wgpuTextureGetWidth(tex), h = wgpuTextureGetHeight(tex);
  if (!w || !h) return;
  u64 width_bytes = (u64)w * 4u;
  u64 pitch = (width_bytes + 255u) & ~(u64)255u; /* Dawn: 256-byte rows */
  u64 size = pitch * h;
  if (size > (u64)64 * 1024 * 1024) {
    fprintf(stderr, "[gpu] readback skipped: %ux%u too large\n", w, h);
    return;
  }
  WGPUBufferDescriptor bd;
  memset(&bd, 0, sizeof bd);
  bd.size = size;
  bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead;
  WGPUBuffer b = wgpuDeviceCreateBuffer(g_device, &bd);
  WGPUCommandEncoder e = wgpuDeviceCreateCommandEncoder(g_device, NULL);
  if (!b || !e) { if (b) wgpuBufferRelease(b); if (e) wgpuCommandEncoderRelease(e); return; }
  WGPUTexelCopyTextureInfo from;
  memset(&from, 0, sizeof from);
  from.texture = tex;
  from.aspect = WGPUTextureAspect_All;
  WGPUTexelCopyBufferInfo to;
  memset(&to, 0, sizeof to);
  to.buffer = b;
  to.layout.bytesPerRow = (u32)pitch;
  to.layout.rowsPerImage = h;
  WGPUExtent3D ext;
  memset(&ext, 0, sizeof ext);
  ext.width = w; ext.height = h; ext.depthOrArrayLayers = 1;
  wgpuCommandEncoderCopyTextureToBuffer(e, &from, &to, &ext);
  WGPUCommandBuffer cb = wgpuCommandEncoderFinish(e, NULL);
  if (cb) wgpuQueueSubmit(g_queue, 1, &cb);
  g_map_done = 0;
  g_map_status = (int)WGPUMapAsyncStatus_Error;
  WGPUBufferMapCallbackInfo info;
  memset(&info, 0, sizeof info);
  info.mode = WGPUCallbackMode_AllowProcessEvents;
  info.callback = on_buffer_map;
  wgpuBufferMapAsync(b, WGPUMapMode_Read, 0, size, info);
  uint64_t start = gpu_ticks_ms();
  while (!g_map_done && gpu_ticks_ms() - start < 5000u) {
    wgpuInstanceProcessEvents(g_instance);
    gpu_wait_yield();
  }
  if (g_map_done && g_map_status == (int)WGPUMapAsyncStatus_Success &&
      wgpuBufferGetConstMappedRange(b, 0, size)) {
    const unsigned char* p = wgpuBufferGetConstMappedRange(b, 0, size);
    u64 nonblack = 0;
    for (u32 y = 0; y < h; ++y) {
      const unsigned char* rowp = p + (u64)y * pitch;
      for (u32 x = 0; x < w; ++x)
        if (rowp[x * 4] || rowp[x * 4 + 1] || rowp[x * 4 + 2]) ++nonblack;
    }
    fprintf(stderr, "[gpu] readback %s %ux%u nonblack=%llu/%llu\n", tag, w, h,
            (unsigned long long)nonblack, (unsigned long long)w * h);
    wgpuBufferUnmap(b);
  } else {
    fprintf(stderr, "[gpu] readback %s failed status=%d\n", tag, g_map_status);
    wgpuBufferUnmap(b);
  }
  if (cb) wgpuCommandBufferRelease(cb);
  wgpuCommandEncoderRelease(e);
  wgpuBufferRelease(b);
}

static void gpu_probe_texture(WGPUTexture tex) {
  gpu_probe_texture_tagged(tex, "src");
}

/* presentBrowserFrame(device, texture, commandBuffer): the engine has already
 * recorded a copy into `texture`; the browser copies that texture to the canvas
 * swap-chain image.  Here the canvas is the Dawn surface. */
/* WEBLOX_PRESENT_CLEAR=1: paint the acquired swapchain image a solid colour
 * and present it, skipping the engine frame.  This separates "the surface
 * presents what we write" from "the engine texture has the frame". */
static void gpu_present_clear(WGPUTexture tex) {
  WGPUTextureView view = wgpuTextureCreateView(tex, NULL);
  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, NULL);
  if (!view || !enc) {
    if (view) wgpuTextureViewRelease(view);
    if (enc) wgpuCommandEncoderRelease(enc);
    return;
  }
  WGPURenderPassColorAttachment ca;
  memset(&ca, 0, sizeof ca);
  ca.view = view;
  ca.depthSlice = 0xFFFFFFFFu; /* WGPU_DEPTH_SLICE_UNDEFINED for a 2D view */
  ca.loadOp = WGPULoadOp_Clear;
  ca.storeOp = WGPUStoreOp_Store;
  ca.clearValue.r = 0.1;
  ca.clearValue.g = 0.6;
  ca.clearValue.b = 0.2;
  ca.clearValue.a = 1.0;
  WGPURenderPassDescriptor d;
  memset(&d, 0, sizeof d);
  d.colorAttachmentCount = 1;
  d.colorAttachments = &ca;
  WGPURenderPassEncoder pass = wgpuCommandEncoderBeginRenderPass(enc, &d);
  if (pass) {
    wgpuRenderPassEncoderEnd(pass);
    wgpuRenderPassEncoderRelease(pass);
  }
  WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
  if (cb) {
    wgpuQueueSubmit(g_queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
  }
  wgpuCommandEncoderRelease(enc);
  wgpuTextureViewRelease(view);
}

void webgpu_present(u32 device, u32 texture, u32 command_buffer) {
  /* Full-headless: skip the acquire / submit / present entirely.
   * The engine's frame counter still ticks via g_presents so the health
   * line and FPS telemetry look normal. */
  if (weblox_full_headless()) {
    (void)device; (void)texture; (void)command_buffer;
    ++g_presents;
    return;
  }
  if (g_present_clear_cached < 0)
    g_present_clear_cached = getenv("WEBLOX_PRESENT_CLEAR") != NULL;
#if defined(WEBLOX_HAVE_DAWN) && defined(WEBLOX_HAVE_DAWN_SURFACE)
  (void)device;
  if (!g_surface) return;
  if (g_surface_gone) {
    /* the window is off screen (Android, app in the background): still run
     * the engine's work so the game keeps going, show nothing */
    WGPUCommandBuffer cmd = (WGPUCommandBuffer)gpu_get(command_buffer);
    if (cmd && g_queue) wgpuQueueSubmit(g_queue, 1, &cmd);
    return;
  }
  if (cover_active()) {
    /* the loading cover is on screen: the engine's frame is drawn (its work
     * still runs) but not shown; it counts as a frame for the health line */
    WGPUCommandBuffer cmd = (WGPUCommandBuffer)gpu_get(command_buffer);
    if (cmd && g_queue) wgpuQueueSubmit(g_queue, 1, &cmd);
    ++g_presents;
    cover_engine_frame();
    return;
  }
  WGPUSurfaceTexture st;
  memset(&st, 0, sizeof st);
#if defined(WEBLOX_HAVE_SDL3)
  const u64 acquire_start = SDL_GetTicksNS();
#endif
  wgpuSurfaceGetCurrentTexture((WGPUSurface)g_surface, &st);
#if defined(WEBLOX_HAVE_SDL3)
  const u64 acquire_ns = SDL_GetTicksNS() - acquire_start;
  if (wc_stall_log() && acquire_ns > 250000000ull)
    fprintf(stderr, "[stall] surface acquire %.0f ms status=%d\n",
            (double)acquire_ns / 1000000.0, (int)st.status);
#endif
#if defined(WGPU_STRLEN)
  if (st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
      st.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
    static int logged = 0;
    if (!logged) {
      logged = 1;
      fprintf(stderr, "[gpu] surface acquire failed status=%d\n", st.status);
    }
    if (++g_drop_status % 100 == 0 && wc_present_drop_log())
      fprintf(stderr, "[gpu] present drops: status=%llu handle=%llu encoder=%llu\n",
              (unsigned long long)g_drop_status,
              (unsigned long long)g_drop_handle,
              (unsigned long long)g_drop_no_encoder);
    return;
  }
#else
  if (st.status != WGPUSurfaceGetCurrentTextureStatus_Success) return;
#endif
  if (g_present_clear_cached) {
    gpu_present_clear(st.texture);
    wgpuSurfacePresent((WGPUSurface)g_surface);
    ++g_presents;
    wgpuTextureRelease(st.texture);
    return;
  }
  WGPUTexture src = (WGPUTexture)gpu_get(texture);
  WGPUCommandBuffer cmd = (WGPUCommandBuffer)gpu_get(command_buffer);
  if (!src || !cmd || !g_queue) {
    if (++g_drop_handle % 100 == 0 && wc_present_drop_log())
      fprintf(stderr, "[gpu] present drops: status=%llu handle=%llu encoder=%llu\n",
              (unsigned long long)g_drop_status,
              (unsigned long long)g_drop_handle,
              (unsigned long long)g_drop_no_encoder);
    return;
  }
  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, NULL);
  if (!enc) {
    if (++g_drop_no_encoder % 100 == 0 && wc_present_drop_log())
      fprintf(stderr, "[gpu] present drops: status=%llu handle=%llu encoder=%llu\n",
              (unsigned long long)g_drop_status,
              (unsigned long long)g_drop_handle,
              (unsigned long long)g_drop_no_encoder);
    return;
  }
  WGPUExtent3D extent;
  memset(&extent, 0, sizeof extent);
  u32 src_w = wgpuTextureGetWidth(src), src_h = wgpuTextureGetHeight(src);
  u32 dst_w = wgpuTextureGetWidth(st.texture);
  u32 dst_h = wgpuTextureGetHeight(st.texture);
  extent.width = src_w < dst_w ? src_w : dst_w;
  extent.height = src_h < dst_h ? src_h : dst_h;
  extent.depthOrArrayLayers = 1;
  static int present_logged = 0;
  if (!present_logged) {
    present_logged = 1;
    fprintf(stderr, "[gpu] present src=%ux%u surface=%ux%u\n", src_w, src_h,
            dst_w, dst_h);
  }
  if (gpu_trace()) {
    int ww = 0, wh = 0;
    weblox_window_pixel_size(&ww, &wh);
    fprintf(stderr, "[gpu] present src=%ux%u surface=%ux%u window=%dx%d\n",
            src_w, src_h, dst_w, dst_h, ww, wh);
  }
  WGPUTexelCopyTextureInfo from;
  memset(&from, 0, sizeof from);
  from.texture = src;
  from.aspect = WGPUTextureAspect_All;
  WGPUTexelCopyTextureInfo to;
  memset(&to, 0, sizeof to);
  to.texture = st.texture;
  to.aspect = WGPUTextureAspect_All;
  wgpuCommandEncoderCopyTextureToTexture(enc, &from, &to, &extent);
  WGPUCommandBuffer copy = wgpuCommandEncoderFinish(enc, NULL);
#if defined(WEBLOX_HAVE_SDL3)
  const u64 submit_start = SDL_GetTicksNS();
#endif
  wgpuQueueSubmit(g_queue, 1, &cmd);
  if (copy) wgpuQueueSubmit(g_queue, 1, &copy);
#if defined(WEBLOX_HAVE_SDL3)
  const u64 submit_ns = SDL_GetTicksNS() - submit_start;
#endif
  {
    static int desc_logged = 0;
    if (!desc_logged) {
      desc_logged = 1;
      fprintf(stderr,
              "[gpu] present src fmt=%d usage=%x samples=%u mips=%u\n",
              (int)wgpuTextureGetFormat(src), (unsigned)wgpuTextureGetUsage(src),
              wgpuTextureGetSampleCount(src), wgpuTextureGetMipLevelCount(src));
    }
  }
  gpu_probe_texture(src);
  gpu_probe_texture_tagged(st.texture, "surface");
#if defined(WEBLOX_HAVE_SDL3)
  const u64 present_start = SDL_GetTicksNS();
#endif
  wgpuSurfacePresent((WGPUSurface)g_surface);
#if defined(WEBLOX_HAVE_SDL3)
  const u64 present_ns = SDL_GetTicksNS() - present_start;
  if (wc_stall_log() &&
      (submit_ns > 250000000ull || present_ns > 250000000ull))
    fprintf(stderr, "[stall] gpu submit %.0f ms present %.0f ms\n",
            (double)submit_ns / 1000000.0,
            (double)present_ns / 1000000.0);
#endif
  ++g_presents;
  if (copy) wgpuCommandBufferRelease(copy);
  wgpuCommandEncoderRelease(enc);
  wgpuTextureRelease(st.texture);
#else
  (void)device; (void)texture; (void)command_buffer;
  gpu_log_once("presentBrowserFrame (WebGPU surface not compiled in)");
#endif
}

#if defined(WEBLOX_HAVE_DAWN) && defined(WEBLOX_HAVE_DAWN_SURFACE)
/* ------------------------------------------------------------------------- */
/* Loading cover (2026-12-09)                                                 */
/* ------------------------------------------------------------------------- */
/* With WEBLOX_COVER=1 a launcher (Rhyolite) draws its loading screen and the
 * client shows it in its own window until the game is playable: the launcher
 * renders frames into a shared memory section "Local\rhyoblox-cover-<pid>",
 * the client uploads the newest one and presents it, and the engine's frames
 * are drawn but not shown.  The client drops the cover itself once the page's
 * loading screen is gone and the engine is presenting smoothly (8+ frames in
 * the last second), at once on a failed join, 45 s after "in-game" at most,
 * and 180 s after start at most; or when the launcher clears `active`.
 * Section layout (u32 little-endian): 0 magic 'RCVR', 4 version 1,
 * 8 active, 12 width, 16 height, 20 stride, 24 seq (after each frame),
 * 28 done (set by the client when the cover has gone); pixels BGRA from 64. */
#define COVER_MAGIC 0x52564352u
#define COVER_PIXELS 64u
static int g_cover_state = -1;  /* -1 not decided, 0 off/finished, 1 waiting for the section, 2 showing */
static unsigned char* g_cover_map;
static u64 g_cover_since, g_cover_ingame, g_cover_last_present, g_cover_probe;
static u32 g_cover_seq = 0xFFFFFFFFu;
static WGPUTexture g_cover_tex;
static u32 g_cover_tw, g_cover_th;
static WGPUTextureFormat g_cover_tf;
static u64 g_engine_frames[16];
static unsigned g_engine_frame_i;
#if defined(_WIN32)
static void* g_cover_handle;
#endif

static u64 cover_now(void) {
#if defined(WEBLOX_HAVE_SDL3)
  return SDL_GetTicksNS();
#else
  return 0;
#endif
}
static u32 cover_u32(u32 off) { u32 v; memcpy(&v, g_cover_map + off, 4); return v; }

static void cover_finish(const char* why) {
  if (g_cover_state == 0) return;
  fprintf(stderr, "[cover] loading cover off: %s\n", why);
  if (g_cover_map) { u32 one = 1; memcpy(g_cover_map + 28, &one, 4); }
#if defined(_WIN32)
  if (g_cover_map) UnmapViewOfFile(g_cover_map);
  if (g_cover_handle) CloseHandle((HANDLE)g_cover_handle);
  g_cover_handle = NULL;
#endif
  g_cover_map = NULL;
  if (g_cover_tex) { wgpuTextureRelease(g_cover_tex); g_cover_tex = NULL; }
  g_cover_state = 0;
}

static int cover_active(void) { return g_cover_state == 2; }

static void cover_engine_frame(void) {
  g_engine_frames[g_engine_frame_i++ % 16] = cover_now();
}

/* the engine is presenting smoothly: 8 of the last frames inside one second */
static int cover_engine_smooth(u64 now) {
  int n = 0;
  for (int i = 0; i < 16; ++i)
    if (g_engine_frames[i] && now - g_engine_frames[i] < 1000000000ull) ++n;
  return n >= 8;
}

static void cover_open(void) {
#if defined(_WIN32)
  char name[64];
  snprintf(name, sizeof name, "Local\\rhyoblox-cover-%lu", (unsigned long)GetCurrentProcessId());
  HANDLE h = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, name);
  if (!h) return;
  unsigned char* map = (unsigned char*)MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0);
  if (!map) { CloseHandle(h); return; }
  g_cover_handle = h;
  g_cover_map = map;
  if (cover_u32(0) != COVER_MAGIC) { cover_finish("bad section"); return; }
  g_cover_state = 2;
  fprintf(stderr, "[cover] loading cover on (from the launcher)\n");
#endif
}

/* (re)configure the surface ourselves until the engine does */
static int cover_surface(void) {
  int w = 0, h = 0;
  weblox_window_pixel_size(&w, &h);
  if (w <= 0 || h <= 0) return 0;
  if (g_surface_engine) return 1;
  if (g_surface_format && (u32)w == g_surface_w && (u32)h == g_surface_h) return 1;
  WGPUSurfaceConfiguration c;
  memset(&c, 0, sizeof c);
  c.device = g_device;
  c.format = WGPUTextureFormat_BGRA8Unorm;
  c.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopyDst;
  c.width = (u32)w; c.height = (u32)h;
  c.presentMode = WGPUPresentMode_Mailbox;
  c.alphaMode = WGPUCompositeAlphaMode_Auto;
  wgpuSurfaceConfigure((WGPUSurface)g_surface, &c);
  g_surface_format = c.format; g_surface_w = c.width; g_surface_h = c.height;
  return 1;
}

void webgpu_cover_tick(void) {
  if (g_cover_state == 0) return;
  const u64 now = cover_now();
  if (g_cover_state < 0) {
    const char* e = getenv("WEBLOX_COVER");
    g_cover_state = (e && *e == '1') ? 1 : 0;
    g_cover_since = now;
    if (!g_cover_state) return;
  }
  if (g_cover_state == 1) { /* the launcher creates the section right after starting us */
    if (now - g_cover_probe < 100000000ull) return;
    g_cover_probe = now;
    cover_open();
    if (g_cover_state == 1 && now - g_cover_since > 10000000000ull) { g_cover_state = 0; fprintf(stderr, "[cover] no loading cover from the launcher\n"); }
    if (g_cover_state != 2) return;
  }
  /* when it ends */
  const char* st = weblox_status_state();
  if (!cover_u32(8)) { cover_finish("the launcher took it down"); return; }
  if (!strcmp(st, "join-failed") || !strcmp(st, "left") || !strcmp(st, "gpu-lost")) { cover_finish(st); return; }
  if (!strcmp(st, "in-game")) {
    if (!g_cover_ingame) g_cover_ingame = now;
    if (cover_engine_smooth(now)) { cover_finish("in game"); return; }
    if (now - g_cover_ingame > 45000000000ull) { cover_finish("in game (45 s)"); return; }
  }
  if (now - g_cover_since > 180000000000ull) { cover_finish("180 s"); return; }
  /* show the newest frame, about 30 times a second */
  if (now - g_cover_last_present < 33000000ull || !g_device || !g_queue || !g_surface) return;
  g_cover_last_present = now;
  if (!cover_surface()) return;
  u32 w = cover_u32(12), h = cover_u32(16), stride = cover_u32(20), seq = cover_u32(24);
  if (!w || !h || w > 7680 || h > 4320 || stride < w * 4) return;
  if (!g_cover_tex || g_cover_tw != w || g_cover_th != h || g_cover_tf != g_surface_format) {
    if (g_cover_tex) wgpuTextureRelease(g_cover_tex);
    WGPUTextureDescriptor td;
    memset(&td, 0, sizeof td);
    td.usage = WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    td.dimension = WGPUTextureDimension_2D;
    td.size.width = w; td.size.height = h; td.size.depthOrArrayLayers = 1;
    td.format = g_surface_format;
    td.mipLevelCount = 1; td.sampleCount = 1;
    g_cover_tex = wgpuDeviceCreateTexture(g_device, &td);
    g_cover_tw = w; g_cover_th = h; g_cover_tf = g_surface_format; g_cover_seq = 0xFFFFFFFFu;
    if (!g_cover_tex) return;
  }
  if (seq != g_cover_seq) {
    g_cover_seq = seq;
    const unsigned char* px = g_cover_map + COVER_PIXELS;
    unsigned char* tmp = NULL;
    if (g_surface_format == WGPUTextureFormat_RGBA8Unorm || g_surface_format == WGPUTextureFormat_RGBA8UnormSrgb) {
      tmp = (unsigned char*)malloc((size_t)stride * h); /* the launcher draws BGRA */
      if (!tmp) return;
      for (u32 i = 0; i < stride * h; i += 4) { tmp[i] = px[i + 2]; tmp[i + 1] = px[i + 1]; tmp[i + 2] = px[i]; tmp[i + 3] = px[i + 3]; }
      px = tmp;
    }
    WGPUTexelCopyTextureInfo dst;
    memset(&dst, 0, sizeof dst);
    dst.texture = g_cover_tex; dst.aspect = WGPUTextureAspect_All;
    WGPUTexelCopyBufferLayout layout;
    memset(&layout, 0, sizeof layout);
    layout.bytesPerRow = stride; layout.rowsPerImage = h;
    WGPUExtent3D ex = {w, h, 1};
    wgpuQueueWriteTexture(g_queue, &dst, px, (size_t)stride * h, &layout, &ex);
    free(tmp);
  }
  WGPUSurfaceTexture stex;
  memset(&stex, 0, sizeof stex);
  wgpuSurfaceGetCurrentTexture((WGPUSurface)g_surface, &stex);
#if defined(WGPU_STRLEN)
  if (stex.status != WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal &&
      stex.status != WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
#else
  if (stex.status != WGPUSurfaceGetCurrentTextureStatus_Success) {
#endif
    if (stex.texture) wgpuTextureRelease(stex.texture);
    g_surface_w = 0; /* configure again next time (size changed) */
    return;
  }
  u32 sw = wgpuTextureGetWidth(stex.texture), sh = wgpuTextureGetHeight(stex.texture);
  WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g_device, NULL);
  if (enc) {
    WGPUTexelCopyTextureInfo from, to;
    memset(&from, 0, sizeof from); memset(&to, 0, sizeof to);
    from.texture = g_cover_tex; from.aspect = WGPUTextureAspect_All;
    to.texture = stex.texture; to.aspect = WGPUTextureAspect_All;
    WGPUExtent3D ex = {w < sw ? w : sw, h < sh ? h : sh, 1};
    wgpuCommandEncoderCopyTextureToTexture(enc, &from, &to, &ex);
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
    if (cb) { wgpuQueueSubmit(g_queue, 1, &cb); wgpuCommandBufferRelease(cb); }
    wgpuCommandEncoderRelease(enc);
    wgpuSurfacePresent((WGPUSurface)g_surface);
  }
  wgpuTextureRelease(stex.texture);
}
#else
void webgpu_cover_tick(void) {}
#endif

void webgpu_shutdown(void) {
  if (wc_present_drop_log())
    fprintf(stderr, "[gpu] present drops total: status=%llu handle=%llu encoder=%llu presents=%llu\n",
            (unsigned long long)g_drop_status,
            (unsigned long long)g_drop_handle,
            (unsigned long long)g_drop_no_encoder,
            (unsigned long long)g_presents);
#if defined(WEBLOX_HAVE_DAWN)
  if (g_surface) { wgpuSurfaceRelease((WGPUSurface)g_surface); g_surface = NULL; }
  if (g_queue) { wgpuQueueRelease(g_queue); g_queue = NULL; }
  if (g_device) { wgpuDeviceRelease(g_device); g_device = NULL; }
  if (g_adapter) { wgpuAdapterRelease(g_adapter); g_adapter = NULL; }
  if (g_instance) { wgpuInstanceRelease(g_instance); g_instance = NULL; }
  fprintf(stderr,
          "[gpu] shaders=%llu pipelines=%llu command_buffers=%llu submits=%llu "
          "draws=%llu presents=%llu\n",
          (unsigned long long)g_shaders, (unsigned long long)g_pipelines,
          (unsigned long long)g_command_buffers, (unsigned long long)g_submits,
          (unsigned long long)g_draws, (unsigned long long)g_presents);
  memset(g_objs, 0, sizeof g_objs);
  g_obj_count = 0;
  g_obj_next = 1;
  g_preinit_device = 0;
#else
  gpu_log_once("webgpu_shutdown (no WebGPU library linked)");
#endif
  g_ready = 0;
}
