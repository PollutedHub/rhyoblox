cmake_minimum_required(VERSION 3.20)
# The host has no version of its own.  It is rebuilt whenever the engine pin
# moves, so the commit it was built from is its identity (WEBLOX_BUILD_COMMIT
# below).  `rhyoblox.pc` still needs a Version: field for packagers, and that is
# the numeric client version from deps/pins.env.
project(rhyoblox LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# Pins: the only source of truth for downloads.
# ---------------------------------------------------------------------------
set(PINS "${CMAKE_CURRENT_LIST_DIR}/deps/pins.env")
file(STRINGS "${PINS}" PIN_LINES)
foreach(line IN LISTS PIN_LINES)
  if(line MATCHES "^([A-Z0-9_]+)=(.*)$")
    set(PIN_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
  endif()
endforeach()
if(NOT PIN_WASM_VERSION)
  message(FATAL_ERROR "deps/pins.env has no WASM_VERSION")
endif()
if(NOT PIN_CLIENT_VERSION)
  message(FATAL_ERROR "deps/pins.env has no CLIENT_VERSION")
endif()
# Engine assets (generated C, static engine archives, Dawn) are published per
# client version by upstream Weblox and are NOT re-hosted by this fork; only the
# built rhyoblox host binary is released here.  Override
# WEBLOX_ASSET_REPO if you mirror the engine assets yourself.
# Android engine archives are built and published by this fork
# (build-engine.yml platforms=android-arm64); upstream has none.
if(ANDROID OR IOS)
  set(_weblox_asset_repo "PollutedHub/rhyoblox")
else()
  set(_weblox_asset_repo "kingdudely/Weblox")
endif()
set(WEBLOX_ASSET_REPO "${_weblox_asset_repo}"
    CACHE STRING "GitHub repo that hosts the per-client-version engine assets")
set(WEBLOX_RELEASE_BASE
  "https://github.com/${WEBLOX_ASSET_REPO}/releases/download/${PIN_WASM_VERSION}")

set(WEBLOX_ENGINE_MODE "prebuilt" CACHE STRING "prebuilt shared library or generated C source")
set_property(CACHE WEBLOX_ENGINE_MODE PROPERTY STRINGS prebuilt source)
# Selects both the generated-C opt level in source mode and the static engine
# archive in prebuilt mode.  `auto` keeps the old defaults: O0 for source (the
# validation gate), O3 for prebuilt (the shipped archive).
set(WEBLOX_ENGINE_OPT "auto" CACHE STRING "engine opt level: auto, O0, O1, O2 or O3")
set_property(CACHE WEBLOX_ENGINE_OPT PROPERTY STRINGS auto O0 O1 O2 O3)
if(WEBLOX_ENGINE_OPT STREQUAL "auto")
  if(WEBLOX_ENGINE_MODE STREQUAL "source")
    set(WEBLOX_ENGINE_OPT O0)
  else()
    set(WEBLOX_ENGINE_OPT O3)
  endif()
endif()
set(WEBLOX_STACK_DEPTH "4096" CACHE STRING "WABT wasm call-stack depth limit")

# Static is the supported shape: one artifact per platform, no export table and
# therefore no PE 65,535-symbol ceiling, no DLL search path to get wrong.
# `shared` keeps the legacy bundles usable while they are still published.
set(WEBLOX_ENGINE_LINKAGE "static" CACHE STRING "static archive or shared library")
set_property(CACHE WEBLOX_ENGINE_LINKAGE PROPERTY STRINGS static shared)

# The archive is pinned per opt level by name (`...-static-o3`, `...-static-o0`).
# Prebuilt static accepts only the levels that exist as pinned assets; source
# can compile any level.  See docs/ENGINE.md, "Comparing engine builds".
# Package identity.  One name per platform, shared by the install tree, the
# pkg-config file and meta.json; the engine assets use the same names.  The
# architecture comes from CMAKE_SYSTEM_PROCESSOR so a native arm64 or Intel-Mac
# runner produces its own bundle instead of being mislabelled as the default.
if(ANDROID)
  # Phones: the NDK toolchain (CMAKE_TOOLCHAIN_FILE, ANDROID_ABI=arm64-v8a).
  # The host is a shared library the app's activity loads, not an executable.
  if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "Android builds are arm64-v8a only (got ${ANDROID_ABI})")
  endif()
  set(WEBLOX_PLATFORM android-arm64)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
elseif(IOS)
  # iPhones (CMAKE_SYSTEM_NAME=iOS, arm64): the host is rhyoblox.framework,
  # which the iPhone app embeds and calls (rhyoblox_ios_run in main.c).
  set(WEBLOX_PLATFORM ios-arm64)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
elseif(WIN32)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)")
    set(WEBLOX_PLATFORM windows-arm64)
  else()
    set(WEBLOX_PLATFORM windows-x64)
  endif()
elseif(APPLE)
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)")
    set(WEBLOX_PLATFORM macos-arm64)
  else()
    set(WEBLOX_PLATFORM macos-x64)
  endif()
else()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)")
    set(WEBLOX_PLATFORM linux-arm64)
  else()
    set(WEBLOX_PLATFORM linux-x64)
  endif()
endif()

