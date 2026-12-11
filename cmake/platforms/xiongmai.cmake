# Xiongmai NVRs (XM8536D) on OpenIPC with openxiongmai's open modules:
# open_vo (HDMI and VGA), open_i2s (sound), open_mmz. No library to link:
# the drivers are called directly.
set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(_xm ${CMAKE_SOURCE_DIR}/src/platform/xiongmai)
set(_drm ${CMAKE_SOURCE_DIR}/src/platform/drm)
set(VIGIL_PLATFORM_SOURCES
  ${_xm}/hal_xiongmai.c
  ${_xm}/vo_out.c
  ${_drm}/mosaic.c
  ${_drm}/ui_plane.c)
set(VIGIL_PLATFORM_INCLUDES ${_xm} ${_drm})
