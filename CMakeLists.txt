cmake_minimum_required(VERSION 3.20)
# macOS: the oldest release the library loads on. Without it the build machine's SDK version is used.
set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version")
set(MODAVD_EXTRAS_VERSION "1.0.0" CACHE STRING "Development version; release CI overrides from the tag")
project(ModAVDExtras VERSION ${MODAVD_EXTRAS_VERSION} LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(MSVC)
  # Static CRT: the DLLs load into other programs' processes and must not need a VC++ runtime.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  add_compile_options(/W4 /WX /utf-8)
  # Reproducible output: no timestamps in objects and PE headers, so a DLL can be checked against its source.
  add_compile_options(/Brepro)
  add_link_options(/Brepro)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra -Werror)
endif()
if(NOT WIN32)
  # POSIX: shm_open, nanosleep.
  add_compile_definitions(_POSIX_C_SOURCE=200809L)
  if(APPLE)
    add_compile_definitions(_DARWIN_C_SOURCE)
  endif()
endif()

set(MX_SOURCES src/core.c src/shm.c src/console.c src/console_command.c src/input.c src/ime.c src/log.c)

if(NOT WIN32)
  list(APPEND MX_SOURCES src/watch_posix.c)
  if(APPLE)
    list(APPEND MX_SOURCES src/watch_darwin.c)
  else()
    list(APPEND MX_SOURCES src/watch_procfs.c)
  endif()
  # POSIX: the per-handle input lock.
  find_package(Threads REQUIRED)
endif()