if(WEBLOX_ENGINE_LINKAGE STREQUAL "static")
  if(WIN32)
    set(ENGINE_ARCHIVE lib/webloxengine.lib)
  else()
    set(ENGINE_ARCHIVE lib/libwebloxengine.a)
  endif()
  # The pin family is per target, not per OS: an arm64 archive must never be
  # selected for an x64 host.  A new target has no pins until its first archive
  # is published, which is the failure below, not a silent fallback.
  if(WEBLOX_PLATFORM STREQUAL "linux-x64")
    set(_engine_pin LINUX)
  elseif(WEBLOX_PLATFORM STREQUAL "linux-arm64")
    set(_engine_pin LINUX_ARM64)
  elseif(WEBLOX_PLATFORM STREQUAL "macos-arm64")
    set(_engine_pin MACOS)
  elseif(WEBLOX_PLATFORM STREQUAL "macos-x64")
    set(_engine_pin MACOS_X64)
  elseif(WEBLOX_PLATFORM STREQUAL "windows-x64")
    set(_engine_pin WINDOWS)
  elseif(WEBLOX_PLATFORM STREQUAL "windows-arm64")
    set(_engine_pin WINDOWS_ARM64)
  elseif(WEBLOX_PLATFORM STREQUAL "android-arm64")
    set(_engine_pin ANDROID_ARM64)
  elseif(WEBLOX_PLATFORM STREQUAL "ios-arm64")
    set(_engine_pin IOS_ARM64)
  else()
    message(FATAL_ERROR "unknown WEBLOX_PLATFORM ${WEBLOX_PLATFORM}")
  endif()
  # Phones: WC_0.c (227 MB of generated C, twice the next TU) is compiled at
  # O1 and the rest at O3 (build-engine.yml wc0_opt=O1): at O3 for arm64 it
  # took the 16 GB GitHub runner down twice (runs 48283114939, 48293009733).
  # The asset then carries the "-wc0o1" suffix.
  # (iOS's published archive is full O3: run 48287181994 finished on the
  # Apple Silicon runner, so iOS has no suffix.)
  if(ANDROID)
    set(_variant_default "-wc0o1")
  else()
    set(_variant_default "")
  endif()
  set(WEBLOX_ENGINE_VARIANT "${_variant_default}" CACHE STRING
      "engine asset name suffix (build-engine.yml wc0_opt variant)")
  set(ENGINE_O0_SHA ${PIN_ENGINE_${_engine_pin}_STATIC_O0_SHA256})
  set(ENGINE_O1_SHA ${PIN_ENGINE_${_engine_pin}_STATIC_O1_SHA256})
  set(ENGINE_O2_SHA ${PIN_ENGINE_${_engine_pin}_STATIC_O2_SHA256})
  set(ENGINE_O3_SHA ${PIN_ENGINE_${_engine_pin}_STATIC_O3_SHA256})
  string(TOLOWER "${WEBLOX_ENGINE_OPT}" ENGINE_OPT_TAG)
  if(NOT ENGINE_OPT_TAG MATCHES "^(o0|o1|o2|o3)$")
    message(FATAL_ERROR
      "prebuilt static assets exist only at O0..O3 (got ${WEBLOX_ENGINE_OPT})")
  endif()
  # Highest published level first.  A missing archive falls to the next lower
  # level (O3 -> O2 -> O1 -> O0), never to an unpinned or incompatible bundle.
  if(ENGINE_OPT_TAG STREQUAL "o3")
    set(ENGINE_CANDIDATES O3 O2 O1 O0)
  elseif(ENGINE_OPT_TAG STREQUAL "o2")
    set(ENGINE_CANDIDATES O2 O1 O0)
  elseif(ENGINE_OPT_TAG STREQUAL "o1")
    set(ENGINE_CANDIDATES O1 O0)
  else()
    set(ENGINE_CANDIDATES O0)
  endif()
  set(BUNDLE_SHA "")
  foreach(candidate IN LISTS ENGINE_CANDIDATES)
    set(candidate_sha ${ENGINE_${candidate}_SHA})
    if(candidate_sha)
      string(TOLOWER "${candidate}" candidate_tag)
      if(NOT "${candidate_tag}" STREQUAL "${ENGINE_OPT_TAG}")
        message(WARNING
          "no ${ENGINE_OPT_TAG} engine archive is published for "
          "${WEBLOX_PLATFORM}; using ${candidate_tag}")
      endif()
      set(ENGINE_OPT_TAG ${candidate_tag})
      set(BUNDLE engine-${WEBLOX_PLATFORM}-static-${candidate_tag}${WEBLOX_ENGINE_VARIANT}.tar.zst)
      set(BUNDLE_SHA ${candidate_sha})
      break()
    endif()
  endforeach()
  if(NOT BUNDLE_SHA)
    message(FATAL_ERROR
      "no O0..O3 engine archive is pinned for ${WEBLOX_PLATFORM}")
  endif()
elseif(WEBLOX_ENGINE_LINKAGE STREQUAL "shared")
  if(WIN32)
    set(BUNDLE engine-windows-x64.tar.zst)
    set(BUNDLE_SHA ${PIN_ENGINE_WINDOWS_SHA256})
    set(ENGINE_SHARED engine-windows-x64.dll)
    set(ENGINE_IMPLIB engine-windows-x64.lib)
  elseif(APPLE)
    set(BUNDLE engine-macos-arm64.tar.zst)
    set(BUNDLE_SHA ${PIN_ENGINE_MACOS_SHA256})
    set(ENGINE_SHARED engine-macos-arm64.dylib)
  else()
    set(BUNDLE engine-linux-x64.tar.zst)
    set(BUNDLE_SHA ${PIN_ENGINE_LINUX_SHA256})
    set(ENGINE_SHARED engine-linux-x64.so)
  endif()
else()
  message(FATAL_ERROR "WEBLOX_ENGINE_LINKAGE must be static or shared")
endif()

# ---------------------------------------------------------------------------
# Engine payload.
# ---------------------------------------------------------------------------
include(cmake/FetchAsset.cmake)
include(cmake/Dependencies.cmake)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(WABT_DIR "${CMAKE_CURRENT_LIST_DIR}/deps/wabt")

# OPFS cache imports: implemented in opfs.c and must be excluded from stubs.
set(HTTP_SOURCES src/opfs.c)
set(IMPLEMENTED_FILE "${CMAKE_CURRENT_LIST_DIR}/tools/implemented.txt")
file(READ "${IMPLEMENTED_FILE}" IMPLEMENTED_TEXT0)
string(CONCAT OPFS_IMPORTS
  "0x5F_asyncjs_0x5Frbx_opfs_category_list\n"
  "0x5F_asyncjs_0x5Frbx_opfs_clear\n"
  "0x5F_asyncjs_0x5Frbx_opfs_delete_old_cache\n"
  "0x5F_asyncjs_0x5Frbx_opfs_contains\n"
  "0x5F_asyncjs_0x5Frbx_opfs_file_size\n"
  "0x5F_asyncjs_0x5Frbx_opfs_get\n"
  "0x5F_asyncjs_0x5Frbx_opfs_get_buffer\n"
  "0x5F_asyncjs_0x5Frbx_opfs_get_buffer_offset\n"
  "0x5F_asyncjs_0x5Frbx_opfs_get_offset\n"
  "0x5F_asyncjs_0x5Frbx_opfs_list\n"
  "0x5F_asyncjs_0x5Frbx_opfs_list_sized\n"
  "0x5F_asyncjs_0x5Frbx_opfs_open\n"
  "0x5F_asyncjs_0x5Frbx_opfs_remove\n"
  "0x5F_asyncjs_0x5Frbx_opfs_remove_batch\n"
  "0x5F_asyncjs_0x5Frbx_opfs_set\n"
  "rbx_opfs_close\n"
  "rbx_opfs_free\n"
  "rbx_opfs_install_helpers\n"
  "rbx_opfs_read_sync_if_cached\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/implemented-opfs.txt"
  "${IMPLEMENTED_TEXT0}${OPFS_IMPORTS}")
