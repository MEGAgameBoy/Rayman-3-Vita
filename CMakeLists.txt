# r3vita: Rayman 3 (GameCube) static recompilation runtime.
#
# Desktop:  cmake -B build -DR3V_GEN=/path/to/gen
# PS Vita:  cmake -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake -DR3V_GEN=/path/to/gen
#
# R3V_GEN is the directory written by tools/gekkorecomp from YOUR main.dol.
# The generated code is derived from the game and must not be distributed.
#
# Self-translating build (no generated code, distributable): -DR3V_XLATE=ON
# instead of R3V_GEN. The program translates main.dol from the player's disc
# to ARM code when it starts (xlate/), so it holds nothing from the game.
# 32-bit ARM only (the PS Vita, or an ARM Linux build for tests).
cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{VITASDK} AND NOT CMAKE_TOOLCHAIN_FILE AND R3V_VITA)
  set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain")
endif()

project(r3vita C)

set(R3V_GEN "" CACHE PATH "Directory of recompiled code from gekkorecomp")
set(R3V_TITLE "Rayman 3 Vita" CACHE STRING "LiveArea title")
set(R3V_LIVEAREA_DIR "" CACHE PATH "Folder with your own icon0.png (128x128), bg.png (840x500), startup.png (280x158) and optionally pic0.png (960x544), 8-bit indexed PNGs; empty: the project's own pictures")
set(R3V_TITLEID "RAYM30001" CACHE STRING "Vita title ID")
set(R3V_BUNDLE_DISC "" CACHE FILEPATH "Self-test only: disc image to embed as app0:disc.iso (never game data)")
option(R3V_XLATE "Self-translating build: no generated code, the game's code is translated from the disc at boot" OFF)
set(R3V_GAME "GRHP41" CACHE STRING "Game config (config/<id>.toml) for the self-translating build")
if(NOT R3V_GEN AND NOT R3V_XLATE)
  message(FATAL_ERROR "Set -DR3V_GEN=<dir> to the output of: python3 -m gekkorecomp.recomp main.dol <dir> --config config/GRHP41.toml\n"
                      "or -DR3V_XLATE=ON for the self-translating build")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

if(NOT R3V_XLATE)
  file(GLOB R3V_GEN_SOURCES "${R3V_GEN}/*.c")
endif()
set(R3V_RUNTIME
  runtime/src/cpu.c
  runtime/src/gc/hw.c
  runtime/src/gc/ax.c
  runtime/src/gc/hle_mem.c
  runtime/src/gc/hle_vid.c
  runtime/src/gc/boot.c
  runtime/src/gc/gx.c
  runtime/src/gc/threads.c
  runtime/src/gc/rel.c)

if(R3V_XLATE)
  # the translator and its boot code; the game's config as C (addresses only)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(R3V_GAMECFG ${CMAKE_BINARY_DIR}/xl_gamecfg.c)
  add_custom_command(OUTPUT ${R3V_GAMECFG}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/xl_gamecfg.py ${CMAKE_SOURCE_DIR}/config/${R3V_GAME}.toml ${R3V_GAMECFG}
    DEPENDS ${CMAKE_SOURCE_DIR}/tools/xl_gamecfg.py ${CMAKE_SOURCE_DIR}/config/${R3V_GAME}.toml
    COMMENT "Translator config for ${R3V_GAME}")
  # the names a game code file (r3v_code.bin, made on a PC) may link to
  set(R3V_IMPORTS ${CMAKE_BINARY_DIR}/xl_imports.c)
  add_custom_command(OUTPUT ${R3V_IMPORTS}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/xl_imports.py ${CMAKE_SOURCE_DIR}/runtime/src/gc/xl_imports.txt ${R3V_IMPORTS}
    DEPENDS ${CMAKE_SOURCE_DIR}/tools/xl_imports.py ${CMAKE_SOURCE_DIR}/runtime/src/gc/xl_imports.txt
    COMMENT "Runtime links for the game code file")
  set_source_files_properties(${R3V_IMPORTS} PROPERTIES COMPILE_OPTIONS "-fno-builtin;-w")
  list(APPEND R3V_RUNTIME xlate/xlate.c xlate/ppc.c xlate/analyze.c xlate/rel.c xlate/summary.c runtime/src/gc/xl_boot.c
       runtime/src/gc/xl_module.c ${R3V_IMPORTS} ${R3V_GAMECFG})
  set(R3V_GEN_LIB "")
