# Novatek NVR/DVR SoCs: NA51068 (NT98321, NT98323) and NA51103 (NT98331,
# NT98332). Network cameras decoded into HDMI tiles through HDAL
# (videodec -> videoproc -> videoout), the UI on the GUI plane /dev/fb1;
# on NA51068 DVRs the analog inputs (videocap -> videoproc -> videoout,
# videocap -> videoenc), their decoder chips through vigil's own front end.
# Kernel modules: the open modules of OpenIPC/opennovatek (both families;
# OpenIPC firmware's opennovatek package), loaded by load_novatek; on
# NA51068 the boards' own NT9832x modules with the SDK's library still do.
#
#   NOVATEK_HDAL_INCLUDE_DIR  hdal.h and the hd_*.h headers matching the
#                             library (NA51103's and NA51068's differ, e.g.
#                             HD_VIDEOOUT_MAX_IN 128 against 32)
#   NOVATEK_HDAL_LIB          libhdal.a or libhdal.so: the open libhdal
#                             (opennovatek libraries/hdal, built with the
#                             board's CHIPARCH: na51103 or na51068), or the
#                             NT9832x SDK's static libhdal.a
#   NOVATEK_VOS_LIB           the SDK's libvos.a where its libhdal needs it
#                             (NA51068's); empty for the open libhdal
# Each takes -D… first, otherwise the environment.
set(_doc "Novatek HDAL: see cmake/platforms/novatek.cmake")
foreach(_v NOVATEK_HDAL_INCLUDE_DIR NOVATEK_HDAL_LIB NOVATEK_VOS_LIB)
  set(${_v} "" CACHE STRING "${_doc}")
  if(NOT ${_v} AND NOT "$ENV{${_v}}" STREQUAL "")
    set(${_v} "$ENV{${_v}}" CACHE STRING "${_doc}" FORCE)
  endif()
endforeach()
if(NOT EXISTS "${NOVATEK_HDAL_INCLUDE_DIR}/hdal.h" OR NOT EXISTS "${NOVATEK_HDAL_LIB}")
  message(FATAL_ERROR "NOVATEK_HDAL_INCLUDE_DIR must hold hdal.h and NOVATEK_HDAL_LIB name libhdal; now "
                      "'${NOVATEK_HDAL_INCLUDE_DIR}' and '${NOVATEK_HDAL_LIB}'")
endif()

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)        # the GUI plane is ARGB8888
set(_nt ${CMAKE_SOURCE_DIR}/src/platform/novatek)
set(VIGIL_PLATFORM_SOURCES ${_nt}/hal_novatek.c ${_nt}/hal_ui_nvtfb.c ${_nt}/nvt_detect.c
  ${_nt}/nvt_face.c ${_nt}/nvt_net.c ${_nt}/nvt_cap.c ${_nt}/nvt_tv.c ${_nt}/nvt_lpr.c ${_nt}/nvt_mem.c
  ${_nt}/nvt_audio.c ${_nt}/nvt_audio_pcm.c
  ${CMAKE_SOURCE_DIR}/src/platform/afe/afe_host.c)
set(VIGIL_PLATFORM_DETECT ON)
set(VIGIL_PLATFORM_LPR ON)        # nvt_lpr.c: plates on the same engine
set(VIGIL_PLATFORM_INCLUDES ${NOVATEK_HDAL_INCLUDE_DIR} ${_nt} ${CMAKE_SOURCE_DIR}/src/platform/afe)
# The analog decoder chips through vigil's own front end (docs/afe.md).
set(VIGIL_PLATFORM_AFE ON)
set(VIGIL_PLATFORM_LIBS ${NOVATEK_HDAL_LIB})
if(NOVATEK_VOS_LIB)
  list(APPEND VIGIL_PLATFORM_LIBS ${NOVATEK_VOS_LIB})
endif()

# NEON on NA51068: every part (NT98321, NT98323) is a Cortex-A9 with NEON
# and VFPv3-D32 (/proc/cpuinfo: neon vfpv3 vfpd32), but OpenIPC's
# toolchain for them is configured -mfpu=vfpv3, so nothing uses NEON.
# -mfpu=neon keeps the hard-float ABI (the same registers), so it links
# with the firmware's libraries. Only a 32-bit hard-float toolchain that
# lacks NEON gets it (NA51103 is a Cortex-A53, NEON in every mode). The
# processor's name is "arm" from cross.cmake but "armv7l" from
# Buildroot's toolchain file (the firmware's build), so any arm*; the
# test program is the real guard.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm")
  include(CheckCSourceCompiles)
  check_c_source_compiles("
#if !defined(__ARM_PCS_VFP) || defined(__ARM_NEON)
#error hard-float without NEON only
#endif
int main(void) { return 0; }" VIGIL_NVT_ADD_NEON)
  if(VIGIL_NVT_ADD_NEON)
    string(APPEND CMAKE_C_FLAGS " -mfpu=neon -mfloat-abi=hard")
    message(STATUS "novatek: NEON on (-mfpu=neon -mfloat-abi=hard)")
  endif()
endif()
