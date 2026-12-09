# All native dependencies are pinned in deps/pins.env.  System packages are
# used when available; otherwise the pinned source is built by FetchContent.
# Nothing here depends on apt/brew/choco.

include(FetchContent)
find_program(WEBLOX_CURL curl REQUIRED)

# A shipped bundle must not inherit whatever SDL3/curl the build machine has:
# `bundle` presets set this OFF so the pinned sources are built in, and
# WEBLOX_SDL3_CONSOLE stays OFF so SDL3 has a real video backend.  CI's smoke
# test keeps both defaults (system packages when present, console SDL).
option(WEBLOX_USE_SYSTEM_DEPS
  "use system SDL3/curl when found; OFF builds the pinned sources" ON)
option(WEBLOX_SDL3_CONSOLE
  "build a console-only SDL3 when SDL3 comes from source" ON)
# FetchContent dependencies (curl, SDL3) must not inherit BUILD_SHARED_LIBS
# from the environment or a parent project: a bundle with a shared libcurl in
# the build tree records a DT_NEEDED that the install tree does not carry.
# Measured 2026-12-05: without this, curl 8.14.1 built libcurl_shared and the
# packaged binary failed to find libcurl.so.4.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# CMake's internal downloader is fragile on codeload.github.com; download and
# verify with our own helper, then give FetchContent a local SOURCE_DIR.
# `fatal` distinguishes required dependencies (curl, SDL3) from the optional
# backends below: a failed optional download must never break the smoke test.
function(weblox_fetch_source_impl name url sha out_var fatal)
  file(MAKE_DIRECTORY "${WEBLOX_ASSET_DIR}")
  set(tar "${WEBLOX_ASSET_DIR}/${name}.tar.gz")
  set(stamp "${WEBLOX_ASSET_DIR}/${name}.${sha}.stamp")
  if(NOT EXISTS "${stamp}")
    message(STATUS "fetch ${name}: ${url} -> ${tar}")
    execute_process(COMMAND "${WEBLOX_CURL}" -fsSL --retry 5 --retry-all-errors
      -o "${tar}" "${url}"
      RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
      file(REMOVE "${tar}")
      if(fatal)
        message(FATAL_ERROR "Download of ${name} failed (rc=${rc})")
      endif()
      message(STATUS "Download of ${name} failed (rc=${rc}); staying on no-op path")
      set(${out_var} "" PARENT_SCOPE)
      return()
    endif()
    file(SHA256 "${tar}" have_sha)
    if(NOT have_sha STREQUAL sha)
      file(REMOVE "${tar}")
      if(fatal)
        message(FATAL_ERROR "Hash mismatch for ${name}: ${have_sha}")
      endif()
      message(STATUS "Hash mismatch for ${name}: ${have_sha}; staying on no-op path")
      set(${out_var} "" PARENT_SCOPE)
      return()
    endif()
    file(WRITE "${stamp}" "ok\n")
  endif()

  set(dest "${WEBLOX_ASSET_DIR}/${name}-src")
  file(GLOB roots "${dest}/*")
  if(NOT roots)
    file(MAKE_DIRECTORY "${dest}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xzf "${tar}"
      WORKING_DIRECTORY "${dest}" RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
      if(fatal)
        message(FATAL_ERROR "Extract of ${name} failed (rc=${rc})")
      endif()
      message(STATUS "Extract of ${name} failed (rc=${rc}); staying on no-op path")
      set(${out_var} "" PARENT_SCOPE)
      return()
    endif()
  endif()
  file(GLOB roots "${dest}/*")
  if(NOT roots)
    if(fatal)
      message(FATAL_ERROR "No source directory for ${name} in ${dest}")
    endif()
    message(STATUS "No source directory for ${name} in ${dest}; staying on no-op path")
    set(${out_var} "" PARENT_SCOPE)
    return()
  endif()
  list(GET roots 0 root)
  set(${out_var} "${root}" PARENT_SCOPE)
endfunction()

function(weblox_source_dir name url sha out_var)
  weblox_fetch_source_impl("${name}" "${url}" "${sha}" _root TRUE)
  set(${out_var} "${_root}" PARENT_SCOPE)
endfunction()

# Same pattern as weblox_source_dir, but failures are reported and the caller
# falls back to the inert logging path instead of aborting the build.
function(weblox_optional_source_dir name url sha out_var)
  weblox_fetch_source_impl("${name}" "${url}" "${sha}" _root FALSE)
  set(${out_var} "${_root}" PARENT_SCOPE)
endfunction()

# Configure and build a pinned dependency out-of-tree.  Keeping the nested
# configure in its own binary directory means a missing toolchain or a failing
# subproject cannot poison the host build; we simply do not define the
# WEBLOX_HAVE_* macro when this returns an empty archive.  An optional sixth
# argument names the one target to build (default: all).
function(weblox_build_static_lib name source extra_args archive_names out_var)
  set(_result "")
  set(_target_args "")
  if(ARGN)
    list(GET ARGN 0 _only_target)
    set(_target_args --target "${_only_target}")
  endif()
  # A nested configure is its own project: an Android build has to hand it
  # the NDK toolchain, or zlib/nghttp3/ngtcp2 come out for the build machine.
  set(_cross_args "")
  if(ANDROID OR IOS)
    if(ANDROID)
      list(APPEND _cross_args
        "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
        "-DANDROID_ABI=${ANDROID_ABI}" "-DANDROID_PLATFORM=${ANDROID_PLATFORM}")
    else()
      list(APPEND _cross_args
        "-DCMAKE_SYSTEM_NAME=iOS" "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}"
        "-DCMAKE_OSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
    endif()
    list(APPEND _cross_args "-DCMAKE_POSITION_INDEPENDENT_CODE=ON")
    if(OPENSSL_INCLUDE_DIR)
      list(APPEND _cross_args
        "-DOPENSSL_INCLUDE_DIR=${OPENSSL_INCLUDE_DIR}"
        "-DOPENSSL_CRYPTO_LIBRARY=${OPENSSL_CRYPTO_LIBRARY}"
        "-DOPENSSL_SSL_LIBRARY=${OPENSSL_SSL_LIBRARY}"
        "-DOPENSSL_USE_STATIC_LIBS=ON")
    endif()
  endif()
  if(source)
    set(_build "${WEBLOX_ASSET_DIR}/${name}-build")
    execute_process(
      COMMAND "${CMAKE_COMMAND}" -S "${source}" -B "${_build}"
        -G "${CMAKE_GENERATOR}" -DCMAKE_BUILD_TYPE=Release
        -DBUILD_TESTING=OFF ${_cross_args} ${extra_args}
      RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
      message(STATUS "${name} configure failed (rc=${_rc}); staying on no-op path")
      message(STATUS "${_out}\n${_err}")
    else()
      execute_process(
        COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config Release --parallel 4
          ${_target_args}
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
      if(NOT _rc EQUAL 0)
        message(STATUS "${name} build failed (rc=${_rc}); staying on no-op path")
        message(STATUS "${_out}\n${_err}")
      else()
        foreach(_archive IN LISTS archive_names)
          foreach(_dir "${_build}" "${_build}/Release" "${_build}/lib"
                       "${_build}/lib/Release")
            if(EXISTS "${_dir}/${_archive}")
              set(_result "${_dir}/${_archive}")
              break()
            endif()
          endforeach()
          if(NOT _result)
            # ngtcp2's crypto archive lands in crypto/ossl/, for example.
            file(GLOB_RECURSE _nested "${_build}/*/${_archive}")
            if(_nested)
              list(GET _nested 0 _result)
            endif()
          endif()
          if(_result)
            break()
          endif()
        endforeach()
        if(NOT _result)
          message(STATUS "${name} built but no static archive found; staying on no-op path")
        endif()
      endif()
    endif()
  endif()
  set(${out_var} "${_result}" PARENT_SCOPE)
endfunction()

# ---------------------------------------------------------------------------
# libcurl (HTTP + URL API)
# ---------------------------------------------------------------------------
if(WEBLOX_USE_SYSTEM_DEPS)
  find_package(CURL QUIET)
endif()
if(CURL_FOUND)
  set(WEBLOX_CURL_LIB CURL::libcurl)
else()
  message(STATUS "libcurl not found; building pinned curl ${PIN_CURL_VERSION}")
  set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
  set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
  set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
  set(CURL_USE_ZSTD OFF CACHE BOOL "" FORCE)
  set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
  set(CURL_BROTLI OFF CACHE BOOL "" FORCE)
  set(CURL_DISABLE_LDAP ON CACHE BOOL "" FORCE)
  if(WIN32)
    set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
    set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
  elseif(APPLE)
    set(CURL_USE_SECTRANSP ON CACHE BOOL "" FORCE)
    set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
  elseif(ANDROID)
    # OpenSSL (the static build the Android workflow makes) and the system
    # CA store, an OpenSSL hashed directory; there is no bundle file.
    set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
    set(CURL_CA_PATH "/system/etc/security/cacerts" CACHE STRING "" FORCE)
    set(CURL_CA_BUNDLE "none" CACHE STRING "" FORCE)
    set(CURL_CA_FALLBACK OFF CACHE BOOL "" FORCE)
  endif()
  # zlib: required.  A curl without it fails every gzip-encoded response with
  # error 61, which is how contentdelivery.roblox.com serves asset bodies
  # (deps/pins.env, ZLIB_SHA256).  Built out-of-tree as a static archive and
  # handed to curl's find_package(ZLIB) through the cache, so curl cannot pick
  # up a shared zlib (a missing zlib1.dll would kill the exe at load).
  weblox_source_dir(zlib
    "https://github.com/madler/zlib/releases/download/v${PIN_ZLIB_VERSION}/zlib-${PIN_ZLIB_VERSION}.tar.gz"
    "${PIN_ZLIB_SHA256}" zlib_source)
  weblox_build_static_lib(zlib "${zlib_source}"
    "-DZLIB_BUILD_EXAMPLES=OFF;-DCMAKE_POSITION_INDEPENDENT_CODE=ON"
    "zlibstatic.lib;libz.a;libzlibstatic.a"
    WEBLOX_ZLIB_ARCHIVE
    zlibstatic)  # static only: the DLL target needs an RC compiler on Windows
  if(NOT WEBLOX_ZLIB_ARCHIVE)
    message(FATAL_ERROR "zlib ${PIN_ZLIB_VERSION} did not build; curl would "
      "fail every gzip response (curl error 61)")
  endif()
  # zlib.h is in the source tree, zconf.h is generated in the build tree;
  # FindZLIB wants both in one directory.
  set(_zlib_inc "${WEBLOX_ASSET_DIR}/zlib-include")
  file(MAKE_DIRECTORY "${_zlib_inc}")
  file(COPY "${zlib_source}/zlib.h" "${WEBLOX_ASSET_DIR}/zlib-build/zconf.h"
       DESTINATION "${_zlib_inc}")
  set(ZLIB_INCLUDE_DIR "${_zlib_inc}" CACHE PATH "pinned zlib headers" FORCE)
  set(ZLIB_LIBRARY "${WEBLOX_ZLIB_ARCHIVE}" CACHE FILEPATH "pinned static zlib" FORCE)
  set(ZLIB_LIBRARY_RELEASE "${WEBLOX_ZLIB_ARCHIVE}" CACHE FILEPATH "pinned static zlib" FORCE)
  set(CURL_ZLIB ON CACHE STRING "" FORCE)
  message(STATUS "zlib for curl: ${WEBLOX_ZLIB_ARCHIVE}")

  weblox_source_dir(curl
    "https://github.com/curl/curl/archive/refs/tags/curl-${PIN_CURL_VERSION}.tar.gz"
    "${PIN_CURL_SHA256}" curl_source)
  FetchContent_Declare(curl SOURCE_DIR "${curl_source}" DOWNLOAD_COMMAND "" UPDATE_COMMAND "")
  FetchContent_MakeAvailable(curl)
  if(TARGET CURL::libcurl)
    set(WEBLOX_CURL_LIB CURL::libcurl)
  else()
    set(WEBLOX_CURL_LIB libcurl)
  endif()
  set(CURL_FOUND TRUE)
endif()

# ---------------------------------------------------------------------------
# SDL3 (window, input, audio, threads, sync, timers)
# ---------------------------------------------------------------------------
if(WEBLOX_USE_SYSTEM_DEPS)
  find_package(SDL3 QUIET)
endif()
if(SDL3_FOUND)
  set(WEBLOX_SDL3_LIB SDL3::SDL3)
else()
  message(STATUS "SDL3 not found; building pinned SDL ${PIN_SDL3_VERSION}")
  if(ANDROID)
    # libSDL3.so: SDL's Java activity calls into it by JNI name
    # (Java_org_libsdl_app_*), which a static link would drop as unused.
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
  else()
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
  endif()
  # CI smoke runners lack X11/Wayland dev headers and do not open a window;
  # the bundle build installs those headers and sets WEBLOX_SDL3_CONSOLE=OFF.
  set(SDL_UNIX_CONSOLE_BUILD ${WEBLOX_SDL3_CONSOLE} CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
  weblox_source_dir(sdl3
    "https://github.com/libsdl-org/SDL/archive/refs/tags/release-${PIN_SDL3_VERSION}.tar.gz"
    "${PIN_SDL3_SHA256}" sdl3_source)
  FetchContent_Declare(sdl3 SOURCE_DIR "${sdl3_source}" DOWNLOAD_COMMAND "" UPDATE_COMMAND "")
  FetchContent_MakeAvailable(sdl3)
  if(ANDROID AND TARGET SDL3::SDL3-shared)
    set(WEBLOX_SDL3_LIB SDL3::SDL3-shared)
  elseif(TARGET SDL3::SDL3-static)
    set(WEBLOX_SDL3_LIB SDL3::SDL3-static)
  else()
    set(WEBLOX_SDL3_LIB SDL3::SDL3)
  endif()
  set(SDL3_FOUND TRUE)
endif()

# ---------------------------------------------------------------------------
# Dawn (WebGPU C API) - OPTIONAL, but prebuilt by default.
#
# Building Dawn from source is a Chromium-scale job: gclient sync, depot_tools
# and ~1,403 GN targets.  The same Dawn commit is published as the native-dawn
# prebuilt for every supported host, so CMake downloads that archive instead.
# An explicit include/library pair still wins; WEBLOX_DAWN_PREBUILT=OFF keeps
# the old no-op path.
# ---------------------------------------------------------------------------
set(WEBLOX_DAWN_SOURCE OFF CACHE BOOL "fetch the pinned Dawn source tree for its headers")
set(WEBLOX_DAWN_PREBUILT ON CACHE BOOL "fetch the pinned native-dawn prebuilt library")
set(WEBLOX_DAWN_PREBUILT_VERSION "${PIN_NATIVE_DAWN_VERSION}" CACHE STRING "native-dawn prebuilt version")
set(WEBLOX_DAWN_INCLUDE_DIR "" CACHE PATH "directory containing webgpu/webgpu.h")
set(WEBLOX_DAWN_LIBRARY "" CACHE FILEPATH "linkable Dawn webgpu_dawn library")
set(WEBLOX_DAWN_RUNTIME_DLLS "" CACHE STRING "Dawn DLLs to copy next to the host")

if(WEBLOX_DAWN_SOURCE AND NOT WEBLOX_DAWN_INCLUDE_DIR)
  weblox_optional_source_dir(dawn
    "https://github.com/google/Dawn/archive/${PIN_DAWN_VERSION}.tar.gz"
    "${PIN_DAWN_SHA256}" dawn_source)
  if(dawn_source AND EXISTS "${dawn_source}/include")
    set(WEBLOX_DAWN_INCLUDE_DIR "${dawn_source}/include")
  endif()
endif()

# iPhones: native-dawn has no iOS archive; build-dawn-ios.yml builds the same
# Dawn commit as one static library and publishes it on this fork.
if(IOS AND WEBLOX_DAWN_PREBUILT AND NOT WEBLOX_DAWN_INCLUDE_DIR AND NOT WEBLOX_DAWN_LIBRARY)
  set(_dawn_asset "dawn-ios-arm64.tar.gz")
  set(_dawn_url "https://github.com/PollutedHub/rhyoblox/releases/download/dawn-${PIN_DAWN_VERSION}/${_dawn_asset}")
  set(_dawn_dir "${WEBLOX_ASSET_DIR}/dawn-ios-arm64")
  message(STATUS "Dawn for iOS: ${_dawn_asset} (${PIN_DAWN_IOS_ARM64_SHA256})")
  weblox_fetch_tar("${_dawn_asset}" "${PIN_DAWN_IOS_ARM64_SHA256}" "${_dawn_url}" "${_dawn_dir}")
  file(READ "${_dawn_dir}/build.json" _dawn_build)
  string(JSON _dawn_build_dawn GET "${_dawn_build}" dawn)
  if(NOT _dawn_build_dawn STREQUAL PIN_DAWN_VERSION)
    message(FATAL_ERROR "${_dawn_asset} was built from Dawn ${_dawn_build_dawn}, expected ${PIN_DAWN_VERSION}")
  endif()
  set(WEBLOX_DAWN_INCLUDE_DIR "${_dawn_dir}/include")
  set(WEBLOX_DAWN_LIBRARY "${_dawn_dir}/lib/libwebgpu_dawn.a")
endif()

if(WEBLOX_DAWN_PREBUILT AND NOT WEBLOX_DAWN_INCLUDE_DIR AND NOT WEBLOX_DAWN_LIBRARY)
  if(ANDROID)
    set(_dawn_target android-arm64)
    set(_dawn_sha "${PIN_NATIVE_DAWN_ANDROID_ARM64_SHA256}")
  elseif(WIN32)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
      set(_dawn_target win32-arm64)
      set(_dawn_sha "${PIN_NATIVE_DAWN_WIN32_ARM64_SHA256}")
    else()
      set(_dawn_target win32-x64)
      set(_dawn_sha "${PIN_NATIVE_DAWN_WIN32_X64_SHA256}")
    endif()
  elseif(APPLE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
      set(_dawn_target darwin-arm64)
      set(_dawn_sha "${PIN_NATIVE_DAWN_DARWIN_ARM64_SHA256}")
    else()
      set(_dawn_target darwin-x64)
      set(_dawn_sha "${PIN_NATIVE_DAWN_DARWIN_X64_SHA256}")
    endif()
  else()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
      set(_dawn_target linux-arm64)
      set(_dawn_sha "${PIN_NATIVE_DAWN_LINUX_ARM64_SHA256}")
    else()
      set(_dawn_target linux-x64)
      set(_dawn_sha "${PIN_NATIVE_DAWN_LINUX_X64_SHA256}")
    endif()
  endif()
  set(_dawn_asset "native-dawn-v${WEBLOX_DAWN_PREBUILT_VERSION}-${_dawn_target}.tar.gz")
  set(_dawn_url "https://github.com/monteslu/native-dawn/releases/download/v${WEBLOX_DAWN_PREBUILT_VERSION}/${_dawn_asset}")
  set(_dawn_dir "${WEBLOX_ASSET_DIR}/native-dawn-${WEBLOX_DAWN_PREBUILT_VERSION}-${_dawn_target}")
  message(STATUS "Dawn prebuilt: ${_dawn_asset} (${_dawn_sha})")
  weblox_fetch_tar("${_dawn_asset}" "${_dawn_sha}" "${_dawn_url}" "${_dawn_dir}")
  file(READ "${_dawn_dir}/build.json" _dawn_build)
  string(JSON _dawn_build_version GET "${_dawn_build}" version)
  string(JSON _dawn_build_target GET "${_dawn_build}" target)
  string(JSON _dawn_build_dawn GET "${_dawn_build}" dawn)
  if(NOT _dawn_build_version STREQUAL WEBLOX_DAWN_PREBUILT_VERSION)
    message(FATAL_ERROR "${_dawn_asset} reports native-dawn ${_dawn_build_version}, expected ${WEBLOX_DAWN_PREBUILT_VERSION}")
  endif()
  if(NOT _dawn_build_target STREQUAL _dawn_target)
    message(FATAL_ERROR "${_dawn_asset} reports target ${_dawn_build_target}, expected ${_dawn_target}")
  endif()
  if(NOT _dawn_build_dawn STREQUAL PIN_DAWN_VERSION)
    message(FATAL_ERROR "${_dawn_asset} was built from Dawn ${_dawn_build_dawn}, expected ${PIN_DAWN_VERSION}")
  endif()
  set(WEBLOX_DAWN_INCLUDE_DIR "${_dawn_dir}/include")
  if(WIN32)
    set(WEBLOX_DAWN_LIBRARY "${_dawn_dir}/lib/webgpu_dawn.lib")
    file(GLOB WEBLOX_DAWN_RUNTIME_DLLS "${_dawn_dir}/bin/*.dll")
  elseif(APPLE)
    set(WEBLOX_DAWN_LIBRARY "${_dawn_dir}/lib/libwebgpu_dawn.dylib")
  else()
    set(WEBLOX_DAWN_LIBRARY "${_dawn_dir}/lib/libwebgpu_dawn.so")
  endif()
endif()

if(WEBLOX_DAWN_INCLUDE_DIR)
  # NO_CMAKE_FIND_ROOT_PATH: a cross toolchain (the Android NDK) re-roots
  # every search into its sysroot, where this downloaded tree is not.
  find_path(WEBLOX_WEBGPU_HEADER webgpu/webgpu.h
    PATHS "${WEBLOX_DAWN_INCLUDE_DIR}" NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH)
else()
  find_path(WEBLOX_WEBGPU_HEADER webgpu/webgpu.h)
endif()
if(WEBLOX_DAWN_LIBRARY AND EXISTS "${WEBLOX_DAWN_LIBRARY}" AND NOT IS_DIRECTORY "${WEBLOX_DAWN_LIBRARY}")
  # An explicit path is authoritative; a system library of the same name can
  # otherwise win find_library() and pair the wrong ABI with this header.
  set(WEBLOX_WEBGPU_DAWN_LIB "${WEBLOX_DAWN_LIBRARY}")
else()
  find_library(WEBLOX_WEBGPU_DAWN_LIB NAMES webgpu_dawn wgpu_native HINTS ${WEBLOX_DAWN_LIBRARY})
endif()
if(WEBLOX_WEBGPU_HEADER AND WEBLOX_WEBGPU_DAWN_LIB)
  set(WEBLOX_HAVE_DAWN TRUE)
  message(STATUS "Dawn backend: ${WEBLOX_WEBGPU_DAWN_LIB}")
else()
  set(WEBLOX_HAVE_DAWN FALSE)
  message(STATUS "Dawn backend unavailable; WebGPU imports remain no-op stubs")
endif()

# Surface descriptors are platform-specific; only compile them when the
# installed webgpu.h actually declares the native descriptor for this OS.
option(WEBLOX_DAWN_SURFACE "compile Dawn native-window surface support when the header provides it" ON)
set(WEBLOX_HAVE_DAWN_SURFACE FALSE)
if(WEBLOX_HAVE_DAWN AND WEBLOX_DAWN_SURFACE)
  include(CheckCSourceCompiles)
  set(CMAKE_REQUIRED_INCLUDES "${WEBLOX_WEBGPU_HEADER}")
  # Current webgpu.h renamed the platform source structs (SurfaceSourceXxx);
  # older Dawn/wgpu-native headers only have SurfaceDescriptorFromXxx.
  check_c_source_compiles("
    #include <webgpu/webgpu.h>
    int main(void) {
    #if defined(_WIN32)
      WGPUSurfaceSourceWindowsHWND s;
      s.chain.sType = WGPUSType_SurfaceSourceWindowsHWND;
    #elif defined(__ANDROID__)
      WGPUSurfaceSourceAndroidNativeWindow s;
      s.chain.sType = WGPUSType_SurfaceSourceAndroidNativeWindow;
    #elif defined(__APPLE__)
      WGPUSurfaceSourceMetalLayer s;
      s.chain.sType = WGPUSType_SurfaceSourceMetalLayer;
    #else
      WGPUSurfaceSourceXlibWindow s;
      s.chain.sType = WGPUSType_SurfaceSourceXlibWindow;
    #endif
      (void)s; return 0;
    }" WEBLOX_HAVE_DAWN_SURFACE_MODERN)
  if(NOT WEBLOX_HAVE_DAWN_SURFACE_MODERN)
    check_c_source_compiles("
      #include <webgpu/webgpu.h>
      int main(void) {
      #if defined(_WIN32)
        WGPUSurfaceDescriptorFromWindowsHWND s;
        s.chain.sType = WGPUSType_SurfaceDescriptorFromWindowsHWND;
      #elif defined(__APPLE__)
        WGPUSurfaceDescriptorFromMetalLayer s;
        s.chain.sType = WGPUSType_SurfaceDescriptorFromMetalLayer;
      #else
        WGPUSurfaceDescriptorFromXlibWindow s;
        s.chain.sType = WGPUSType_SurfaceDescriptorFromXlibWindow;
      #endif
        (void)s; return 0;
      }" WEBLOX_HAVE_DAWN_SURFACE)
  else()
    set(WEBLOX_HAVE_DAWN_SURFACE TRUE)
  endif()
  unset(CMAKE_REQUIRED_INCLUDES)
endif()
if(WEBLOX_HAVE_DAWN)
  message(STATUS "Dawn surface: ${WEBLOX_HAVE_DAWN_SURFACE}")
endif()

# ---------------------------------------------------------------------------
# nghttp3 (HTTP/3) - OPTIONAL.  Built once as a static library from the pinned
# tarball; no system package needed.
# ---------------------------------------------------------------------------
weblox_optional_source_dir(nghttp3
  "https://github.com/ngtcp2/nghttp3/archive/refs/tags/v${PIN_NGHTTP3_VERSION}.tar.gz"
  "${PIN_NGHTTP3_SHA256}" nghttp3_source)
# codeload tarballs omit git submodules.  Restore the pinned sfparse gitlink
# that nghttp3's CMake build needs, from its own hash-verified tarball.
weblox_optional_source_dir(sfparse
  "https://github.com/ngtcp2/sfparse/archive/${PIN_SFPARSE_VERSION}.tar.gz"
  "${PIN_SFPARSE_SHA256}" sfparse_source)
if(sfparse_source AND nghttp3_source AND
   NOT EXISTS "${nghttp3_source}/lib/sfparse/sfparse.c")
  file(GLOB _sfparse_children "${sfparse_source}/*")
  file(COPY ${_sfparse_children} DESTINATION "${nghttp3_source}/lib/sfparse")
endif()
weblox_build_static_lib(nghttp3 "${nghttp3_source}"
  "-DENABLE_LIB_ONLY=ON;-DENABLE_STATIC_LIB=ON;-DENABLE_SHARED_LIB=OFF;-DENABLE_WERROR=OFF"
  "libnghttp3.a;nghttp3.lib"
  WEBLOX_NGHTTP3_ARCHIVE)
if(WEBLOX_NGHTTP3_ARCHIVE)
  set(WEBLOX_HAVE_NGHTTP3 TRUE)
  set(WEBLOX_NGHTTP3_INCLUDE_DIRS
    "${nghttp3_source}/lib/includes" "${WEBLOX_ASSET_DIR}/nghttp3-build/lib/includes")
  message(STATUS "nghttp3 backend: ${WEBLOX_NGHTTP3_ARCHIVE}")
else()
  set(WEBLOX_HAVE_NGHTTP3 FALSE)
  message(STATUS "nghttp3 unavailable; WebTransport h3 layer remains no-op")
endif()

# ---------------------------------------------------------------------------
# ngtcp2 (QUIC) - OPTIONAL.  OpenSSL is the one TLS provider on every
# platform, so the QUIC stack is the same code path on Linux, macOS and
# Windows.  Without OpenSSL the core library still builds but the handshake
# path is disabled (WEBLOX_HAVE_NGTCP2_TLS stays undefined).
#
# There is no Windows-specific alternative: Schannel is not an ngtcp2 TLS
# backend.  Hosted Windows images have shipped only the OpenSSL runtime (no
# headers), so .github/actions/verify-toolchain installs the full package and
# exports OPENSSL_ROOT_DIR.  FindOpenSSL reads that variable from the
# environment (Modules/FindOpenSSL.cmake: ENV OPENSSL_ROOT_DIR), so the nested
# ngtcp2 configure finds the same library.
# ---------------------------------------------------------------------------
weblox_optional_source_dir(ngtcp2
  "https://github.com/ngtcp2/ngtcp2/archive/refs/tags/v${PIN_NGTCP2_VERSION}.tar.gz"
  "${PIN_NGTCP2_SHA256}" ngtcp2_source)
find_package(OpenSSL QUIET)
if(ANDROID AND OPENSSL_FOUND)
  # libssl/libcrypto are static archives here; the QUIC API needs 3.5
  message(STATUS "OpenSSL for Android: ${OPENSSL_VERSION} ${OPENSSL_SSL_LIBRARY}")
endif()
if(OPENSSL_FOUND)
  set(_ngtcp2_tls_args
    "-DENABLE_OPENSSL=ON;-DENABLE_GNUTLS=OFF;-DENABLE_BORINGSSL=OFF;-DENABLE_PICOTLS=OFF;-DENABLE_WOLFSSL=OFF")
else()
  # No provider: the core library still builds, but no handshake.  There is no
  # OS-specific QUIC TLS backend (Schannel/SecureTransport) to fall back to.
  set(_ngtcp2_tls_args
    "-DENABLE_OPENSSL=OFF;-DENABLE_GNUTLS=OFF;-DENABLE_BORINGSSL=OFF;-DENABLE_PICOTLS=OFF;-DENABLE_WOLFSSL=OFF")
endif()
# The nested configure is a separate project, so a -DOPENSSL_ROOT_DIR on this
# configure is not inherited.  Derive it from the library that was found: the
# env var covers a runner, and the argument covers a user-supplied cache entry.
if(OPENSSL_INCLUDE_DIR)
  get_filename_component(_openssl_root "${OPENSSL_INCLUDE_DIR}" DIRECTORY)
  list(APPEND _ngtcp2_tls_args "-DOPENSSL_ROOT_DIR=${_openssl_root}")
endif()
weblox_build_static_lib(ngtcp2 "${ngtcp2_source}"
  "${_ngtcp2_tls_args};-DENABLE_LIB_ONLY=ON;-DENABLE_STATIC_LIB=ON;-DENABLE_SHARED_LIB=OFF;-DENABLE_WERROR=OFF"
  "libngtcp2.a;ngtcp2.lib"
  WEBLOX_NGTCP2_ARCHIVE)
# Same build tree: the crypto backend is produced by the configure above.
weblox_build_static_lib(ngtcp2 "${ngtcp2_source}"
  "${_ngtcp2_tls_args};-DENABLE_LIB_ONLY=ON;-DENABLE_STATIC_LIB=ON;-DENABLE_SHARED_LIB=OFF;-DENABLE_WERROR=OFF"
  "libngtcp2_crypto_ossl.a;ngtcp2_crypto_ossl.lib"
  WEBLOX_NGTCP2_CRYPTO_ARCHIVE)
if(WEBLOX_NGTCP2_ARCHIVE)
  set(WEBLOX_HAVE_NGTCP2 TRUE)
  set(WEBLOX_NGTCP2_INCLUDE_DIRS
    "${ngtcp2_source}/lib/includes"
    "${ngtcp2_source}/crypto/includes"
    "${WEBLOX_ASSET_DIR}/ngtcp2-build/lib/includes"
    "${WEBLOX_ASSET_DIR}/ngtcp2-build/crypto/includes")
  message(STATUS "ngtcp2 backend: ${WEBLOX_NGTCP2_ARCHIVE}")
else()
  set(WEBLOX_HAVE_NGTCP2 FALSE)
  message(STATUS "ngtcp2 unavailable; WebTransport QUIC layer remains no-op")
endif()
if(WEBLOX_HAVE_NGTCP2 AND WEBLOX_NGTCP2_CRYPTO_ARCHIVE AND OPENSSL_FOUND)
  set(WEBLOX_HAVE_NGTCP2_TLS TRUE)
  message(STATUS "ngtcp2 TLS backend: ${WEBLOX_NGTCP2_CRYPTO_ARCHIVE}")
else()
  set(WEBLOX_HAVE_NGTCP2_TLS FALSE)
  message(STATUS "ngtcp2 TLS backend unavailable; connect() reports an error")
endif()

# A runnable bundle without the QUIC TLS backend reaches joinGameSucceeded and
# then dies with "no available transport" (measured 2026-12-07 on the published
# windows-x64 O3 bundle).  Optional-backend failures are silent by design so
# host-smoke can run on a bare runner, but a release build must not publish that
# binary.  Set this in build-host.yml, not in the default/smoke presets.
option(WEBLOX_REQUIRE_WEBTRANSPORT
       "fail configure when the QUIC/HTTP3 TLS backend is unavailable" OFF)
if(WEBLOX_REQUIRE_WEBTRANSPORT AND
   NOT (WEBLOX_HAVE_NGTCP2_TLS AND WEBLOX_HAVE_NGHTTP3))
  message(FATAL_ERROR
    "WEBLOX_REQUIRE_WEBTRANSPORT=ON but ngtcp2/nghttp3/OpenSSL did not build; "
    "the client would join and then fail with 'no available transport'")
endif()