set(IMPLEMENTED_FILE "${CMAKE_CURRENT_BINARY_DIR}/implemented-opfs.txt")
if(CURL_FOUND)
  list(APPEND HTTP_SOURCES src/http.c src/fetch.c src/fs.c)
  file(READ "${IMPLEMENTED_FILE}" IMPLEMENTED_TEXT)
  string(CONCAT HTTP_IMPORTS
    "emscripten_start_fetch\n"
    "emscripten_fetch_free\n"
    "0x5Femscripten_fetch_get_response_headers_length\n"
    "0x5Femscripten_fetch_get_response_headers\n"
    "js_fetch_file\n"
    "0x5F_syscall_getegid32\n"
    "0x5F_syscall_geteuid32\n"
    "0x5F_syscall_getgid32\n"
    "0x5F_syscall_getuid32\n")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/implemented-host.txt"
    "${IMPLEMENTED_TEXT}${HTTP_IMPORTS}")
  set(IMPLEMENTED_FILE "${CMAKE_CURRENT_BINARY_DIR}/implemented-host.txt")

else()
  message(STATUS "libcurl not found; HTTP imports remain no-op stubs")
endif()

# yyjson is needed by both HTTP join patching and the VFS manifest parser.
set(YYJSON_DIR "${WEBLOX_ASSET_DIR}/yyjson")
if(NOT EXISTS "${YYJSON_DIR}/src/yyjson.c")
  set(yyjson_tar "${WEBLOX_ASSET_DIR}/yyjson.tar.gz")
  execute_process(COMMAND "${WEBLOX_CURL}" -fsSL --retry 5 --retry-all-errors
    -o "${yyjson_tar}"
    "https://github.com/ibireme/yyjson/archive/refs/tags/${PIN_YYJSON_VERSION}.tar.gz"
    RESULT_VARIABLE rc)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "yyjson download failed (rc=${rc})")
  endif()
  file(SHA256 "${yyjson_tar}" have_sha)
  if(NOT have_sha STREQUAL PIN_YYJSON_SHA256)
    message(FATAL_ERROR "yyjson hash mismatch: ${have_sha}")
  endif()
  file(MAKE_DIRECTORY "${YYJSON_DIR}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xzf "${yyjson_tar}"
    WORKING_DIRECTORY "${YYJSON_DIR}" RESULT_VARIABLE rc)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "yyjson extract failed (rc=${rc})")
  endif()
  file(GLOB yyjson_root "${YYJSON_DIR}/yyjson-*")
  if(yyjson_root)
    file(GLOB yyjson_children "${yyjson_root}/*")
    file(COPY ${yyjson_children} DESTINATION "${YYJSON_DIR}")
    file(REMOVE_RECURSE ${yyjson_root})
  endif()
endif()
# Compiled into `webloxhost` rather than into an archive of its own: the
# installed host archive has to be self-contained (docs/RELEASE.md).
set(YYJSON_SOURCE "${YYJSON_DIR}/src/yyjson.c")
set(YYJSON_INCLUDE "${YYJSON_DIR}/src")

# Fibers, atomics and workers need SDL3 and minicoro.
set(FIBER_SOURCES "")
if(SDL3_FOUND)
  list(APPEND FIBER_SOURCES
    src/fibers.c src/atomics.c src/thread.c src/futex.c
    src/mailbox.c src/deferred.c)
  file(READ "${IMPLEMENTED_FILE}" IMPLEMENTED_TEXT2)
  string(CONCAT FIBER_IMPORTS
    "0x5F_asyncjs_0x5Fcreate_suspended_fiber_js\n"
    "0x5F_asyncjs_0x5Ffiber_transfer_js\n"
    "fiber_destroy_js\n"
    "0x5F_asyncjs_0x5FrbxFutexWaitMainJspi\n"
    "0x5F_pthread_create_js\n"
    "0x5Femscripten_init_main_thread_js\n"
    "0x5Femscripten_thread_cleanup\n"
    "0x5Femscripten_thread_mailbox_await\n"
    "0x5Femscripten_notify_mailbox_postmessage\n"
    "emscripten_async_call\n"
    "emscripten_unwind_to_js_event_loop\n"
    "emscripten_exit_with_live_runtime\n"
    "schedule_main_loop\n")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/implemented-host2.txt"
    "${IMPLEMENTED_TEXT2}${FIBER_IMPORTS}")
  set(IMPLEMENTED_FILE "${CMAKE_CURRENT_BINARY_DIR}/implemented-host2.txt")
else()
  message(STATUS "SDL3 not found; fiber imports remain no-op stubs")
endif()

set(ENGINE_SRC "${CMAKE_BINARY_DIR}/engine")
file(MAKE_DIRECTORY "${ENGINE_SRC}")

