# Hi3521DV100 and Hi3520DV400 (one die): network cameras decoded into the
# HDMI and VGA tiles (VDEC -> VPSS -> VO, H.264 and H.265), and a DVR
# board's analog cameras (a Nextchip decoder chip -> VI, vigil's AFE
# driving the chip over /dev/i2c-0) shown and encoded to H.264. UI on hifb
# in ARGB8888, the pointer on the cursor layer (/dev/fb3). The shared HAL
# is common/hal_hi_mpp.c; what is this SoC's is hi3521dv100/ (hi_soc.h,
# the plan, the capture pipeline).
#
# The MPP from Hi3521DV100_SDK_V2.0.4.0 (Linux 3.18, OSAL). Its shared
# libraries are glibc-built and the OpenIPC image is musl (the family's
# 3.18 kernel refuses the 4.9-built glibc toolchains), so vigild loads
# them through glibc-compat, as on hi3520dv200. Two directories:
#   HI3521DV100_INCLUDE_DIR   the SDK's mpp/include, or openhisilicon's
#                             kernel/include/hi3521dv100 (the same files).
#                             Not the toolchain's sdk/include: that one
#                             carries an older SDK's headers.
#   HI3521DV100_LIB_DIR       libmpi.so, libhdmi.so, libjpeg.so and the
#                             audio ones, with libglibc-compat.so and
#                             libglibc-compat-static.a: the OpenIPC
#                             hi3521dv100 toolchain's sdk/lib has them all.
# HI3521DV100_MODEL: hi3521dv100 (default) or hi3520dv400; the build says
# which, as hi3521a's does (the Hi3520DV400 has half the VI devices and,
# as estimated, half the codec: hi3521dv100/hi3521dv100_plan.c).
#
# hi3536cv100: the same die with no VI, an NVR of up to 32 channels, on
# its own MPP (Hi3536C_MPP_V1.0.4.0, the same headers but hi_defines.h:
# openhisilicon's kernel/include/hi3536cv100). Its SDK's libraries are
# uClibc-built static archives (libmpi.a, libhdmi.a, libjpeg.a and the
# audio ones in HI3521DV100_LIB_DIR), linked into vigild with the two
# calls whose ABI differs from musl's renamed to shims
# (hi3536cv100/uclibc_abi.c). hi_soc.h: hi3536cv100/.
# Each variable takes -D… first, otherwise the environment.
set(_doc "Hi3521DV100 MPP: see cmake/platforms/hi3521dv100.cmake")
foreach(_v HI3521DV100_INCLUDE_DIR HI3521DV100_LIB_DIR)
  set(${_v} "" CACHE PATH "${_doc}")
  if(NOT ${_v} AND NOT "$ENV{${_v}}" STREQUAL "")
    set(${_v} "$ENV{${_v}}" CACHE PATH "${_doc}" FORCE)
  endif()
endforeach()
set(HI3521DV100_MODEL "hi3521dv100" CACHE STRING "hi3521dv100, hi3520dv400 or hi3536cv100")
set_property(CACHE HI3521DV100_MODEL PROPERTY STRINGS hi3521dv100 hi3520dv400 hi3536cv100)

set(_inc ${HI3521DV100_INCLUDE_DIR})
set(_lib ${HI3521DV100_LIB_DIR})
set(_hi ${CMAKE_SOURCE_DIR}/src/platform/hisilicon)
if(HI3521DV100_MODEL STREQUAL "hi3536cv100")
  include(${CMAKE_CURRENT_LIST_DIR}/hi3536cv100.inc.cmake)
  return()
endif()
if(NOT EXISTS "${_inc}/mpi_vdec.h" OR NOT EXISTS "${_lib}/libmpi.so" OR NOT EXISTS "${_lib}/libglibc-compat.so")
  message(FATAL_ERROR "set HI3521DV100_INCLUDE_DIR (mpi_vdec.h of Hi3521DV100_SDK_V2.0.4.0) and "
                      "HI3521DV100_LIB_DIR (libmpi.so, libglibc-compat.so); now '${_inc}' and '${_lib}'")