else()
  # generated code is large: build it with lighter optimisation and no warnings
  add_library(r3v_gen STATIC ${R3V_GEN_SOURCES})
  target_include_directories(r3v_gen PUBLIC runtime/include ${R3V_GEN})
  set(R3V_GEN_OPT "-O2" CACHE STRING "optimisation level for the generated code")
  # the thread savepoints in it go with the runtime's own longjmp
  target_compile_options(r3v_gen PRIVATE ${R3V_GEN_OPT} -w -fno-strict-aliasing "SHELL:-include setjmp.h -include r3v_setjmp.h")
  set(R3V_GEN_LIB r3v_gen)
endif()

add_library(r3v_runtime STATIC ${R3V_RUNTIME})
target_include_directories(r3v_runtime PUBLIC runtime/include)
target_compile_options(r3v_runtime PRIVATE -O2 -Wall -Wno-unused-label -Wno-unused-function)
if(R3V_XLATE)
  target_compile_definitions(r3v_runtime PUBLIC R3V_XLATE)
  target_include_directories(r3v_runtime PRIVATE runtime/src/gc xlate)
endif()

# Plain float conversions instead of bit-exact PowerPC ones (gekko.h): on by
# default on the Vita, where the exact forms cost a VFP<->integer round trip each
if(VITA)
  set(R3V_FAST_FP_DEFAULT ON)
else()
  set(R3V_FAST_FP_DEFAULT OFF)
endif()
option(R3V_FAST_FP "Fast (not bit-exact) floating-point conversions" ${R3V_FAST_FP_DEFAULT})
if(R3V_FAST_FP)
  if(NOT R3V_XLATE)
    target_compile_definitions(r3v_gen PRIVATE GK_FAST_FP)
  endif()
  target_compile_definitions(r3v_runtime PRIVATE GK_FAST_FP)
endif()

# The game code file: the generated code compiled here, for the self-translating
# program to load instead of translating (runtime/src/gc/xl_module.c). Both sides
# carry the same version string, from gekko.h (what the generated code is built
# against) and the float setting.
file(SHA1 "${CMAKE_SOURCE_DIR}/runtime/include/gekko.h" R3V_GEKKO_SHA1)
string(SUBSTRING "${R3V_GEKKO_SHA1}" 0 16 R3V_GEN_ABI)
if(R3V_FAST_FP)
  string(APPEND R3V_GEN_ABI "-ff")
endif()
if(R3V_XLATE)
  set_property(SOURCE runtime/src/gc/xl_module.c APPEND PROPERTY COMPILE_DEFINITIONS R3V_GEN_ABI="${R3V_GEN_ABI}")
else()
  # cmake --build <dir> --target r3v_code_file  ->  <dir>/r3v_code.bin
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  add_library(r3v_code_objs OBJECT EXCLUDE_FROM_ALL ${R3V_GEN_SOURCES} runtime/src/gc/xl_module_abi.c)
  target_include_directories(r3v_code_objs PRIVATE runtime/include ${R3V_GEN})
  target_compile_options(r3v_code_objs PRIVATE ${R3V_GEN_OPT} -w -fno-strict-aliasing -fno-pic
                         -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-common)
  target_compile_definitions(r3v_code_objs PRIVATE R3V_GEN_ABI="${R3V_GEN_ABI}")
  if(R3V_FAST_FP)
    target_compile_definitions(r3v_code_objs PRIVATE GK_FAST_FP)
  endif()
  add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/r3v_code.bin
    COMMAND ${CMAKE_C_COMPILER} -r -nostdlib -o ${CMAKE_BINARY_DIR}/r3v_code.elf "$<TARGET_OBJECTS:r3v_code_objs>"
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/make_code_file.py ${CMAKE_BINARY_DIR}/r3v_code.elf
            ${CMAKE_SOURCE_DIR}/runtime/src/gc/xl_imports.txt ${CMAKE_BINARY_DIR}/r3v_code.bin
    DEPENDS r3v_code_objs "$<TARGET_OBJECTS:r3v_code_objs>" ${CMAKE_SOURCE_DIR}/tools/make_code_file.py
            ${CMAKE_SOURCE_DIR}/runtime/src/gc/xl_imports.txt
    COMMAND_EXPAND_LISTS
    COMMENT "Game code file r3v_code.bin")
  add_custom_target(r3v_code_file DEPENDS ${CMAKE_BINARY_DIR}/r3v_code.bin)
endif()