if(WEBLOX_ENGINE_MODE STREQUAL "prebuilt")
  weblox_fetch_asset("${BUNDLE}" "${BUNDLE_SHA}" "${ENGINE_SRC}")
  # The archive carries the header it was built against.  Verify it against
  # WC_H_SHA256 before use, so an archive from another client generation can
  # never be paired with this pins file.  The separate WC.h asset is a fallback
  # for older bundles; the 0.749 Release does not publish one.
  if(EXISTS "${ENGINE_SRC}/include/WC.h")
    file(SHA256 "${ENGINE_SRC}/include/WC.h" ARCHIVE_WC_H_SHA)
    if(NOT "${ARCHIVE_WC_H_SHA}" STREQUAL "${PIN_WC_H_SHA256}")
      message(FATAL_ERROR
        "${BUNDLE} includes WC.h ${ARCHIVE_WC_H_SHA}, expected ${PIN_WC_H_SHA256}")
    endif()
    configure_file("${ENGINE_SRC}/include/WC.h" "${ENGINE_SRC}/WC.h" COPYONLY)
  endif()
  if(NOT EXISTS "${ENGINE_SRC}/WC.h")
    weblox_fetch_asset(WC.h "${PIN_WC_H_SHA256}" "${ENGINE_SRC}")
  endif()
  if(WEBLOX_ENGINE_LINKAGE STREQUAL "static")
    set(ENGINE_ARTIFACT "${ENGINE_ARCHIVE}")
  else()
    set(ENGINE_ARTIFACT "${ENGINE_SHARED}")
  endif()
  if(NOT EXISTS "${ENGINE_SRC}/${ENGINE_ARTIFACT}")
    message(FATAL_ERROR "engine bundle is missing ${ENGINE_ARTIFACT}")
  endif()
elseif(WEBLOX_ENGINE_MODE STREQUAL "source")
  weblox_fetch_asset(generated-c.tar.zst "${PIN_GENERATED_C_SHA256}" "${ENGINE_SRC}")
  file(GLOB GENERATED_C "${ENGINE_SRC}/WC_*.c")
  if(NOT GENERATED_C)
    message(FATAL_ERROR "generated-c.tar.zst contains no WC_*.c files")
  endif()
  # SIMDE supplies the wasm SIMD intrinsics used by the generated C.
  set(SIMDE_DIR "${WEBLOX_ASSET_DIR}/simde")
  if(NOT EXISTS "${SIMDE_DIR}/simde/wasm/simd128.h")
    set(simde_tar "${WEBLOX_ASSET_DIR}/simde.tar.gz")
    file(DOWNLOAD
      "https://github.com/simd-everywhere/simde/archive/refs/tags/v0.8.2.tar.gz"
      "${simde_tar}" EXPECTED_HASH SHA256=${PIN_SIMDE_SHA256}
      TLS_VERIFY ON TIMEOUT 600 STATUS status)
    list(GET status 0 code)
    if(NOT code EQUAL 0)
      message(FATAL_ERROR "SIMDE download failed: ${status}")
    endif()
    file(MAKE_DIRECTORY "${SIMDE_DIR}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xzf "${simde_tar}"
      WORKING_DIRECTORY "${SIMDE_DIR}" RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
      message(FATAL_ERROR "SIMDE extract failed (rc=${rc})")
    endif()
    file(GLOB simde_root "${SIMDE_DIR}/simde-*")
    if(simde_root)
      file(GLOB simde_children "${simde_root}/*")
      file(COPY ${simde_children} DESTINATION "${SIMDE_DIR}")
      file(REMOVE_RECURSE ${simde_root})
    endif()
  endif()
else()
  message(FATAL_ERROR "WEBLOX_ENGINE_MODE must be prebuilt or source")
endif()

# The old f807 WC-impl.h has no-op atomic wait/notify stubs; the overlay
# redirects them to src/atomics.c without touching the Release asset.  The new
# 1ef header declares wasm_rt_atomic_* and atomics.c implements them, so the
# overlay is a no-op for the new shape (it still provides --trap-trace).
if(WEBLOX_ENGINE_MODE STREQUAL "source")
  set(WC_IMPL "${ENGINE_SRC}/WC-impl.h")
  if(NOT EXISTS "${WC_IMPL}")
    message(FATAL_ERROR "generated-c bundle is missing WC-impl.h")
  endif()
  execute_process(
    COMMAND ${Python3_EXECUTABLE}
      "${CMAKE_CURRENT_LIST_DIR}/tools/make_overlay.py"
      "${WC_IMPL}" "${CMAKE_CURRENT_BINARY_DIR}/overlay"
    OUTPUT_VARIABLE ATOMIC_OVERLAY
    RESULT_VARIABLE rc
    ERROR_VARIABLE overlay_error)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "make_overlay.py failed: ${overlay_error}")
  endif()
  string(STRIP "${ATOMIC_OVERLAY}" ATOMIC_OVERLAY)
  message(STATUS "atomic overlay: ${ATOMIC_OVERLAY}")
endif()

if(NOT EXISTS "${ENGINE_SRC}/WC.h")
  message(FATAL_ERROR "engine is missing WC.h")
endif()

# ---------------------------------------------------------------------------
# Import stubs generated from WC.h.  No import indices anywhere.
# ---------------------------------------------------------------------------
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(STUBS "${CMAKE_CURRENT_BINARY_DIR}/stubs.c")
execute_process(
  COMMAND ${Python3_EXECUTABLE}
    "${CMAKE_CURRENT_LIST_DIR}/tools/gen_stubs.py"
    "${ENGINE_SRC}/WC.h"
    "${IMPLEMENTED_FILE}"
  OUTPUT_FILE "${STUBS}"
  RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "gen_stubs.py failed")
endif()
# The stubs are compiled twice on purpose.  The installed `webloxhost` archive
# must answer the engine's unresolved imports on its own (a consumer has no
# stubs.c), so a copy goes into the archive; the executable links this OBJECT
# library instead, because the engine's imports are only known after the host
# archive has been scanned and an OBJECT member is always present.
add_library(wc_stubs OBJECT "${STUBS}")
target_include_directories(wc_stubs PRIVATE "${ENGINE_SRC}" "${WABT_DIR}")

# ---------------------------------------------------------------------------
# WABT runtime: only needed where the engine library does not export it.
# ---------------------------------------------------------------------------
add_library(wc_runtime STATIC
  "${WABT_DIR}/wasm-rt-impl.c"
  "${WABT_DIR}/wasm-rt-mem-impl.c"
  "${WABT_DIR}/wasm-rt-exceptions-impl.c")
target_include_directories(wc_runtime PUBLIC "${WABT_DIR}")