function(mx_link_system target)
  if(WIN32)
    target_link_libraries(${target} PRIVATE ws2_32 iphlpapi)
  else()
    target_link_libraries(${target} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_link_libraries(${target} PRIVATE rt)
    endif()
  endif()
endfunction()

# The library: modavd_extras.dll / libmodavd_extras.so / libmodavd_extras.dylib
add_library(modavd_extras SHARED ${MX_SOURCES})
target_include_directories(modavd_extras PUBLIC include PRIVATE src)
target_compile_definitions(modavd_extras PRIVATE MODAVD_EXTRAS_BUILD MODAVD_EXTRAS_VERSION="${PROJECT_VERSION}")
mx_link_system(modavd_extras)

# CI-only test library, not installed or linked into the published targets.
# Compile the actual keyboard fallback path at one explicitly measured point.
option(MODAVD_EXTRAS_KEYBOARD_MEASURE "Build isolated keyboard pacing measurement library" OFF)
if(MODAVD_EXTRAS_KEYBOARD_MEASURE)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Keyboard measurement requires the hosted Linux emulator runner")
  endif()
  set(MODAVD_MEASURE_KEYBOARD_CHUNK "4" CACHE STRING "Test characters per console command")
  set(MODAVD_MEASURE_KEYBOARD_GAP_MS "4" CACHE STRING "Test gap in milliseconds")
  if(NOT MODAVD_MEASURE_KEYBOARD_CHUNK MATCHES "^[124]$" OR
     NOT MODAVD_MEASURE_KEYBOARD_GAP_MS MATCHES "^[1-9][0-9]?$")
    message(FATAL_ERROR "Invalid keyboard measurement point")
  endif()
  add_library(modavd_extras_keyboard_measurement SHARED EXCLUDE_FROM_ALL ${MX_SOURCES})
  target_include_directories(modavd_extras_keyboard_measurement PRIVATE include src)
  target_compile_definitions(modavd_extras_keyboard_measurement PRIVATE MODAVD_EXTRAS_BUILD
    MODAVD_EXTRAS_VERSION="${PROJECT_VERSION}" MX_KEYBOARD_MEASUREMENT
    MX_MEASURE_KEYBOARD_CHUNK=${MODAVD_MEASURE_KEYBOARD_CHUNK}
    MX_MEASURE_KEYBOARD_GAP_MS=${MODAVD_MEASURE_KEYBOARD_GAP_MS})
  mx_link_system(modavd_extras_keyboard_measurement)
endif()

# The same code, linked statically into the MuMu-shaped shell and the tests.
add_library(mx_core STATIC ${MX_SOURCES})
target_include_directories(mx_core PUBLIC include src)
target_compile_definitions(mx_core PUBLIC MODAVD_EXTRAS_STATIC PRIVATE MODAVD_EXTRAS_VERSION="${PROJECT_VERSION}")
mx_link_system(mx_core)

enable_testing()

add_executable(test_core tests/test_core.c)
target_link_libraries(test_core PRIVATE mx_core)
mx_link_system(test_core)
add_test(NAME test_core COMMAND test_core)

# Observe the requested keyboard pacing only in this test executable. On
# Windows the header-read rendezvous is also test-only; shipping targets omit both hooks.
add_executable(test_input tests/test_input.c ${MX_SOURCES})
target_include_directories(test_input PRIVATE include src)
target_compile_definitions(test_input PRIVATE MODAVD_EXTRAS_STATIC
  MODAVD_EXTRAS_VERSION="${PROJECT_VERSION}" MX_KEYBOARD_PACING_TEST_HOOK)
if(WIN32)
  target_compile_definitions(test_input PRIVATE MX_HEADER_READ_TEST_HOOK)
endif()
mx_link_system(test_input)
add_test(NAME test_input COMMAND test_input)

add_executable(test_ime tests/test_ime.c)
target_link_libraries(test_ime PRIVATE mx_core)
mx_link_system(test_ime)
add_test(NAME test_ime COMMAND test_ime)
set_tests_properties(test_ime PROPERTIES TIMEOUT 60)

if(NOT WIN32)
  add_executable(test_open_posix tests/test_open_posix.c)
  target_link_libraries(test_open_posix PRIVATE mx_core)
  mx_link_system(test_open_posix)
  add_test(NAME test_open_posix COMMAND test_open_posix)
  if(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_watch tests/test_watch.c)
    target_link_libraries(test_watch PRIVATE mx_core)
    mx_link_system(test_watch)
    add_test(NAME test_watch COMMAND test_watch)
    set_tests_properties(test_watch PROPERTIES TIMEOUT 30)
  endif()
endif()

if(WIN32)
  enable_language(RC)
  foreach(modavd_library modavd_extras external_renderer_ipc)
    configure_file(src/version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/${modavd_library}.rc" @ONLY)
  endforeach()
  target_sources(modavd_extras PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/modavd_extras.rc")
  # external_renderer_ipc.dll: the compatibility shell for MaaCore's MuMu path.
  add_library(external_renderer_ipc SHARED shim/mumu_shim.c "${CMAKE_CURRENT_BINARY_DIR}/external_renderer_ipc.rc")
  target_link_libraries(external_renderer_ipc PRIVATE mx_core ws2_32)
  set_target_properties(external_renderer_ipc PROPERTIES PREFIX "")

  add_executable(test_shim tests/test_shim.c)
  target_link_libraries(test_shim PRIVATE mx_core)
  add_test(NAME test_shim COMMAND test_shim $<TARGET_FILE:external_renderer_ipc> ${CMAKE_CURRENT_BINARY_DIR})
endif()

add_executable(test_reference tests/test_reference.c)
target_link_libraries(test_reference PRIVATE mx_core)
add_test(NAME pixel_reference COMMAND test_reference)

if(NOT WIN32)
  add_executable(test_lifecycle tests/test_lifecycle.c)
  target_link_libraries(test_lifecycle PRIVATE mx_core Threads::Threads)
  add_test(NAME lifecycle COMMAND test_lifecycle)
  set_tests_properties(lifecycle PROPERTIES TIMEOUT 90)
  target_compile_definitions(test_input PRIVATE _XOPEN_SOURCE=700)
endif()

add_executable(test_records tests/test_records.c)
target_link_libraries(test_records PRIVATE mx_core)
add_test(NAME valid_records COMMAND test_records)

if(WIN32)
  add_executable(test_lifecycle_windows tests/test_lifecycle_windows.c)
  target_link_libraries(test_lifecycle_windows PRIVATE mx_core psapi ws2_32)
  add_test(NAME lifecycle_windows COMMAND test_lifecycle_windows)
  set_tests_properties(lifecycle_windows PROPERTIES TIMEOUT 120)
endif()

# libFuzzer targets for CI (clang on Linux); nothing here goes into the libraries.
option(MODAVD_EXTRAS_FUZZ "Build the fuzz targets" OFF)
if(MODAVD_EXTRAS_FUZZ)
  function(mx_add_fuzzer name)
    add_executable(fuzz_${name} tests/fuzz/fuzz_${name}.c ${ARGN})
    target_include_directories(fuzz_${name} PRIVATE include src)
    target_compile_definitions(fuzz_${name} PRIVATE MODAVD_EXTRAS_STATIC)
    target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined)
    mx_link_system(fuzz_${name})
  endfunction()
  mx_add_fuzzer(frame ${MX_SOURCES})
  mx_add_fuzzer(text ${MX_SOURCES})
  # fuzz_console.c includes console.c itself.
  set(MX_SOURCES_NO_CONSOLE ${MX_SOURCES})
  list(REMOVE_ITEM MX_SOURCES_NO_CONSOLE src/console.c)
  mx_add_fuzzer(console ${MX_SOURCES_NO_CONSOLE})
endif()