# GPU renderer (OpenGL ES 2): vitaGL on the Vita, EGL/GLESv2 (Mesa) on desktop
option(R3V_GL "Build the OpenGL ES 2 renderer" ON)
set(R3V_GL_LIBS "")
if(R3V_GL AND VITA)
  target_compile_definitions(r3v_runtime PRIVATE R3V_HAVE_GL)
  set(R3V_GL_LIBS vitaGL vitashark SceShaccCgExt mathneon taihen_stub SceShaccCg_stub SceKernelDmacMgr_stub
      SceGxm_stub SceDisplay_stub SceAppMgr_stub SceCommonDialog_stub SceIme_stub SceLibKernel_stub
      SceKernelModulemgr_stub SceSysmodule_stub SceRazorCapture_stub_weak SceRazorHud_stub_weak stdc++ supc++)
elseif(R3V_GL)
  find_library(R3V_EGL_LIB EGL)
  find_library(R3V_GLES2_LIB GLESv2)
  find_path(R3V_EGL_INC EGL/egl.h)
  find_path(R3V_GLES2_INC GLES2/gl2.h)
  if(R3V_EGL_LIB AND R3V_GLES2_LIB AND R3V_EGL_INC AND R3V_GLES2_INC)
    target_compile_definitions(r3v_runtime PRIVATE R3V_HAVE_GL)
    set(R3V_GL_LIBS ${R3V_GLES2_LIB})
    message(STATUS "r3vita: GPU renderer (GLES2) enabled")
  else()
    message(STATUS "r3vita: EGL/GLESv2 not found, software renderer only")
  endif()
endif()