if(WEBLOX_ENGINE_MODE STREQUAL "source")
  add_library(wc_generated STATIC ${GENERATED_C})
  target_include_directories(wc_generated PRIVATE
    "${ENGINE_SRC}" "${WABT_DIR}" "${SIMDE_DIR}")
  target_compile_definitions(wc_generated PRIVATE
    "WASM_RT_MAX_CALL_STACK_DEPTH=${WEBLOX_STACK_DEPTH}")
  target_compile_options(wc_generated PRIVATE
    -w "-${WEBLOX_ENGINE_OPT}" -ivfsoverlay "${ATOMIC_OVERLAY}")
endif()

# ---------------------------------------------------------------------------
# Host library and binary.
#
# Everything except `main.c` is `webloxhost`, so a consumer can link the host
# and the engine into its own binary.  The import stubs and yyjson are compiled
# in, not linked: a static archive carries its own objects, and both are needed
# by the archive itself, not only by this executable.
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

set(WEBLOX_HOST_SOURCES
  "${STUBS}"
  "${YYJSON_SOURCE}"
  src/mem.c src/imports.c src/asm_const.c src/time_js.c src/ua.c
  src/crash_report.c src/status.c src/game_tap.c src/full_headless.c
  src/misc_imports.c src/text_input.c src/websocket.c src/web_audio.c
  src/embind.c src/host_info.c src/prepare.c src/vfs.c
  ${HTTP_SOURCES} ${FIBER_SOURCES}
  src/window_sdl.c src/gl.c src/webgpu.c src/webgpu_imports.c
  src/webtransport.c)

# Diagnostics: keep the last 64 host imports in a ring and dump it from
# wasm_rt_trap (src/main.c) before the unwind.  Off by default; it is a
# debugging aid, not a shipping feature.
option(WEBLOX_IMPORT_TRACE
       "record the last 64 host imports for trap diagnostics" OFF)

add_library(webloxhost STATIC ${WEBLOX_HOST_SOURCES})

if(WEBLOX_IMPORT_TRACE)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_IMPORT_TRACE=1)
endif()

target_include_directories(webloxhost PUBLIC
  "${ENGINE_SRC}" "${WABT_DIR}" "${CMAKE_CURRENT_LIST_DIR}/src"
  "${CMAKE_CURRENT_LIST_DIR}/deps/minicoro" "${YYJSON_INCLUDE}")
# Dev builds find the committed asset list (data/meta.json) from any cwd,
# including ctest in the build directory.  Only used as a VFS fallback.
target_compile_definitions(webloxhost PRIVATE
  "WEBLOX_SOURCE_DIR=\"${CMAKE_CURRENT_LIST_DIR}\""
  "WEBLOX_ASSET_VERSION=\"${PIN_WASM_VERSION}\"")

if(ANDROID)
  # librhyoblox.so: SDL's Android activity loads it and calls SDL_main (main.c
  # includes SDL_main.h there).  16 KB page alignment for Android 15 phones.
  add_library(rhyoblox SHARED src/main.c)
  target_link_options(rhyoblox PRIVATE "-Wl,-z,max-page-size=16384")
  target_link_libraries(rhyoblox PRIVATE android log dl)
  if(SDL3_FOUND)
    target_link_libraries(rhyoblox PRIVATE ${WEBLOX_SDL3_LIB})
  endif()
elseif(IOS)
  add_library(rhyoblox SHARED src/main.c)
  set_target_properties(rhyoblox PROPERTIES
    FRAMEWORK TRUE
    MACOSX_FRAMEWORK_IDENTIFIER com.pollutedhub.rhyoblox
    MACOSX_FRAMEWORK_BUNDLE_VERSION 1
    MACOSX_FRAMEWORK_SHORT_VERSION_STRING 1.0
    INSTALL_NAME_DIR "@rpath"
    BUILD_WITH_INSTALL_NAME_DIR TRUE)
  # Dawn (static, C++) and SDL's UIKit/Metal code
  target_link_libraries(rhyoblox PRIVATE c++
    "-framework Foundation" "-framework CoreFoundation" "-framework UIKit" "-framework Metal"
    "-framework QuartzCore" "-framework IOSurface" "-framework CoreGraphics"
    "-framework Security")
  if(SDL3_FOUND)
    target_link_libraries(rhyoblox PRIVATE ${WEBLOX_SDL3_LIB})
  endif()
else()
  add_executable(rhyoblox src/main.c)
endif()
# Windows: embed the app icon.  Only when an RC compiler is available, so a
# toolchain without one still builds (just without the icon).
if(WIN32)
  include(CheckLanguage)
  check_language(RC)
  if(CMAKE_RC_COMPILER)
    enable_language(RC)
    target_sources(rhyoblox PRIVATE src/rhyoblox.rc)
    message(STATUS "rhyoblox icon: ${CMAKE_RC_COMPILER}")
  else()
    message(STATUS "rhyoblox icon: no RC compiler, exe has no icon")
  endif()
endif()
# weblox_build_info.h is generated into the build directory; it carries the
# build commit, the client version and the engine pin for `rhyoblox --version`.
target_include_directories(rhyoblox PRIVATE "${CMAKE_BINARY_DIR}")
if(IOS)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_IOS=1)
endif()
target_link_libraries(rhyoblox PRIVATE wc_stubs Threads::Threads)
# game_tap.c uses dlopen for the optional tap library; Windows uses LoadLibrary.
if(NOT WIN32 AND NOT ANDROID AND NOT IOS)
  target_link_libraries(webloxhost PRIVATE ${CMAKE_DL_LIBS})
  target_link_libraries(rhyoblox   PRIVATE ${CMAKE_DL_LIBS})
endif()
if(SDL3_FOUND)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_HAVE_SDL3=1)
  target_link_libraries(webloxhost PRIVATE ${WEBLOX_SDL3_LIB})
endif()
if(CURL_FOUND)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_USE_HTTP=1)
  target_link_libraries(webloxhost PRIVATE ${WEBLOX_CURL_LIB})
endif()

