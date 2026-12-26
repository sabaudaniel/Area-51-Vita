cmake_minimum_required(VERSION 3.16)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VITASDK})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
  else()
    message(FATAL_ERROR "Set VITASDK (see docs/BUILDING.md)")
  endif()
endif()

project(area51 C CXX)   # C: zlib in the downloader
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_VERSION  "01.00")

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

# LiveArea assets (icon0, pic0, livearea/contents/bg0, frame1 + template.xml), kept in
# vita/sce_sys; missing files are skipped and the VPK gets the SDK's blank icon.
set(VITA_SCE_SYS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/sce_sys")
set(VITA_SCE_SYS_FILES)
foreach(f icon0.png pic0.png livearea/contents/bg0.png livearea/contents/frame1.png livearea/contents/startup.png
          livearea/contents/template.xml)
  if(EXISTS "${VITA_SCE_SYS_DIR}/${f}")
    list(APPEND VITA_SCE_SYS_FILES FILE "${VITA_SCE_SYS_DIR}/${f}" "sce_sys/${f}")
  endif()
endforeach()
message(STATUS "LiveArea assets from ${VITA_SCE_SYS_DIR}: ${VITA_SCE_SYS_FILES}")

# Strict ISO C++98 for everything: the engine is 2005 C++98, and GNU mode makes
# newlib declare BSD names (random, LITTLE_ENDIAN, BIG_ENDIAN) that collide
# with the engine's own.
set(CMAKE_CXX_STANDARD 98)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Cortex-A9 with NEON; Thumb-2 like the system's own code.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -mcpu=cortex-a9 -mfpu=neon -mthumb -fno-exceptions -fno-rtti")

# 4-byte enums, as MSVC on the Xbox. GCC's AAPCS default here is 1-byte "short
# enums", which moves every field after an enum in structs read straight from
# the Xbox data files (first seen: fx_ctrl_def timing read as NaN). The firmware
# (Sony's compiler) also lays out its structs with 4-byte enums.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-short-enums")
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS} -fno-short-enums")

# No auto-vectorization. The engine's math types are 16-byte aligned (Xbox
# layout), and the vectorizer emits NEON loads/stores that require it
# (vld1/vst1 ... :128). GCC on ARM does not realign every compiler temporary
# to 16 (named locals yes, some return-value temporaries no), so those fault:
# first seen in path::OnTransform -> operator*(matrix4, matrix4) during level
# load. Without the vectorizer the game binary has 2 such instructions, both in
# newlib's memchr, which checks alignment first. Hot paths get hand-written
# NEON with unaligned-safe loads later.
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-tree-vectorize")
set(CMAKE_C_FLAGS   "${CMAKE_C_FLAGS} -fno-tree-vectorize")

# Engine configuration. VITA_RELEASE=ON is the engine's own retail configuration:
# no asserts, debug menu, memory tracking, profiling or test switches. OFF is
# CONFIG_OPTDEBUG: optimised, with all of those, for development.
option(VITA_RELEASE "Retail configuration, without the development tools" ON)
if(VITA_RELEASE)
  set(ENGINE_DEFINES TARGET_VITA CONFIG_RETAIL)
else()
  set(ENGINE_DEFINES TARGET_VITA CONFIG_OPTDEBUG)
endif()
message(STATUS "Engine configuration: ${ENGINE_DEFINES}")
set(ENGINE_INCLUDES ${ROOT}/xCore/x_files ${ROOT}/xCore ${ROOT}/xCore/Entropy)

