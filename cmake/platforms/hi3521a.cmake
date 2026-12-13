# Hi3521A and Hi3520DV300 (one die): network cameras decoded into the HDMI
# and VGA tiles (VDEC -> VPSS -> VO), and a DVR board's analog cameras (a
# Nextchip decoder chip -> VI, vigil's AFE driving the chip over
# /dev/i2c-0) shown and encoded to H.264. UI on hifb in ARGB8888, the
# pointer on the cursor layer. The shared HAL is common/hal_hi_mpp.c; what
# is this SoC's is hi3521a/ (hi_soc.h, the plan, the capture pipeline).
#
# The MPP from Hi3521A_SDK_V1.0.5.0, linked statically: its shared
# libraries are built against uClibc only and do not load on OpenIPC's
# glibc image (what libmpi.a takes from the C library links against glibc;
# struct stat is the same 88 bytes on ARM). Two ways to give it:
#   HI3521A_SDK=<sdk root>           mpp/include and mpp/lib/*.a
#   HI3521A_INCLUDE_DIR + HI3521A_LIB_DIR
#                                    the headers (openhisilicon's
#                                    kernel/include/hi3521a) and a directory
#                                    with the same static archives (the
#                                    firmware's hisilicon-osdrv-hi3521a)
# HI3521A_MODEL: hi3521a (default) or hi3520dv300; vigild cannot tell them
# apart (one SC_SYSID), and the Hi3520DV300 has half the VI ports and a
# slower codec (hi3521a/hi3521a_plan.c).
# Each variable takes -D… first, otherwise the environment.
set(_doc "Hi3521A MPP: see cmake/platforms/hi3521a.cmake")
foreach(_v HI3521A_SDK HI3521A_INCLUDE_DIR HI3521A_LIB_DIR)
  set(${_v} "" CACHE PATH "${_doc}")
  if(NOT ${_v} AND NOT "$ENV{${_v}}" STREQUAL "")
    set(${_v} "$ENV{${_v}}" CACHE PATH "${_doc}" FORCE)
  endif()
endforeach()
set(HI3521A_MODEL "hi3521a" CACHE STRING "hi3521a or hi3520dv300")
set_property(CACHE HI3521A_MODEL PROPERTY STRINGS hi3521a hi3520dv300)

if(HI3521A_SDK)
  set(_inc ${HI3521A_SDK}/mpp/include)
  set(_lib ${HI3521A_SDK}/mpp/lib)
else()
  set(_inc ${HI3521A_INCLUDE_DIR})
  set(_lib ${HI3521A_LIB_DIR})
endif()
if(NOT EXISTS "${_inc}/mpi_vdec.h" OR NOT EXISTS "${_lib}/libmpi.a")
  message(FATAL_ERROR "set HI3521A_SDK to the Hi3521A_SDK_V1.0.5.0 root (mpp/include, mpp/lib), or "
                      "HI3521A_INCLUDE_DIR (mpi_vdec.h) and HI3521A_LIB_DIR (libmpi.a); now "
                      "'${_inc}' and '${_lib}'")
endif()
# libmpi.a references libjpeg and, through its audio adapter, the voice
# codecs (the SDK's MPI_LIBS + AUDIO_LIBA).
set(VIGIL_PLATFORM_LIBS
  -Wl,--start-group ${_lib}/libmpi.a ${_lib}/libhdmi.a ${_lib}/libjpeg.a
  ${_lib}/libVoiceEngine.a ${_lib}/libupvqe.a ${_lib}/libdnvqe.a -Wl,--end-group
  # The SDK's G.726 object has no .note.GNU-stack, which would make every
  # thread's stack executable; nothing in it needs that.
  -Wl,-z,noexecstack
  dl m)

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(_hi ${CMAKE_SOURCE_DIR}/src/platform/hisilicon)
set(VIGIL_PLATFORM_SOURCES
  ${_hi}/common/hi_display.c
  ${_hi}/common/hal_ui_hifb.c
  ${_hi}/common/hi_pic.c
  ${_hi}/common/hi_mmz.c
  ${_hi}/common/hi_tlv320aic31.c
  ${_hi}/common/hal_hi_mpp.c
  ${_hi}/common/hi_zero_mpp.c
  ${CMAKE_SOURCE_DIR}/src/platform/afe/afe_host.c
  ${_hi}/hi3521a/hi3521a_plan.c
  ${_hi}/hi3521a/hi3521a_pipe.c
  ${_hi}/hi3521a/hi3521a_venc.c)
set(VIGIL_PLATFORM_INCLUDES ${_inc} ${_hi}/common ${_hi}/hi3521a ${CMAKE_SOURCE_DIR}/src/platform/afe)
# The analog decoder chips through vigil's own front end (docs/afe.md).
set(VIGIL_PLATFORM_AFE ON)
set(VIGIL_PLATFORM_DEFS VG_HI3521A HI_CURSOR_FB="/dev/fb2")
if(HI3521A_MODEL STREQUAL "hi3520dv300")
  list(APPEND VIGIL_PLATFORM_DEFS HI3521A_MODEL_DV300)
elseif(NOT HI3521A_MODEL STREQUAL "hi3521a")
  message(FATAL_ERROR "HI3521A_MODEL is hi3521a or hi3520dv300, not '${HI3521A_MODEL}'")
endif()
# What has run: docs/platforms/hisilicon.md, "hi3521a".

function(vigil_platform_extras)
  add_executable(fbtest ${CMAKE_SOURCE_DIR}/tools/fbtest/fbtest.c ${_hi}/common/hi_display.c)
  target_include_directories(fbtest PRIVATE ${VIGIL_PLATFORM_INCLUDES})
  target_compile_definitions(fbtest PRIVATE ${VIGIL_PLATFORM_DEFS})
  target_link_libraries(fbtest PRIVATE ${VIGIL_PLATFORM_LIBS} Threads::Threads)
endfunction()