if(VITA)
  include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
  set(VITA_APP_NAME "${R3V_TITLE}")
  set(VITA_TITLEID "${R3V_TITLEID}")
  set(VITA_VERSION "00.14")
  add_executable(r3vita platform/vita/host_vita.c platform/vita/membench.c platform/vita/pmu.c platform/audio_out.c)
  if(R3V_GL)
    target_compile_definitions(r3vita PRIVATE R3V_HAVE_GL)
    # the source version in the log's first line (git commit, read at configure time)
    execute_process(COMMAND git -C ${CMAKE_SOURCE_DIR} rev-parse --short HEAD
                    OUTPUT_VARIABLE R3V_GIT_HASH OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(R3V_GIT_HASH)
      target_compile_definitions(r3vita PRIVATE R3V_VERSION="${R3V_GIT_HASH}")
    endif()
  endif()
  target_link_libraries(r3vita r3v_runtime ${R3V_GEN_LIB} r3v_runtime ${R3V_GL_LIBS} m
    SceDisplay_stub SceCtrl_stub SceTouch_stub SceAudio_stub ScePower_stub SceSysmodule_stub SceShellSvc_stub)
  # kubridge (optional kernel plugin): ordinary RX memory for the translated
  # code when it is loaded; weak imports, so the VPK runs without it
  if(R3V_XLATE AND EXISTS "$ENV{VITASDK}/arm-vita-eabi/lib/libkubridge_stub_weak.a")
    target_compile_definitions(r3vita PRIVATE R3V_KUBRIDGE)
    target_link_libraries(r3vita kubridge_stub_weak SceVshBridge_stub)
    message(STATUS "kubridge stubs found: the code may go in a kubridge RX block")
  endif()
  # CPU performance counters for the log (system perf module, loaded at run time)
  if(EXISTS "$ENV{VITASDK}/arm-vita-eabi/lib/libScePerf_stub_weak.a")
    target_compile_definitions(r3vita PRIVATE R3V_PERF)
    target_link_libraries(r3vita ScePerf_stub_weak)
    message(STATUS "ScePerf stubs found: cpu counters in the log")
  endif()
  target_compile_options(r3vita PRIVATE -O2 -Wall)
  # The code is far bigger than a Thumb branch reaches (16 MB), so ld adds long-branch
  # veneers; they must not hold absolute addresses, which have no relocation and break
  # as soon as the module is loaded elsewhere (VitaSDK's ld does this by default).
  target_link_options(r3vita PRIVATE -Wl,--pic-veneer -Wl,--no-merge-exidx-entries)
  # room after the code for the module data vita-elf-create adds there: without it the
  # build fails whenever the code happens to end just before the data segment
  target_link_options(r3vita PRIVATE -Wl,--defsym=__sce_headroom=0x10000)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_FOUND)
    add_custom_command(TARGET r3vita POST_BUILD
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_vita_elf.py $<TARGET_FILE:r3vita>
      COMMENT "Checking the Vita ELF for absolute veneers")
  endif()
  vita_create_self(eboot.bin r3vita UNSAFE)
  set(R3V_EXTRA_FILES "")
  if(R3V_BUNDLE_DISC)
    set(R3V_EXTRA_FILES FILE ${R3V_BUNDLE_DISC} disc.iso)
  endif()
  # LiveArea pictures: the project's own, or the ones in R3V_LIVEAREA_DIR
  set(R3V_ART_ICON ${CMAKE_SOURCE_DIR}/platform/vita/sce_sys/icon0.png)
  set(R3V_ART_BG ${CMAKE_SOURCE_DIR}/platform/vita/sce_sys/livearea/contents/bg.png)
  set(R3V_ART_START ${CMAKE_SOURCE_DIR}/platform/vita/sce_sys/livearea/contents/startup.png)
  set(R3V_ART_FILES "")
  if(EXISTS ${CMAKE_SOURCE_DIR}/platform/vita/sce_sys/pic0.png AND NOT R3V_LIVEAREA_DIR)
    list(APPEND R3V_ART_FILES FILE ${CMAKE_SOURCE_DIR}/platform/vita/sce_sys/pic0.png sce_sys/pic0.png)
  endif()
  if(R3V_LIVEAREA_DIR)
    foreach(f icon0 bg startup)
      if(NOT EXISTS ${R3V_LIVEAREA_DIR}/${f}.png)
        message(FATAL_ERROR "R3V_LIVEAREA_DIR: ${R3V_LIVEAREA_DIR}/${f}.png is missing")
      endif()
    endforeach()
    set(R3V_ART_ICON ${R3V_LIVEAREA_DIR}/icon0.png)
    set(R3V_ART_BG ${R3V_LIVEAREA_DIR}/bg.png)
    set(R3V_ART_START ${R3V_LIVEAREA_DIR}/startup.png)
    if(EXISTS ${R3V_LIVEAREA_DIR}/pic0.png)
      list(APPEND R3V_ART_FILES FILE ${R3V_LIVEAREA_DIR}/pic0.png sce_sys/pic0.png)
    endif()
    message(STATUS "r3vita: LiveArea pictures from ${R3V_LIVEAREA_DIR}")
  endif()
  # the licences of the libraries built into the VPK (licenses/README.md) and r3vita's own
  file(GLOB R3V_LICENSE_TEXTS RELATIVE ${CMAKE_SOURCE_DIR}/licenses ${CMAKE_SOURCE_DIR}/licenses/*)
  foreach(f ${R3V_LICENSE_TEXTS})
    list(APPEND R3V_ART_FILES FILE ${CMAKE_SOURCE_DIR}/licenses/${f} licenses/${f})
  endforeach()
  list(APPEND R3V_ART_FILES FILE ${CMAKE_SOURCE_DIR}/LICENSE licenses/r3vita-MIT.txt)
  list(APPEND R3V_ART_FILES FILE ${R3V_ART_ICON} sce_sys/icon0.png
    FILE ${R3V_ART_BG} sce_sys/livearea/contents/bg.png
    FILE ${R3V_ART_START} sce_sys/livearea/contents/startup.png)
  vita_create_vpk(r3vita.vpk ${VITA_TITLEID} eboot.bin
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
    ${R3V_EXTRA_FILES}
    ${R3V_ART_FILES}
    FILE platform/vita/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml)
else()
  find_package(Threads REQUIRED)
  add_executable(r3vita_headless platform/headless/host_headless.c platform/posix_common.c)
  target_link_libraries(r3vita_headless r3v_runtime ${R3V_GEN_LIB} r3v_runtime m Threads::Threads)
  if(R3V_GL_LIBS)
    target_compile_definitions(r3vita_headless PRIVATE R3V_HAVE_EGL)
    target_link_libraries(r3vita_headless ${R3V_GL_LIBS} ${R3V_EGL_LIB})
  endif()
  find_package(SDL2 QUIET)
  if(SDL2_FOUND)
    add_executable(r3vita platform/sdl/host_sdl.c platform/posix_common.c)
    target_include_directories(r3vita PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(r3vita r3v_runtime ${R3V_GEN_LIB} r3v_runtime m Threads::Threads ${SDL2_LIBRARIES} ${R3V_GL_LIBS})
  endif()
endif()