# Optional native backends.  The WEBLOX_HAVE_* defines are set in
# cmake/Dependencies.cmake only when a real library is actually linked.
if(WEBLOX_HAVE_DAWN)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_HAVE_DAWN=1)
  if(WEBLOX_HAVE_DAWN_SURFACE)
    target_compile_definitions(webloxhost PUBLIC WEBLOX_HAVE_DAWN_SURFACE=1)
  endif()
  target_include_directories(webloxhost PUBLIC "${WEBLOX_WEBGPU_HEADER}"
    "${WEBLOX_DAWN_INCLUDE_DIR}")
  target_link_libraries(webloxhost PRIVATE "${WEBLOX_WEBGPU_DAWN_LIB}")
  if(WIN32 AND WEBLOX_DAWN_RUNTIME_DLLS)
    foreach(_dawn_dll IN LISTS WEBLOX_DAWN_RUNTIME_DLLS)
      get_filename_component(_dawn_dll_name "${_dawn_dll}" NAME)
      add_custom_command(TARGET rhyoblox POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
          "${_dawn_dll}" "$<TARGET_FILE_DIR:rhyoblox>/${_dawn_dll_name}")
    endforeach()
  endif()
endif()
if(WEBLOX_HAVE_NGHTTP3)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_HAVE_NGHTTP3=1)
  target_include_directories(webloxhost PUBLIC ${WEBLOX_NGHTTP3_INCLUDE_DIRS})
  add_library(weblox_nghttp3 STATIC IMPORTED GLOBAL)
  set_target_properties(weblox_nghttp3 PROPERTIES
    IMPORTED_LOCATION "${WEBLOX_NGHTTP3_ARCHIVE}")
  target_link_libraries(webloxhost PRIVATE weblox_nghttp3)
endif()
if(WIN32 AND WEBLOX_HAVE_NGHTTP3)
  # Pinned builds are static; headers otherwise declare dllimport symbols.
  target_compile_definitions(webloxhost PUBLIC NGHTTP3_STATICLIB=1)
endif()
if(WIN32 AND WEBLOX_HAVE_NGTCP2)
  target_compile_definitions(webloxhost PUBLIC NGTCP2_STATICLIB=1)
endif()
if(WEBLOX_HAVE_NGTCP2)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_HAVE_NGTCP2=1)
  target_include_directories(webloxhost PUBLIC ${WEBLOX_NGTCP2_INCLUDE_DIRS})
  add_library(weblox_ngtcp2 STATIC IMPORTED GLOBAL)
  set_target_properties(weblox_ngtcp2 PROPERTIES
    IMPORTED_LOCATION "${WEBLOX_NGTCP2_ARCHIVE}")
  target_link_libraries(webloxhost PRIVATE weblox_ngtcp2)
endif()
if(WEBLOX_HAVE_NGTCP2_TLS)
  target_compile_definitions(webloxhost PUBLIC WEBLOX_HAVE_NGTCP2_TLS=1)
  add_library(weblox_ngtcp2_crypto STATIC IMPORTED GLOBAL)
  set_target_properties(weblox_ngtcp2_crypto PROPERTIES
    IMPORTED_LOCATION "${WEBLOX_NGTCP2_CRYPTO_ARCHIVE}")
  target_link_libraries(webloxhost PRIVATE weblox_ngtcp2_crypto OpenSSL::SSL OpenSSL::Crypto)
endif()
if(WIN32 AND WEBLOX_HAVE_NGTCP2)
  target_link_libraries(webloxhost PRIVATE ws2_32)
endif()

if(WEBLOX_ENGINE_MODE STREQUAL "source")
  target_compile_definitions(webloxhost PUBLIC WEBLOX_SOURCE_MODE=1)
  target_link_libraries(rhyoblox PRIVATE wc_generated wc_runtime)
elseif(WEBLOX_ENGINE_LINKAGE STREQUAL "static")
  # The archive carries the WABT runtime, so wc_runtime is deliberately not
  # linked here: the archive's rt-*.o would collide with it.
  #
  # Whole-archive is required rather than optional.  The host and the engine
  # call each other, and the engine reaches its own code through function
  # pointer tables that no undefined symbol points at; an ordinary archive
  # link would quietly drop those members and crash at the first indirect call.
  set(ENGINE_LIB "${ENGINE_SRC}/${ENGINE_ARCHIVE}")
  if(WIN32)
    target_link_options(rhyoblox PRIVATE "-Wl,/STACK:8388608")
    # Must go through -Wl,: as a bare /WHOLEARCHIVE: the clang driver treats
    # the whole string as an input file and fails to open it.
    target_link_options(rhyoblox PRIVATE "-Wl,/WHOLEARCHIVE:${ENGINE_LIB}")
  elseif(APPLE)
    target_link_libraries(rhyoblox PRIVATE -Wl,-force_load,"${ENGINE_LIB}")
    # The 1ef archive puts ~370 MB of arm64 code in one __TEXT, past the
    # +/-128 MB reach of b/bl, so the link needs thunks.  Apple's ld-prime
    # refuses instead ("fixup error (kind=arm64_b26)", host-smoke 46439081510).
    # ld64.lld inserts them, but only within the budget set by --slop_scale.
    # The budget is not padding (LLVM 23.1.6: it is only the reserve compared
    # against the next input section's end in TextOutputSection::finalize).
    # 100 and 32768 both failed with "createThunk: FIXME: thunk range
    # overrun" (runs 46448289779, 46474528579) because slop*12 B was 393 KB
    # at most, while one input section here is 27,242,984 B: when the section
    # end advances by that much, pending call-site windows are already behind
    # it.  The reserve therefore has to exceed the largest input section:
    # 4,000,000 thunks * 12 B = 48 MB.  Measured: links and passes the smoke
    # test (run 46476201055).  Re-check on LLVM upgrades: upstream is replacing
    # fixed slop with a multipass island/thunk planner.
    find_program(WEBLOX_LD64_LLD NAMES ld64.lld)
    if(WEBLOX_LD64_LLD)
      target_link_options(rhyoblox PRIVATE
        "-fuse-ld=${WEBLOX_LD64_LLD}" "-Wl,--slop_scale=4000000")
    else()
      message(WARNING
        "ld64.lld not found; falling back to -ld_classic. If the link fails "
        "with 'fixup error (kind=arm64_b26)', install lld.")
      target_link_options(rhyoblox PRIVATE "-Wl,-ld_classic")
    endif()
  else()
    target_link_libraries(rhyoblox PRIVATE
      "-Wl,--whole-archive" "${ENGINE_LIB}" "-Wl,--no-whole-archive")
  endif()
