# Reference rhyoblox_tap library. Opt-in; not built by default.
#
#   cmake -S . -B build -DWEBLOX_BUILD_TAP_DLL=ON
#   cmake --build build --target rhyoblox_tap
#
# The output is a side artifact (rhyoblox_tap.dll / librhyoblox_tap.so /
# librhyoblox_tap.dylib). Drop it next to rhyoblox(.exe) and the host
# loads it at startup. See docs/GAME-TAP.md.

option(WEBLOX_BUILD_TAP_DLL
       "build the reference rhyoblox_tap library" OFF)

if(WEBLOX_BUILD_TAP_DLL)
  add_library(rhyoblox_tap SHARED rhyoblox_tap.c)
  set_target_properties(rhyoblox_tap PROPERTIES
      OUTPUT_NAME "rhyoblox_tap"
      PREFIX ""           # Windows wants "rhyoblox_tap.dll", not "librhyoblox_tap.dll"
      POSITION_INDEPENDENT_CODE ON
      C_VISIBILITY_PRESET hidden)
  target_include_directories(rhyoblox_tap PRIVATE
      "${CMAKE_CURRENT_LIST_DIR}")
  if(WIN32)
    # export rhyoblox_tap_init / rhyoblox_tap_shutdown via __declspec in the
    # source; no .def needed.
  elseif(APPLE)
    set_target_properties(rhyoblox_tap PROPERTIES SUFFIX ".dylib")
  endif()
  if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(rhyoblox_tap PRIVATE Threads::Threads)
  endif()
  # Install alongside rhyoblox.exe so the release packaging picks it up
  # from stage/bin/ with no extra copy step. On Windows a SHARED library's
  # .dll is a RUNTIME artifact; on Unix the .so goes to LIBRARY.
  install(TARGETS rhyoblox_tap
          RUNTIME DESTINATION bin
          LIBRARY DESTINATION bin)
endif()
