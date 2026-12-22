# The cameras' sound through ALSA (src/platform/alsa, libasound), for the
# platforms whose HDMI/DP sound is an ALSA card. A platform sets
# _alsa_required ON (rockchip, intel: their HDMI sound, so a build without
# libasound stops here) or leaves it OFF (generic: used when found and
# VIGIL_ALSA is on, the build otherwise as dependency-free as before).
# Sets VIGIL_HAVE_ALSA and adds to VIGIL_PLATFORM_SOURCES / _INCLUDES /
# _LIBS / _DEFS.
option(VIGIL_ALSA "Play the cameras' sound through ALSA (libasound) where the platform can" ON)
if(VIGIL_ALSA OR _alsa_required)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    if(_alsa_required)
      pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
    else()
      pkg_check_modules(ALSA QUIET IMPORTED_TARGET alsa)
    endif()
  elseif(_alsa_required)
    message(FATAL_ERROR "ALSA: pkg-config is needed to find libasound (libasound2-dev)")
  endif()
endif()
set(VIGIL_HAVE_ALSA OFF)
if(ALSA_FOUND AND (VIGIL_ALSA OR _alsa_required))
  set(VIGIL_HAVE_ALSA ON)
  set(_alsa ${CMAKE_SOURCE_DIR}/src/platform/alsa)
  list(APPEND VIGIL_PLATFORM_SOURCES ${_alsa}/alsa_out.c ${_alsa}/alsa_pick.c)
  list(APPEND VIGIL_PLATFORM_INCLUDES ${_alsa} ${ALSA_INCLUDE_DIRS})
  list(APPEND VIGIL_PLATFORM_LIBS PkgConfig::ALSA)
  list(APPEND VIGIL_PLATFORM_DEFS VIGIL_HAVE_ALSA)
  message(STATUS "Sound output: ALSA ${ALSA_VERSION}")
else()
  message(STATUS "Sound output: none (no ALSA: libasound2-dev, or VIGIL_ALSA off)")
endif()