# ---- x_files: the engine's base library -------------------------------------
file(GLOB XFILES_SRC ${ROOT}/xCore/x_files/Implementation/*.cpp)
list(FILTER XFILES_SRC EXCLUDE REGEX
  "x_threads_(pc|ps2|xbox)\\.cpp$|x_profile\\.cpp$|x_bitmap_dxtc\\.cpp$")
# x_profile:     not in any upstream project file; its header does not exist.
# x_bitmap_dxtc: needs the DXT library kept out of this repo; the Vita GPU reads DXT itself.

# Upstream warnings are off (-w), which also hides "control reaches end of
# non-void function": GCC then emits no code for the missing return and the call
# runs into the next function in memory. Two guards:
#  - VITA_SWEEP_RETURN_TYPE=ON (separate build dir) swaps -w for -Wreturn-type,
#    to list every such function (vita/scripts/wsl_sweep_return_type.sh);
#  - -fsanitize=return with -fsanitize-trap=return (C++ only, no runtime library)
#    makes a missed one trap inside its own function instead.
option(VITA_SWEEP_RETURN_TYPE "Report missing returns instead of hiding warnings" OFF)
if(VITA_SWEEP_RETURN_TYPE)
  set(VITA_QUIET -Wreturn-type)
else()
  set(VITA_QUIET -w)
endif()
set(VITA_RETURN_TRAP "$<$<COMPILE_LANGUAGE:CXX>:-fsanitize=return;-fsanitize-trap=return>")

if(VITA_RELEASE)
  list(FILTER XFILES_SRC EXCLUDE REGEX "x_debug\\.cpp$")   # asserts and debug messages: refuses retail builds
endif()
add_library(x_files STATIC ${XFILES_SRC})
target_compile_definitions(x_files PUBLIC ${ENGINE_DEFINES})
# SYSTEM: warnings from upstream headers stay out of our own -Wall output.
target_include_directories(x_files SYSTEM PUBLIC ${ENGINE_INCLUDES})
# GCC 14 rejects templates that use names declared later, which older compilers
# allowed; needed by every file that includes engine headers, so PUBLIC.
target_compile_options(x_files PUBLIC -Wno-template-body)
# Upstream sources: warnings off (thousands from 2005-era code).
target_compile_options(x_files PRIVATE ${VITA_QUIET} ${VITA_RETURN_TRAP})

# ---- Entropy IO manager: DFS archives, request queue, card device ----------
set(IO ${ROOT}/xCore/Entropy/IOManager)
add_library(entropy_io STATIC
  ${IO}/io_mgr.cpp
  ${IO}/io_request.cpp
  ${IO}/io_device.cpp
  ${IO}/io_cache.cpp
  ${IO}/io_dfs.cpp
  ${IO}/io_filesystem.cpp
  ${IO}/Device_DVD/io_device_dvd.cpp
  ${IO}/Device_DVD/io_device_dvd_vita.cpp
  ${ROOT}/xCore/Entropy/Common/e_Virtual.cpp   # vm_Alloc: generic x_malloc version
)
# Not built: io_device_{pc,ps2,xbox,gcn} and Device_DVD/*_{pc,ps2,xbox,gcn}
# (other platforms), io_device_cache (PS2/Xbox hard-disk cache), device_net
# (network file system for dev kits), io_stdio (empty stubs).
target_link_libraries(entropy_io PUBLIC x_files)
target_compile_options(entropy_io PRIVATE ${VITA_QUIET} ${VITA_RETURN_TRAP})

# ---- The game ----------------------------------------------------------------
include(${CMAKE_CURRENT_SOURCE_DIR}/game_sources.cmake)

# R3: the Xbox shader fragments, embedded as C strings (Support/Render/vita_shader_mgr.cpp).
file(GLOB XSH_FRAGMENTS ${ROOT}/Apps/GameApp/media/*.vsh ${ROOT}/Apps/GameApp/media/*.psh)
set(XSH_FRAGMENTS_INC ${CMAKE_CURRENT_BINARY_DIR}/gen/xbox_shader_frags.inc)
add_custom_command(OUTPUT ${XSH_FRAGMENTS_INC}
  COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_shader_frags.py ${ROOT}/Apps/GameApp/media ${XSH_FRAGMENTS_INC}
  DEPENDS ${XSH_FRAGMENTS} ${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_shader_frags.py
  COMMENT "Embedding the Xbox shader fragments")

add_library(game_obj OBJECT ${GAME_SOURCES} ${XSH_FRAGMENTS_INC})
target_compile_definitions(game_obj PRIVATE ${ENGINE_DEFINES})
target_include_directories(game_obj SYSTEM PRIVATE
  ${ENGINE_INCLUDES}
  ${ROOT}/Support ${ROOT}/xCore/Auxiliary ${ROOT}/xCore/Entropy/Audio
  ${ROOT}/Apps/GameApp ${ROOT}/Support/UserInterface
  ${CMAKE_CURRENT_SOURCE_DIR}/src    # Vita platform layer: vita_gxm, vita_input, vita_log
  ${CMAKE_CURRENT_BINARY_DIR}/gen)   # generated: xbox_shader_frags.inc
# Same as the compile sweep: 2005 code, warnings off, MSVC-era leniency.
target_compile_options(game_obj PRIVATE ${VITA_QUIET} ${VITA_RETURN_TRAP} -Wno-template-body
  $<$<COMPILE_LANGUAGE:CXX>:-fpermissive>)
foreach(f ${GAME_SOURCES})
  if(f MATCHES "\\.c$")
    set_source_files_properties(${f} PROPERTIES COMPILE_OPTIONS "-std=gnu89")
  endif()
endforeach()

add_executable(area51_game
  src/game_main.cpp
  src/vita_log.cpp
  src/vita_sys.cpp
  src/vita_gxm.cpp
  src/vita_queue.cpp                # the frame's GPU work as a list of jobs (RenderThread)
  src/vita_mixer.cpp                # sound: Xbox ADPCM voices mixed to sceAudioOut (AudioMixer)
  src/vita_work.cpp                 # pieces of game logic on the third core (FxWorker)
  src/vita_shader.cpp               # R1: Cg compiled on the console (libshacccg), cached on the card
  src/vita_input.cpp
  $<TARGET_OBJECTS:game_obj>
)
if(VITA_RELEASE)
  # x_target.hpp turns CONFIG_RETAIL into X_RETAIL, but the platform layer in src/ does not include it.
  target_compile_definitions(area51_game PRIVATE X_RETAIL=)
endif()
target_include_directories(area51_game SYSTEM PRIVATE ${ENGINE_INCLUDES})
target_link_libraries(area51_game
  entropy_io
  x_files
  SceGxm_stub
  SceShaccCg_stub                   # libshacccg.suprx, loaded at run time by vita_shader.cpp
  SceDisplay_stub
  SceAudio_stub                     # vita_mixer.cpp
  SceAvPlayer_stub                  # movieplayer_vita.cpp
  SceCtrl_stub
  SceTouch_stub
  SceAppUtil_stub
  ScePower_stub
  SceAppMgr_stub
  SceSysmodule_stub
  SceKernelThreadMgr_stub
  SceIofilemgr_stub
  SceRtc_stub                       # eng_GetDate
  SceKernelDmacMgr_stub             # sceDmacMemcpy
)

# vita-elf-create appends SCE tables (module info, stub lists) at the end of the
# code segment; the data segment starts at the next 64 KiB boundary, so a code
# size that ends just below one fails with "segment 1 overlaps". The SDK linker
# script adds __sce_headroom bytes before that alignment when it is defined.
target_link_options(area51_game PRIVATE -Wl,--defsym,__sce_headroom=0x4000)
# abort() and exit() end the process with no core dump and lose the unflushed log
# (a run on 2026-12-21 just stopped at 24 s). Every call, also from libstdc++
# (failed new with -fno-exceptions) and newlib, goes through game_main.cpp first.
target_link_options(area51_game PRIVATE -Wl,--wrap=abort -Wl,--wrap=exit)
vita_create_self(eboot_game.bin area51_game)
vita_create_vpk(area51_game.vpk AREA51GAM eboot_game.bin
  VERSION ${VITA_VERSION}
  NAME "Area51"
  ${VITA_SCE_SYS_FILES}
  # The button icons, made by icons/make_icons.py; opened by io_device_dvd_vita.cpp
  FILE "${CMAKE_CURRENT_SOURCE_DIR}/icons/VITA.DFS" "VITA.DFS"
  FILE "${CMAKE_CURRENT_SOURCE_DIR}/icons/VITA.000" "VITA.000"
)
