include_guard(GLOBAL)
# LVGL (third_party/lvgl, v9.2.2) as a static library, configured by
# src/ui/lv_conf.h; the colour depth comes from the platform.
file(GLOB_RECURSE LVGL_SOURCES ${CMAKE_SOURCE_DIR}/third_party/lvgl/src/*.c)
if(NOT LVGL_SOURCES)
  message(FATAL_ERROR "third_party/lvgl is empty: git submodule update --init")
endif()
# The UI's fonts go in with LVGL, whose default font is one of them:
# Latin and Cyrillic always, the Chinese fallback (16 px, about 260 KB in
# the binary, 150 KB in an xz squashfs) unless VIGIL_UI_CJK is off.
option(VIGIL_UI_CJK "Chinese characters on the screen (a 16 px fallback font, about 150 KB of flash)" ON)
file(GLOB VIGIL_FONT_SOURCES ${CMAKE_SOURCE_DIR}/src/ui/fonts/vg_font_[0-9]*.c)
if(VIGIL_UI_CJK)
  file(GLOB VIGIL_CJK_SOURCES ${CMAKE_SOURCE_DIR}/src/ui/fonts/vg_font_cjk_*.c)
  list(APPEND VIGIL_FONT_SOURCES ${VIGIL_CJK_SOURCES})
endif()
add_library(lvgl STATIC ${LVGL_SOURCES} ${VIGIL_FONT_SOURCES})
set_source_files_properties(${VIGIL_FONT_SOURCES} PROPERTIES COMPILE_DEFINITIONS "VG_FONT_CJK=$<BOOL:${VIGIL_UI_CJK}>")
target_include_directories(lvgl PUBLIC ${CMAKE_SOURCE_DIR}/third_party/lvgl ${CMAKE_SOURCE_DIR}/src/ui)
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE LV_COLOR_DEPTH=${VIGIL_UI_COLOR_DEPTH}
                           ${VIGIL_LVGL_DEFS})
target_compile_options(lvgl PRIVATE -w)