endif()
# An older SDK's headers would build and then disagree with libmpi.so on
# the structures: this SDK's VENC channel has GOP attributes, which the
# Hi3520D MPP V2 headers (the toolchain's sdk/include) lack.
file(STRINGS "${_inc}/hi_comm_venc.h" _gop REGEX "VENC_GOP_ATTR_S[ \t]+stGopAttr")
if(NOT _gop)
  message(FATAL_ERROR "'${_inc}' is not Hi3521DV100_SDK_V2.0.4.0's headers (hi_comm_venc.h has no "
                      "stGopAttr)")
endif()

# As hi3520dv200.cmake: glibc-compat's shared part (its __xstat lays out
# glibc's 88-byte struct stat) before libc in load order, its static mmap
# shims exported from vigild; libmpi.so's own DT_NEEDED does not name the
# JPEG and audio libraries it calls, so they are named here.
set(VIGIL_PLATFORM_LIBS
  -L${_lib} -Wl,--no-as-needed -lglibc-compat -Wl,--as-needed
  -lmpi -lhdmi -ljpeg -lVoiceEngine -lupvqe -ldnvqe
  -Wl,--unresolved-symbols=ignore-in-shared-libs
  -Wl,-u,mmap -Wl,-u,mmap64 -lglibc-compat-static
  -Wl,--export-dynamic-symbol=mmap -Wl,--export-dynamic-symbol=mmap64
  # musl's 128 KiB thread stacks are too small for the API's handlers
  # (hi3520dv200.cmake).
  -Wl,-z,stack-size=1048576 m)

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(VIGIL_PLATFORM_SOURCES
  ${_hi}/common/hi_display.c
  ${_hi}/common/hal_ui_hifb.c
  ${_hi}/common/hi_pic.c
  ${_hi}/common/hi_mmz.c
  ${_hi}/common/hi_tlv320aic31.c
  ${_hi}/common/hal_hi_mpp.c
  ${_hi}/common/hi_zero_mpp.c
  ${CMAKE_SOURCE_DIR}/src/platform/afe/afe_host.c
  ${_hi}/hi3521dv100/hi3521dv100_plan.c
  ${_hi}/hi3521dv100/hi3521dv100_pipe.c
  ${_hi}/hi3521dv100/hi3521dv100_venc.c)
set(VIGIL_PLATFORM_INCLUDES ${_inc} ${_hi}/common ${_hi}/hi3521dv100 ${CMAKE_SOURCE_DIR}/src/platform/afe)
# The analog decoder chips through vigil's own front end (docs/afe.md).
set(VIGIL_PLATFORM_AFE ON)
# The cursor layer is /dev/fb3 (hal_ui_hifb.c's default).
set(VIGIL_PLATFORM_DEFS VG_HI3521DV100)
if(HI3521DV100_MODEL STREQUAL "hi3520dv400")
  list(APPEND VIGIL_PLATFORM_DEFS HI3521DV100_MODEL_DV400)
elseif(NOT HI3521DV100_MODEL STREQUAL "hi3521dv100")
  message(FATAL_ERROR "HI3521DV100_MODEL is hi3521dv100, hi3520dv400 or hi3536cv100, not '${HI3521DV100_MODEL}'")
endif()
# What has run: docs/platforms/hisilicon.md, "hi3521dv100".

function(vigil_platform_extras)
  add_executable(fbtest ${CMAKE_SOURCE_DIR}/tools/fbtest/fbtest.c ${_hi}/common/hi_display.c)
  target_include_directories(fbtest PRIVATE ${VIGIL_PLATFORM_INCLUDES})
  target_compile_definitions(fbtest PRIVATE ${VIGIL_PLATFORM_DEFS})
  target_link_libraries(fbtest PRIVATE ${VIGIL_PLATFORM_LIBS})
endfunction()
