# Ingenic A1 NVR SoCs (A1N, A1NT, A1X, A1L, A1A) on OpenIPC's kernel:
# openingenic's media library (lib/a1: the VC8000D decoder, the scaler, the
# JPEG encoder), the ingenic-vde DRM driver with a hardware window per tile,
# LVGL UI on its ARGB plane. The firmware's staging has all of them:
# a1media.h and liba1media, libdrm, alsa-lib.
find_package(PkgConfig REQUIRED)
pkg_check_modules(DRM REQUIRED IMPORTED_TARGET libdrm)
find_path(A1MEDIA_INCLUDE_DIR a1media.h REQUIRED)
find_library(A1MEDIA_LIBRARY a1media REQUIRED)

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(_a1 ${CMAKE_SOURCE_DIR}/src/platform/a1)
set(VIGIL_PLATFORM_SOURCES
  ${_a1}/hal_a1.c
  ${_a1}/hal_ui_a1.c
  ${_a1}/vde_out.c)
set(VIGIL_PLATFORM_INCLUDES ${_a1} ${A1MEDIA_INCLUDE_DIR} ${DRM_INCLUDE_DIRS})
# 64-bit atomics are library calls on this 32-bit MIPS.
set(VIGIL_PLATFORM_LIBS ${A1MEDIA_LIBRARY} PkgConfig::DRM atomic)
set(_alsa_required ON)
include(${CMAKE_SOURCE_DIR}/cmake/alsa.cmake)
