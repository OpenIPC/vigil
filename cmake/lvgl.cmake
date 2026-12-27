include_guard(GLOBAL)
# LVGL (third_party/lvgl, v9.2.2) as a static library, configured by
# src/ui/lv_conf.h; the colour depth comes from the platform.
file(GLOB_RECURSE LVGL_SOURCES ${CMAKE_SOURCE_DIR}/third_party/lvgl/src/*.c)
if(NOT LVGL_SOURCES)
  message(FATAL_ERROR "third_party/lvgl is empty: git submodule update --init")
endif()
# The UI's fonts go in with LVGL, whose default font is one of them:
# Latin and Cyrillic always, the Chinese fallbacks (16 px for names, 12, 14
# and 20 px with the menus' characters: about 440 KB in the binary, 260 KB in
# an xz squashfs) unless VIGIL_UI_CJK is off.
option(VIGIL_UI_CJK "Chinese characters on the screen (fallback fonts, about 260 KB of flash)" ON)
file(GLOB VIGIL_FONT_SOURCES ${CMAKE_SOURCE_DIR}/src/ui/fonts/vg_font_[0-9]*.c)
if(VIGIL_UI_CJK)
  file(GLOB VIGIL_CJK_SOURCES ${CMAKE_SOURCE_DIR}/src/ui/fonts/vg_font_cjk_*.c)
  list(APPEND VIGIL_FONT_SOURCES ${VIGIL_CJK_SOURCES})
endif()
# LVGL's NEON fills and blends (src/draw/sw/blend/neon, ARGB8888 and
# RGB565, assembly for 32-bit ARM): wherever the compiler targets NEON on
# AArch32 (the Cortex-A7 HiSilicons, SigmaStar, NA51068 with
# novatek.cmake's -mfpu=neon). LVGL 9.2 has none for AArch64; its C
# blends built -O3 there were no faster on a Cortex-A53 (they mix a pixel
# at a time through calls GCC does not vectorize), so AArch64 (NA51103,
# RK3588) gets vigil's own NEON ARGB8888 fills and blends instead
# (src/arch/lv_blend_neon64.c, as LVGL's custom assembly: lv_conf.h).
include(CheckCSourceCompiles)
check_c_source_compiles("
#if !defined(__ARM_NEON) || !defined(__arm__) || defined(__aarch64__)
#error AArch32 with NEON only
#endif
int main(void) { return 0; }" VIGIL_LVGL_NEON)
if(VIGIL_LVGL_NEON)
  enable_language(ASM)
  set(_neon ${CMAKE_SOURCE_DIR}/third_party/lvgl/src/draw/sw/blend/neon/lv_blend_neon.S)
  list(APPEND LVGL_SOURCES ${_neon})
  list(APPEND VIGIL_LVGL_DEFS LV_USE_DRAW_SW_ASM=1)    # LV_DRAW_SW_ASM_NEON
  # the C compiler's target (the float ABI, novatek.cmake's -mfpu) for the
  # assembler too, so the objects agree
  separate_arguments(_cflags UNIX_COMMAND "${CMAKE_C_FLAGS}")
  # and no executable stack: the .S has no .note.GNU-stack
  set_property(SOURCE ${_neon} APPEND PROPERTY COMPILE_OPTIONS ${_cflags} -Wa,--noexecstack)
  message(STATUS "LVGL: NEON blend assembly on")
endif()
check_c_source_compiles("
#if !defined(__ARM_NEON) || !defined(__aarch64__)
#error AArch64 only
#endif
int main(void) { return 0; }" VIGIL_LVGL_NEON64)
if(VIGIL_LVGL_NEON64)
  set(_neon64 ${CMAKE_SOURCE_DIR}/src/arch/lv_blend_neon64.c)
  list(APPEND LVGL_SOURCES ${_neon64})
  list(APPEND VIGIL_LVGL_DEFS VG_LV_BLEND_NEON64=1)
  set_property(SOURCE ${_neon64} APPEND PROPERTY COMPILE_OPTIONS -O2)
  message(STATUS "LVGL: AArch64 NEON ARGB8888 blends on")
endif()
add_library(lvgl STATIC ${LVGL_SOURCES} ${VIGIL_FONT_SOURCES})
set_source_files_properties(${VIGIL_FONT_SOURCES} PROPERTIES COMPILE_DEFINITIONS "VG_FONT_CJK=$<BOOL:${VIGIL_UI_CJK}>")
target_include_directories(lvgl PUBLIC ${CMAKE_SOURCE_DIR}/third_party/lvgl ${CMAKE_SOURCE_DIR}/src/ui)
if(VIGIL_LVGL_NEON64)
  target_include_directories(lvgl PUBLIC ${CMAKE_SOURCE_DIR}/src/arch)
endif()
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE LV_COLOR_DEPTH=${VIGIL_UI_COLOR_DEPTH}
                           ${VIGIL_LVGL_DEFS})
target_compile_options(lvgl PRIVATE -w)
