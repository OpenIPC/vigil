# x86 boxes with an Intel iGPU (i915 or xe, the iHD VA-API driver): the
# GPU's decoder through libavcodec's vaapi hwaccel, VA-VPP to compose,
# DRM/KMS output, LVGL UI on an ARGB plane. Libraries from the
# distribution (pkg-config); docs/platforms/intel.md lists the packages.
find_package(PkgConfig REQUIRED)
pkg_check_modules(INTEL REQUIRED IMPORTED_TARGET libva libva-drm libdrm libavcodec libavutil)

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(_drm ${CMAKE_SOURCE_DIR}/src/platform/drm)
set(_x86 ${CMAKE_SOURCE_DIR}/src/platform/x86)
set(VIGIL_PLATFORM_SOURCES
  ${CMAKE_SOURCE_DIR}/src/platform/intel/hal_intel.c
  ${_x86}/av_dec.c
  ${_drm}/kms.c
  ${_drm}/mosaic.c
  ${_drm}/ui_plane.c)
set(VIGIL_PLATFORM_INCLUDES ${INTEL_INCLUDE_DIRS} ${_drm} ${_x86})
set(VIGIL_PLATFORM_LIBS PkgConfig::INTEL)
# The HDMI/DP sound (the HDA controller's HDMI devices) through ALSA.
set(_alsa_required ON)
include(${CMAKE_SOURCE_DIR}/cmake/alsa.cmake)
