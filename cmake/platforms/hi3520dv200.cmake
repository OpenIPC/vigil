# Hi3520DV200 NVR and DVR: network cameras decoded, and a DVR board's
# analog cameras (a Nextchip decoder chip -> VI, vigil's AFE driving the
# chip) shown in the HDMI tiles and encoded to H.264 for recording, both
# at once. UI on hifb.
# Toolchain + MPP: the OpenIPC hi3520dv200 SDK toolchain (musl), whose
# sdk/include and sdk/lib carry MPP V2.0.5.1 (openipc/firmware#2108, #2120)
# and libglibc-compat-static.a (#2110/#2119).
# -DHI3520DV200_TOOLCHAIN_SDK=… wins; otherwise the environment, also on a re-run after a
# configure that failed for want of it (the cache then holds "").
set(HI3520DV200_TOOLCHAIN_SDK "" CACHE PATH "OpenIPC hi3520dv200 toolchain root (sdk/include, sdk/lib)")
if(NOT HI3520DV200_TOOLCHAIN_SDK AND NOT "$ENV{HI3520DV200_TOOLCHAIN_SDK}" STREQUAL "")
  set(HI3520DV200_TOOLCHAIN_SDK "$ENV{HI3520DV200_TOOLCHAIN_SDK}" CACHE PATH "OpenIPC hi3520dv200 toolchain root (sdk/include, sdk/lib)" FORCE)
endif()
if(NOT EXISTS "${HI3520DV200_TOOLCHAIN_SDK}/sdk/include/mpi_vi.h")
  message(FATAL_ERROR "set HI3520DV200_TOOLCHAIN_SDK to the OpenIPC hi3520dv200 toolchain root "
                      "(the directory holding sdk/include); now '${HI3520DV200_TOOLCHAIN_SDK}'")
endif()

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(_hi ${CMAKE_SOURCE_DIR}/src/platform/hisilicon)
set(VIGIL_PLATFORM_SOURCES
  ${_hi}/common/hi_display.c
  ${_hi}/common/hal_ui_hifb.c
  ${_hi}/common/hi_pic.c
  ${_hi}/common/hi_mmz.c
  ${_hi}/common/hi_tlv320aic31.c
  ${_hi}/hi3520dv200/hal_hi3520dv200.c
  ${_hi}/hi3520dv200/hi_video_pipe.c
  ${_hi}/hi3520dv200/venc_reader.c
  ${_hi}/hi3520dv200/hi_dvr_plan.c
  ${_hi}/hi3520dv200/hi_zero.c)
set(VIGIL_PLATFORM_INCLUDES ${HI3520DV200_TOOLCHAIN_SDK}/sdk/include ${_hi}/common ${_hi}/hi3520dv200
    ${CMAKE_SOURCE_DIR}/src/platform/afe)
# The analog decoder chips through vigil's own front end (docs/afe.md).
set(VIGIL_PLATFORM_AFE ON)
set(VIGIL_PLATFORM_DEFS VG_HI3520DV200)
# libmpi.so on this SoC is glibc-built. OpenIPC's glibc-compat supplies what
# it needs from a musl process: the static shim its mmap entry points,
# exported from vigild; libglibc-compat.so its __xstat with glibc's 88-byte
# struct stat, which has to come before libc in load order (musl's own
# __xstat writes a larger struct, overran libmpi's buffer and gave
# HI_MPI_VDEC_CreateChn a garbage channel number).
set(_sdk ${HI3520DV200_TOOLCHAIN_SDK}/sdk/lib)
# libmpi.so needs the SDK's JPEG and audio libraries at run time (its
# DT_NEEDED does not name them): named here so the dynamic linker loads them,
# or every MPI call fails to relocate at start.
set(VIGIL_PLATFORM_LIBS
  -L${_sdk} -Wl,--no-as-needed -lglibc-compat -Wl,--as-needed
  -lmpi -lhdmi -ljpeg -lVoiceEngine -lresampler -laec -lanr -lvqev2
  -Wl,--unresolved-symbols=ignore-in-shared-libs
  -Wl,-u,mmap -Wl,-u,mmap64 -lglibc-compat-static
  -Wl,--export-dynamic-symbol=mmap -Wl,--export-dynamic-symbol=mmap64
  # musl gives a thread 128 KiB of stack unless the executable asks for
  # more (PT_GNU_STACK, read at start); glibc gives 8 MiB. The API's
  # handlers copy the configuration (vigil_config_t, ~77 KB) onto theirs,
  # and a PUT of display overflowed a civetweb worker's stack. 1 MiB each;
  # only the pages a thread touches are used.
  -Wl,-z,stack-size=1048576 m)
# What has run on a board: docs/platforms/hisilicon.md, "Verified".

function(vigil_platform_extras)
  add_executable(fbtest ${CMAKE_SOURCE_DIR}/tools/fbtest/fbtest.c ${_hi}/common/hi_display.c)
  target_include_directories(fbtest PRIVATE ${VIGIL_PLATFORM_INCLUDES})
  target_compile_definitions(fbtest PRIVATE ${VIGIL_PLATFORM_DEFS})
  target_link_libraries(fbtest PRIVATE ${VIGIL_PLATFORM_LIBS})
endfunction()