elseif(WIN32)
  target_link_options(rhyoblox PRIVATE "-Wl,/STACK:8388608")
  # Only a shared Windows engine needs name-based constant lookup (WC.h does not
  # declare __declspec(dllimport)); static and source builds link them directly.
  target_compile_definitions(webloxhost PUBLIC WEBLOX_ENGINE_DLL=1)
  add_library(weblox_engine_lib SHARED IMPORTED)
  set_target_properties(weblox_engine_lib PROPERTIES
    IMPORTED_LOCATION "${ENGINE_SRC}/${ENGINE_SHARED}"
    IMPORTED_IMPLIB "${ENGINE_SRC}/${ENGINE_IMPLIB}")
  target_link_libraries(rhyoblox PRIVATE weblox_engine_lib wc_runtime)
  add_custom_command(TARGET rhyoblox POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
      "${ENGINE_SRC}/${ENGINE_SHARED}" "$<TARGET_FILE_DIR:rhyoblox>/${ENGINE_SHARED}")
elseif(APPLE)
  # Apple's linker does not accept -l:filename.  The published dylib also has
  # an absolute install name, so rewrite a local copy to @rpath.
  set(ENGINE_RUNTIME "${CMAKE_CURRENT_BINARY_DIR}/${ENGINE_SHARED}")
  configure_file("${ENGINE_SRC}/${ENGINE_SHARED}" "${ENGINE_RUNTIME}" COPYONLY)
  find_program(INSTALL_NAME_TOOL install_name_tool REQUIRED)
  execute_process(
    COMMAND "${INSTALL_NAME_TOOL}" -id "@rpath/${ENGINE_SHARED}" "${ENGINE_RUNTIME}"
    RESULT_VARIABLE rc)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "install_name_tool failed")
  endif()
  target_link_libraries(rhyoblox PRIVATE "${ENGINE_RUNTIME}")
  set_target_properties(rhyoblox PROPERTIES BUILD_RPATH "@loader_path")
else()
  # No SONAME in the published .so: link by bare name so DT_NEEDED is a plain
  # filename resolved through the rpath, not a cwd-relative path.
  target_link_directories(rhyoblox PRIVATE "${ENGINE_SRC}")
  target_link_libraries(rhyoblox PRIVATE "-l:${ENGINE_SHARED}")
  set_target_properties(rhyoblox PROPERTIES BUILD_RPATH "$ORIGIN/engine")
endif()

# The host archive is scanned last, after the engine archive has been
# force-loaded.  That order is what makes the imports resolve in one pass: the
# engine's unresolved `w2c_env_*` symbols are known by the time the host archive
# is searched, so its import implementations and stubs are pulled by name, and
# host→engine references are already satisfied by objects in the link.
# `wc_stubs` above is still needed for this executable: the stubs copied into
# the archive are a consumer's copy, and an archive member is only pulled when
# something already refers to it.
target_link_libraries(rhyoblox PRIVATE webloxhost)

# libm has to follow the engine archive, not precede it: the generated C uses
# floorf/pow and the link is --as-needed, so a libm seen earlier is dropped
# before the object that needs it is scanned.
if(NOT WIN32)
  target_link_libraries(rhyoblox PRIVATE m)
endif()

# The installed binary carries Dawn as a shared library.  Look for it next to
# the executable (the runnable bundle layout) and in ../lib (the install
# prefix).  Windows searches the executable's directory first, so it needs no
# rpath entry.
if(APPLE)
  set_target_properties(rhyoblox PROPERTIES
    INSTALL_RPATH "@loader_path;@loader_path/../lib")
elseif(UNIX)
  set_target_properties(rhyoblox PROPERTIES
    INSTALL_RPATH "$ORIGIN;$ORIGIN/../lib")
endif()

# ---------------------------------------------------------------------------
# Install: the host package described in docs/RELEASE.md.
#
# `webloxhost` is the linkable archive; the engine is a separate package that
# installs `WC.h` and its archive into the same prefix.  `rhyoblox.pc` carries
# the whole link line because both archives are static and reference each
# other, and because the engine must be force-loaded rather than pulled on
# demand (docs/ENGINE.md, macOS linking).
# ---------------------------------------------------------------------------
include(GNUInstallDirs)

if(WEBLOX_ENGINE_MODE STREQUAL "source")
  set(WEBLOX_ENGINE_OPT_LABEL "${WEBLOX_ENGINE_OPT}")
elseif(WEBLOX_ENGINE_LINKAGE STREQUAL "static")
  set(WEBLOX_ENGINE_OPT_LABEL "${WEBLOX_ENGINE_OPT}")
else()
  # The legacy shared assets do not record an opt level.
  set(WEBLOX_ENGINE_OPT_LABEL "unknown")
endif()
if(NOT BUNDLE)
  set(BUNDLE generated-c.tar.zst)
endif()
if(NOT BUNDLE_SHA)
  set(BUNDLE_SHA "${PIN_GENERATED_C_SHA256}")
endif()

# Build stamp.  A host rebuild is a new engine pin, not a new host release, so
# the commit is what tells two binaries apart.  `dirty` records an uncommitted
# tree: such a binary must never be published.
find_package(Git QUIET)
set(WEBLOX_BUILD_COMMIT "unknown")
set(WEBLOX_BUILD_DIRTY 0)
if(GIT_FOUND)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_LIST_DIR}" rev-parse
      --short=12 HEAD
    OUTPUT_VARIABLE _weblox_commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE _weblox_commit_rc
    ERROR_QUIET)
  if(_weblox_commit_rc EQUAL 0 AND _weblox_commit)
    set(WEBLOX_BUILD_COMMIT "${_weblox_commit}")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_LIST_DIR}" status
        --porcelain --untracked-files=no
      OUTPUT_VARIABLE _weblox_status
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _weblox_status_rc
      ERROR_QUIET)
    if(_weblox_status_rc EQUAL 0 AND _weblox_status)
      set(WEBLOX_BUILD_DIRTY 1)
    endif()
  endif()
endif()

configure_file(cmake/build_info.h.in "${CMAKE_BINARY_DIR}/weblox_build_info.h"
  @ONLY)
configure_file(cmake/meta.json.in "${CMAKE_BINARY_DIR}/meta.json" @ONLY)

# Platform link line.  `${libdir}` is left for pkg-config to expand.
#
# The system list mirrors what this build actually linked: a backend that was
# skipped at configure time is not named, because naming it would print a link
# line that cannot work on a machine without it.
set(WEBLOX_PC_SYSTEM_LIBS "-lSDL3 -lcurl")
if(WEBLOX_HAVE_NGTCP2)
  string(APPEND WEBLOX_PC_SYSTEM_LIBS " -lngtcp2")
endif()
if(WEBLOX_HAVE_NGHTTP3)
  string(APPEND WEBLOX_PC_SYSTEM_LIBS " -lnghttp3")
endif()
if(WEBLOX_HAVE_NGTCP2_TLS)
  string(APPEND WEBLOX_PC_SYSTEM_LIBS " -lngtcp2_crypto_ossl -lssl -lcrypto")
endif()
# A Dawn-enabled host archive has unresolved wgpu* references, and this file is
# the only link line a consumer gets.  The matching library is installed next
# to the archive (libwebgpu_dawn.so/.dylib, webgpu_dawn.lib on Windows).
if(WEBLOX_HAVE_DAWN)
  string(APPEND WEBLOX_PC_SYSTEM_LIBS " -lwebgpu_dawn")
endif()
if(WIN32)
  set(WEBLOX_PC_WHOLE_ENGINE "-Wl,/WHOLEARCHIVE:\${libdir}/webloxengine.lib")
  set(WEBLOX_PC_WHOLE_HOST "-Wl,/WHOLEARCHIVE:\${libdir}/webloxhost.lib")
  string(APPEND WEBLOX_PC_SYSTEM_LIBS " -lws2_32")
elseif(APPLE)
  set(WEBLOX_PC_WHOLE_ENGINE "-Wl,-force_load,\${libdir}/libwebloxengine.a")
  set(WEBLOX_PC_WHOLE_HOST "-Wl,-force_load,\${libdir}/libwebloxhost.a")
  # ~370 MB of arm64 text is past +/-128 MB b/bl reach; see the engine block.
  string(APPEND WEBLOX_PC_SYSTEM_LIBS
    " -fuse-ld=ld64.lld -Wl,--slop_scale=4000000 -lpthread -lm")
else()
  set(WEBLOX_PC_WHOLE_ENGINE
    "-Wl,--whole-archive \${libdir}/libwebloxengine.a -Wl,--no-whole-archive")
  set(WEBLOX_PC_WHOLE_HOST
    "-Wl,--whole-archive \${libdir}/libwebloxhost.a -Wl,--no-whole-archive")
  string(APPEND WEBLOX_PC_SYSTEM_LIBS " -lpthread -lm -ldl")
endif()
configure_file(cmake/rhyoblox.pc.in "${CMAKE_BINARY_DIR}/rhyoblox.pc" @ONLY)

set(WEBLOX_PUBLIC_HEADERS
  src/abort_debug.h src/asm_const.h src/atomics.h src/deferred.h
  src/embind.h src/fibers.h src/fs.h src/gl.h src/guest.h src/host.h
  src/http.h src/prepare.h src/text_input.h src/vfs.h src/web_audio.h
  src/webgpu.h src/webtransport.h src/websocket.h src/window.h)

install(TARGETS webloxhost ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(TARGETS rhyoblox RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"     # Android: librhyoblox.so
  FRAMEWORK DESTINATION "${CMAKE_INSTALL_LIBDIR}")  # iOS: rhyoblox.framework

# The Dawn backend is not vendored into the static archives.  Install the
# library (and the Windows DLLs) so both the host package and the runnable
# bundle are complete; rhyoblox.pc names -lwebgpu_dawn above.
if(WEBLOX_HAVE_DAWN)
  if(WIN32)
    if(WEBLOX_DAWN_RUNTIME_DLLS)
      install(FILES ${WEBLOX_DAWN_RUNTIME_DLLS}
        DESTINATION "${CMAKE_INSTALL_BINDIR}")
    endif()
    if(WEBLOX_DAWN_LIBRARY AND EXISTS "${WEBLOX_DAWN_LIBRARY}")
      install(FILES "${WEBLOX_DAWN_LIBRARY}"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}")
    endif()
  elseif(WEBLOX_WEBGPU_DAWN_LIB AND EXISTS "${WEBLOX_WEBGPU_DAWN_LIB}")
    install(FILES "${WEBLOX_WEBGPU_DAWN_LIB}"
      DESTINATION "${CMAKE_INSTALL_LIBDIR}")
  endif()
endif()
install(FILES ${WEBLOX_PUBLIC_HEADERS}
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/rhyoblox")
# WC.h includes these two by name, so they install next to it, not next to the
# host headers.  wasm-rt-impl.h is included by deferred.h and fibers.h.
install(FILES "${WABT_DIR}/wasm-rt.h" "${WABT_DIR}/wasm-rt-exceptions.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES "${WABT_DIR}/wasm-rt-impl.h"
  DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/rhyoblox")
install(FILES "${CMAKE_BINARY_DIR}/meta.json"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/rhyoblox")
install(FILES "${CMAKE_BINARY_DIR}/rhyoblox.pc"
  DESTINATION "${CMAKE_INSTALL_LIBDIR}/pkgconfig")
# The asset list the host registers at boot.  The binary looks for
# `data/meta.json` relative to its working directory, so an installed host is
# also given one here for `WC_META`.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/data/meta.json"
  DESTINATION "${CMAKE_INSTALL_DATADIR}/rhyoblox/data")

enable_testing()
# --self-test instantiates the engine and checks the asset list, without a
# display or a GPU; a bare `rhyoblox` now runs the client until Ctrl+C.
add_test(NAME smoke COMMAND rhyoblox --self-test)

# First unit test: the bounds rules every guest access goes through.  It links
# the host archive because guest_ptr() reads g_mem through mem.c.
if(NOT ANDROID AND NOT IOS)
  add_executable(guest_bounds tests/guest_bounds.c)
  target_link_libraries(guest_bounds PRIVATE webloxhost)
  add_test(NAME guest_bounds COMMAND guest_bounds)
endif()

# Optional reference tap library (OFF by default). See tap/CMakeLists.txt.
if(NOT ANDROID AND NOT IOS)
  add_subdirectory(tap)
endif()
