# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.16)
project(vigil LANGUAGES C)
include(cmake/version.cmake)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE MinSizeRel CACHE STRING "Build type" FORCE)
endif()

set(VIGIL_PLATFORM generic CACHE STRING "Target platform")
set_property(CACHE VIGIL_PLATFORM PROPERTY STRINGS generic hi3536dv100 hi3520dv200 hi3521a hi3521dv100 rockchip sigmastar intel xiongmai a1 fy01)
if(NOT EXISTS ${CMAKE_SOURCE_DIR}/cmake/platforms/${VIGIL_PLATFORM}.cmake)
  message(FATAL_ERROR "Unknown VIGIL_PLATFORM '${VIGIL_PLATFORM}'")
endif()

option(VIGIL_API "HTTP/WebSocket API (CivetWeb, docs/api.md)" ON)
include(CTest)                      # BUILD_TESTING

add_compile_options(-Wall -Wno-unused-function)
find_package(Threads REQUIRED)

# Windows (MinGW-w64): POSIX where it differs (src/compat/win32/vg_w32.h),
# put in front of every file of vigil's own through vigil_core; the
# third-party code has its own Windows support.
if(WIN32)
  # one .exe without MinGW's DLLs (winpthread, libgcc) beside it
  add_link_options(-static)
  add_library(vigil_compat STATIC src/compat/win32/compat.c)
  target_include_directories(vigil_compat PUBLIC src/compat/win32)
  target_compile_options(vigil_compat PUBLIC -include ${CMAKE_SOURCE_DIR}/src/compat/win32/vg_w32.h)
  target_link_libraries(vigil_compat PUBLIC ws2_32 iphlpapi bcrypt)
endif()

# cJSON (third_party/cJSON, MIT): the configuration file and the API's JSON.
if(NOT EXISTS ${CMAKE_SOURCE_DIR}/third_party/cJSON/cJSON.c)
  message(FATAL_ERROR "third_party/cJSON is empty: git submodule update --init")
endif()
add_library(cjson STATIC third_party/cJSON/cJSON.c)
target_include_directories(cjson PUBLIC third_party/cJSON)
target_link_libraries(cjson PUBLIC m)

# libyaml (MIT): the configuration file is YAML. OpenIPC images carry it
# (yaml-cli); on a host, libyaml-dev. pkg-config first; when cross compiling
# only when PKG_CONFIG_LIBDIR or PKG_CONFIG_SYSROOT_DIR point it at the
# target, since otherwise it describes the host's library. Otherwise
# a search, which cross.cmake points at the toolchain's sysroot (Buildroot's
# toolchain file at staging, with CMAKE_SYSROOT); or give
# -DLIBYAML_INCLUDE_DIR=… -DLIBYAML_LIBRARY=….
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND AND (NOT CMAKE_CROSSCOMPILING OR DEFINED ENV{PKG_CONFIG_LIBDIR}
                         OR DEFINED ENV{PKG_CONFIG_SYSROOT_DIR}))
  pkg_check_modules(LIBYAML QUIET IMPORTED_TARGET yaml-0.1)
endif()
add_library(vigil_yaml INTERFACE)
if(WIN32)
  target_compile_definitions(vigil_yaml INTERFACE YAML_DECLARE_STATIC)   # libyaml.a, not a DLL
endif()
if(TARGET PkgConfig::LIBYAML)
  target_link_libraries(vigil_yaml INTERFACE PkgConfig::LIBYAML)
else()
  find_path(LIBYAML_INCLUDE_DIR yaml.h)
  find_library(LIBYAML_LIBRARY NAMES yaml)
  if(NOT LIBYAML_INCLUDE_DIR OR NOT LIBYAML_LIBRARY)
    message(FATAL_ERROR "libyaml not found (yaml.h, libyaml): apt install libyaml-dev; when "
                        "cross compiling, the target's libyaml in the toolchain's sysroot, "
                        "-DCMAKE_FIND_ROOT_PATH=<staging>, or -DLIBYAML_INCLUDE_DIR=… -DLIBYAML_LIBRARY=…")
  endif()
  target_include_directories(vigil_yaml INTERFACE ${LIBYAML_INCLUDE_DIR})
  target_link_libraries(vigil_yaml INTERFACE ${LIBYAML_LIBRARY})
endif()

# libmbedcrypto (mbedTLS, Apache-2.0): AES-256-GCM for the passwords vigil
# keeps in its files (src/core/secret.c, docs/security.md). OpenIPC images
# carry it (mbedtls-openipc); on a host, libmbedtls-dev. Found as libyaml is.
if(PKG_CONFIG_FOUND AND (NOT CMAKE_CROSSCOMPILING OR DEFINED ENV{PKG_CONFIG_LIBDIR}
                         OR DEFINED ENV{PKG_CONFIG_SYSROOT_DIR}))
  pkg_check_modules(MBEDCRYPTO QUIET IMPORTED_TARGET mbedcrypto)
endif()
add_library(vigil_mbedcrypto INTERFACE)
# rtmps:// (docs/rtmp.md) through mbedTLS's TLS: libmbedtls and libmbedx509,
# the same package, optional. Linked before libmbedcrypto, which they need:
# a linker that drops a library nothing before it used (--as-needed) would
# otherwise leave TLS's crypto calls unresolved.
option(VIGIL_TLS "rtmps:// with mbedTLS (libmbedtls, libmbedx509), when found" ON)
set(VIGIL_HAVE_TLS OFF)
if(VIGIL_TLS)
  find_path(MBEDTLS_INCLUDE_DIR mbedtls/ssl.h)
  find_library(MBEDTLS_LIBRARY NAMES mbedtls)
  find_library(MBEDX509_LIBRARY NAMES mbedx509)
  if(MBEDTLS_INCLUDE_DIR AND MBEDTLS_LIBRARY AND MBEDX509_LIBRARY)
    target_include_directories(vigil_mbedcrypto INTERFACE ${MBEDTLS_INCLUDE_DIR})
    target_link_libraries(vigil_mbedcrypto INTERFACE ${MBEDTLS_LIBRARY} ${MBEDX509_LIBRARY})
    set(VIGIL_HAVE_TLS ON)
    message(STATUS "TLS (rtmps://): mbedTLS ${MBEDTLS_LIBRARY}")
  else()
    message(STATUS "TLS (rtmps://): off (no libmbedtls / libmbedx509)")
  endif()
endif()
if(TARGET PkgConfig::MBEDCRYPTO)
  target_link_libraries(vigil_mbedcrypto INTERFACE PkgConfig::MBEDCRYPTO)
else()
  find_path(MBEDCRYPTO_INCLUDE_DIR mbedtls/gcm.h)
  find_library(MBEDCRYPTO_LIBRARY NAMES mbedcrypto)
  if(NOT MBEDCRYPTO_INCLUDE_DIR OR NOT MBEDCRYPTO_LIBRARY)
    message(FATAL_ERROR "libmbedcrypto not found (mbedtls/gcm.h, libmbedcrypto): apt install libmbedtls-dev; "
                        "when cross compiling, the target's mbedTLS in the toolchain's sysroot, "
                        "-DCMAKE_FIND_ROOT_PATH=<staging>, or -DMBEDCRYPTO_INCLUDE_DIR=… -DMBEDCRYPTO_LIBRARY=…")
  endif()
  target_include_directories(vigil_mbedcrypto INTERFACE ${MBEDCRYPTO_INCLUDE_DIR})
  target_link_libraries(vigil_mbedcrypto INTERFACE ${MBEDCRYPTO_LIBRARY})
endif()

# ---- arch: what the core asks of the OS beyond POSIX (src/arch) --------------
# Declarations in src/arch/*.h, one implementation per OS, so the core keeps
# no #ifdef: thread names (vg_thread.h), the recorder's vectored writes
# (vg_io.h), waits by the steady clock (vg_wait.h, one per C library), freed
# memory given back (vg_mem.h, likewise).
include(CheckSymbolExists)
set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
set(CMAKE_REQUIRED_LIBRARIES Threads::Threads)
check_symbol_exists(pthread_cond_clockwait pthread.h VIGIL_HAVE_COND_CLOCKWAIT)
check_symbol_exists(malloc_trim malloc.h VIGIL_HAVE_MALLOC_TRIM)
unset(CMAKE_REQUIRED_DEFINITIONS)
unset(CMAKE_REQUIRED_LIBRARIES)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_library(vigil_arch STATIC src/arch/thread_linux.c src/arch/io_linux.c)
else()
  add_library(vigil_arch STATIC src/arch/thread_none.c src/arch/io_none.c)
endif()
if(VIGIL_HAVE_COND_CLOCKWAIT)
  target_sources(vigil_arch PRIVATE src/arch/wait_clock.c)
else()
  target_sources(vigil_arch PRIVATE src/arch/wait_timed.c)
endif()
if(VIGIL_HAVE_MALLOC_TRIM)
  target_sources(vigil_arch PRIVATE src/arch/mem_trim.c)
else()
  target_sources(vigil_arch PRIVATE src/arch/mem_none.c)
endif()
target_include_directories(vigil_arch PUBLIC src/arch)
target_link_libraries(vigil_arch PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(vigil_arch PUBLIC vigil_compat)
endif()

# ---- core: hardware-agnostic, builds and tests on any host ------------------
add_library(vigil_core STATIC
  src/core/activity.c
  src/core/ai_events.c
  src/core/det_box.c
  src/core/loiter.c
  src/core/day_sum.c
  src/core/lost.c
  src/core/lost_job.c
  src/core/face_emb.c
  src/core/log.c
  src/core/ai_img.c
  src/core/ai_push.c
  src/core/samples.c
  src/core/alarm.c
  src/core/alarm_src.c
  src/core/alarm_feed.c
  src/core/aspect.c
  src/core/view_tiles.c
  src/core/autoreboot.c
  src/core/cam_events.c
  src/core/au_blk.c
  src/core/au_norm.c
  src/core/audio_dec.c
  src/core/audio_enc.c
  src/core/audio_fmt.c
  src/core/audio_out.c
  src/core/bak_jobs.c
  src/core/bak_rec.c
  src/core/cam_maint.c
  src/core/cam_maint_dahua.c
  src/core/cam_maint_netip.c
  src/core/camset.c
  src/core/camset_enc.c
  src/core/link_late.c
  src/core/qr.c
  src/core/camset_netip.c
  src/core/camset_dahua.c
  src/core/camset_onvif.c
  src/core/cam_addr.c
  src/core/channel.c
  src/core/config.c
  src/core/config_schema.c
  src/core/detect.c
  src/core/cam_io.c
  src/core/detect_netip.c
  src/core/detect_dahua.c
  src/core/detect_onvif.c
  src/core/disc_ops.c
  src/core/disc_proto.c
  src/core/discovery.c
  src/core/events.c
  src/core/ftp.c
  src/core/gop_cache.c
  src/core/health.c
  src/core/link_stats.c
  src/core/logbook.c
  src/core/logs.c
  src/core/md5.c
  src/core/mem_budget.c
  src/core/view_mem.c
  src/core/nvr_budget.c
  src/core/live_order.c
  src/core/mp4.c
  src/core/nas_up.c
  src/core/net.c
  src/core/lldp.c
  src/core/hook_tmpl.c
  src/core/netip_ctl.c
  src/core/dahua_ctl.c
  src/core/dahua_proto.c
  src/core/hik_isapi.c
  src/core/hik_xml.c
  src/core/camset_hik.c
  src/core/detect_hik.c
  src/core/cam_maint_hik.c
  src/core/hik_proto.c
  src/core/key_req.c
  src/core/netip_crypt.c
  src/core/netip_proto.c
  src/core/overscan.c
  src/core/analog.c
  src/core/pic_room.c
  src/core/picture.c
  src/core/plate.c
  src/core/yolo.c
  src/core/models.c
  src/core/yunet.c
  src/core/recdet.c
  src/core/detgate.c
  src/core/recdet_cfg.c
  src/core/recdet_key.c
  src/core/plate_majestic.c
  src/core/plate_onvif.c
  src/core/onvif_events.c
  src/core/onvif_time.c
  src/core/ptz.c
  src/core/ptz_netip.c
  src/core/ptz_dahua.c
  src/core/ptz_hik.c
  src/core/ptz_onvif.c
  src/core/onvif_proto.c
  src/core/qos.c
  src/core/schema.c
  src/core/schema_yaml.c
  src/core/secret.c
  src/core/sha1.c
  src/core/rec_fmt.c
  src/core/zip_out.c
  src/core/rec_place.c
  src/core/rec_pool.c
  src/core/rec_read.c
  src/core/lapse.c
  src/core/rec_ids.c
  src/core/chmode.c
  src/core/config_mode.c
  src/core/rec_replay.c
  src/core/playback.c
  src/core/rec_pre.c
  src/core/rec_sched.c
  src/core/resample.c
  src/core/aac_enc.c
  src/core/hls.c
  src/core/rtmp_client.c
  src/core/rtmp_proto.c
  src/core/rtmp_push.c
  src/core/vg_conn.c
  src/core/rec_store.c
  src/core/rec_depth.c
  src/core/seg_writer.c
  src/core/snap_cam.c
  src/core/ev_ram.c
  src/core/snap_store.c
  src/core/snap_where.c
  src/core/stream_tap.c
  src/core/zero_stream.c
  src/core/talk.c
  src/core/talk_netip.c
  src/core/talk_rtsp.c
  src/core/tar.c
  src/core/vg_random.c
  src/core/sps.c
  src/core/h264_hdr.c
  src/core/h265_hdr.c
  src/core/source/av_sync.c
  src/core/source/rtp_audio.c
  src/core/source/rtp_depay.c
  src/core/source/rtsp_client.c
  src/core/source/source.c
  src/core/source/source_capture.c
  src/core/source/source_netip.c
  src/core/source/source_dahua.c
  src/core/source/source_hik.c
  src/core/source/source_hls.c
  src/core/source/source_rtmp.c
  src/core/source/source_rtsp.c)
target_include_directories(vigil_core PUBLIC src/core src/core/source src/hal)
target_link_libraries(vigil_core PUBLIC vigil_arch cjson vigil_yaml vigil_mbedcrypto Threads::Threads m)
if(WIN32)
  target_link_libraries(vigil_core PUBLIC vigil_compat)
endif()

# The cameras' sound on the HDMI output: G.711 always; AAC with faad2
# (GPL-2.0-or-later, as vigil's GPL-3.0-or-later allows) and Opus with
# libopus (BSD) when they are found, each optional (src/core/audio_dec.h).
# fdk-aac is not used: its licence is not GPL-compatible.
option(VIGIL_AAC "Decode AAC (faad2) for the HDMI output, when found" ON)
option(VIGIL_OPUS "Decode Opus (libopus) for the HDMI output, when found" ON)
if(VIGIL_AAC)
  find_path(FAAD2_INCLUDE_DIR neaacdec.h)
  find_library(FAAD2_LIBRARY NAMES faad)
  if(FAAD2_INCLUDE_DIR AND FAAD2_LIBRARY)
    target_include_directories(vigil_core PRIVATE ${FAAD2_INCLUDE_DIR})
    target_link_libraries(vigil_core PUBLIC ${FAAD2_LIBRARY})
    target_compile_definitions(vigil_core PRIVATE VIGIL_HAVE_FAAD2)
    message(STATUS "AAC decoding: faad2 ${FAAD2_LIBRARY}")
  else()
    message(STATUS "AAC decoding: off (no faad2: neaacdec.h, libfaad)")
  endif()
endif()
if(VIGIL_OPUS)
  find_path(OPUS_INCLUDE_DIR opus/opus.h)
  find_library(OPUS_LIBRARY NAMES opus)
  if(OPUS_INCLUDE_DIR AND OPUS_LIBRARY)
    target_include_directories(vigil_core PRIVATE ${OPUS_INCLUDE_DIR})
    target_link_libraries(vigil_core PUBLIC ${OPUS_LIBRARY})
    target_compile_definitions(vigil_core PRIVATE VIGIL_HAVE_OPUS)
    message(STATUS "Opus decoding: libopus ${OPUS_LIBRARY}")
  else()
    message(STATUS "Opus decoding: off (no libopus: opus/opus.h, libopus)")
  endif()
endif()

# RTMP (docs/rtmp.md): AAC encoding for the pushes through vo-aacenc
# (Apache-2.0), optional: without it a camera's G.711 goes as silence.
# (rtmps://'s TLS is found with libmbedcrypto, above.)
option(VIGIL_VOAAC "Encode AAC (vo-aacenc) for the RTMP pushes, when found" ON)
if(VIGIL_HAVE_TLS)
  target_compile_definitions(vigil_core PRIVATE VIGIL_HAVE_TLS)
endif()
if(VIGIL_VOAAC)
  find_path(VOAAC_INCLUDE_DIR vo-aacenc/voAAC.h)
  find_library(VOAAC_LIBRARY NAMES vo-aacenc)
  if(VOAAC_INCLUDE_DIR AND VOAAC_LIBRARY)
    target_include_directories(vigil_core PRIVATE ${VOAAC_INCLUDE_DIR})
    target_link_libraries(vigil_core PUBLIC ${VOAAC_LIBRARY})
    target_compile_definitions(vigil_core PRIVATE VIGIL_HAVE_VOAAC)
    message(STATUS "AAC encoding (RTMP): vo-aacenc ${VOAAC_LIBRARY}")
  else()
    message(STATUS "AAC encoding (RTMP): off (no vo-aacenc: vo-aacenc/voAAC.h, libvo-aacenc)")
  endif()
endif()

# ---- sys: looking after the system vigild runs on (src/sys, Linux) ------------
# Network, time, host name, disks, network storage, mail: OS work the
# management pages do, kept out of the POSIX-only core. Every file and
# command goes through src/sys/sys.h, so the tests run it on a fake root.
if(NOT WIN32)
add_library(vigil_sys STATIC
  src/sys/mgmt.c
  src/sys/mgmt_alias.c
  src/sys/mgmt_backup.c
  src/sys/mgmt_fw.c
  src/sys/mgmt_models.c
  src/sys/mgmt_p2p.c
  src/sys/mgmt_plugin.c
  src/sys/mgmt_lldp.c
  src/sys/mgmt_reboot.c
  src/sys/mgmt_mode.c
  src/sys/wdog.c
  src/sys/sys.c
  src/sys/sys_ata.c
  src/sys/sys_gpio.c
  src/sys/sys_net.c
  src/sys/sys_alias.c
  src/sys/sys_curl.c
  src/sys/samples_relay.c
  src/sys/sys_disk.c
  src/sys/sys_fwup.c
  src/sys/sys_log.c
  src/sys/sys_nas.c
  src/sys/sys_raid.c
  src/sys/sys_scan.c
  src/sys/sys_smart.c
  src/sys/sys_stat.c
  src/sys/sys_time.c)
target_include_directories(vigil_sys PUBLIC src/sys)
target_link_libraries(vigil_sys PUBLIC vigil_core)
target_compile_definitions(vigil_sys PRIVATE ${VIGIL_VERSION_DEFS})
endif()

# ---- lpr: reading licence plates around a platform's networks ----------------
# (docs/detection.md, "Licence plates"). Plain C, no SDK: built on every
# platform, so the host tests check it against the reference's numbers; a
# platform with a plate backend links it. Not on Windows, whose build is the
# core's alone (docs/windows.md).
if(NOT WIN32)
add_library(vigil_lpr STATIC
  src/platform/lpr/lpr.c
  src/platform/lpr/lpr_head.c
  src/platform/lpr/lpr_model.c
  src/platform/lpr/lpr_run.c
  src/platform/lpr/track.c)
target_include_directories(vigil_lpr PUBLIC src/platform/lpr)
target_link_libraries(vigil_lpr PUBLIC vigil_core cjson m)
endif()

# ---- motion: the gate before a detection look (src/platform/motion/mgate.h)
# Plain C, no SDK: built on every platform, so the host tests check it; a
# platform with an engine links it.
add_library(vigil_motion STATIC src/platform/motion/mgate.c src/platform/motion/mblock.c)
target_include_directories(vigil_motion PUBLIC src/platform/motion)
target_link_libraries(vigil_motion PUBLIC m)

# ---- afe: a DVR board's analog video decoder chips (docs/afe.md) -------------
# Plain C and Linux I2C, no SDK: built on every platform, so the host tests
# drive it against a fake bus; afe_demo exercises it on a board.
add_library(vigil_afe STATIC
  src/platform/afe/afe.c
  src/platform/afe/afe_nvp_tables.c
  src/platform/afe/afe_nvp6114.c
  src/platform/afe/afe_nvp6114_seq.c
  src/platform/afe/afe_nvp6134.c
  src/platform/afe/afe_nvp6134_coax.c
  src/platform/afe/afe_nvp6134_seq.c
  src/platform/afe/afe_nvp6158.c
  src/platform/afe/afe_nvp6158_seq.c
  src/platform/afe/afe_nvp19xx.c
  src/platform/afe/afe_nvp19xx_seq.c
  src/platform/afe/afe_nvp6124.c
  src/platform/afe/afe_nvp6124_seq.c
  src/platform/afe/afe_tp2823.c
  src/platform/afe/afe_tp2823_seq.c
  src/platform/afe/afe_tw286x.c
  src/platform/afe/afe_tw286x_seq.c
  src/platform/afe/afe_tp2802_seq.c
  src/platform/afe/afe_tp2825.c
  src/platform/afe/afe_tvp5150.c
  src/platform/afe/afe_tp2825_seq.c
  src/platform/afe/afe_tp_rk.c
  src/platform/afe/afe_tp_rk_seq.c
  src/platform/afe/afe_nvp1914.c
  src/platform/afe/afe_nvp1918.c
  # Nextchip's newer parts (docs/afe.md)
  src/platform/afe/afe_nvp6168.c
  src/platform/afe/afe_nvp6168_seq.c
  src/platform/afe/afe_nvp6188.c
  src/platform/afe/afe_nvp6188_seq.c
  src/platform/afe/afe_jaguar1.c
  src/platform/afe/afe_jaguar1_seq.c
  src/platform/afe/afe_plan.c)
target_include_directories(vigil_afe PUBLIC src/platform/afe)
# Linux's I2C buses (a DVR board's): not on Windows, where no board is
if(NOT WIN32)
  target_sources(vigil_afe PRIVATE src/platform/afe/afe_i2c_linux.c)
  add_executable(afe_demo tools/afe_demo/afe_demo.c)
  target_link_libraries(afe_demo PRIVATE vigil_afe)
else()
  target_sources(vigil_afe PRIVATE src/platform/afe/afe_i2c_none.c)
endif()

# Windows so far: the core and its unit tests, through src/compat/win32
# (docs/windows.md). vigild, its system layer, the UI and the API come in
# later steps. Cross-built, the tests run under CMAKE_CROSSCOMPILING_EMULATOR
# (wine); they are built without one too.
if(WIN32)
  if(BUILD_TESTING)
    add_subdirectory(tests)
  endif()
  return()
endif()

# ---- platform: sets VIGIL_PLATFORM_SOURCES / _LIBS / _DEFS, VIGIL_HAS_UI,
# VIGIL_PLATFORM_AFE (it drives analog decoder chips: vigild links vigil_afe),
# VIGIL_PLATFORM_LPR (its detection reads plates: vigild links vigil_lpr)
set(VIGIL_HAS_UI OFF)
set(VIGIL_PLATFORM_AFE OFF)
set(VIGIL_PLATFORM_LPR OFF)
set(VIGIL_PLATFORM_DETECT OFF)
set(VIGIL_UI_COLOR_DEPTH 32)
include(cmake/platforms/${VIGIL_PLATFORM}.cmake)
# The recorder's own detection (hal_detect.h): a platform with an engine
# sets VIGIL_PLATFORM_DETECT and brings its own; the rest detect nothing.
if(NOT VIGIL_PLATFORM_DETECT)
  list(APPEND VIGIL_PLATFORM_SOURCES ${CMAKE_SOURCE_DIR}/src/platform/hal_detect_none.c)
endif()

# Pictures as every platform's decoders and scalers hand them out
# (semi-planar 4:2:0) into hal_pic_t, and the UI scaled into a display
# plane (px_scale.h): shared, SoC-neutral.
list(APPEND VIGIL_PLATFORM_SOURCES ${CMAKE_SOURCE_DIR}/src/platform/pic/sp420.c
  ${CMAKE_SOURCE_DIR}/src/platform/pic/px_scale.c)
list(APPEND VIGIL_PLATFORM_INCLUDES ${CMAKE_SOURCE_DIR}/src/platform/pic)

add_library(vigil_platform OBJECT ${VIGIL_PLATFORM_SOURCES})
target_include_directories(vigil_platform PRIVATE src/core src/core/source src/hal src/arch ${VIGIL_PLATFORM_INCLUDES})
target_compile_definitions(vigil_platform PRIVATE ${VIGIL_PLATFORM_DEFS})
if(VIGIL_PLATFORM_LPR)
  target_include_directories(vigil_platform PRIVATE src/platform/lpr)
endif()
if(VIGIL_PLATFORM_DETECT)
  target_include_directories(vigil_platform PRIVATE src/platform/motion)
endif()

set(VIGILD_SOURCES src/app/main.c src/app/disp_api.c src/app/frontend_common.c src/app/buzzer.c src/app/snapshot.c src/app/rec_thumb.c src/app/lost_pic.c src/app/lost_src.c src/app/tile_motion.c src/app/telegram.c src/app/hooks.c src/app/jpeg_enc.c src/app/hw_jpeg.c
    src/app/talk_local.c src/app/ui_status_bridge.c src/app/status_json.c src/app/ui_mgmt.c
    src/app/cam_preview.c src/app/link_ping.c src/app/cam_tools.c)
# The languages (docs/i18n.md): i18n/strings.tsv's rows for the screen, a C
# array made with awk.
find_program(VIGIL_AWK NAMES awk gawk mawk)
if(NOT VIGIL_AWK)
  message(FATAL_ERROR "awk is needed on the build host (i18n/strings.tsv)")
endif()
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/ui_strings.c
                   COMMAND ${CMAKE_COMMAND} -DAWK=${VIGIL_AWK} -DTSV=${CMAKE_SOURCE_DIR}/i18n/strings.tsv
                           -DOUT=${CMAKE_BINARY_DIR}/ui_strings.c -P ${CMAKE_SOURCE_DIR}/cmake/i18n.cmake
                   DEPENDS ${CMAKE_SOURCE_DIR}/i18n/strings.tsv ${CMAKE_SOURCE_DIR}/cmake/i18n.cmake VERBATIM)
# The UI (src/ui: LVGL and hal_ui.h only) as a library: vigild links it on
# platforms with a display, the host build for its screenshot tests.
set(VIGIL_UI_SOURCES src/ui/ui_app.c src/ui/ui_notes.c src/ui/ui_backup.c src/ui/ui_cam_url.c src/ui/ui_channels.c src/ui/icons.c src/ui/ui_cursor.c src/ui/ui_form.c src/ui/ui_i18n.c src/ui/ui_lapse.c src/ui/ui_settings.c src/ui/ui_set_network.c src/ui/ui_set_p2p.c src/ui/ui_set_plugins.c src/ui/ui_set_rtmp.c src/ui/ui_set_storage.c src/ui/ui_set_maint.c src/ui/ui_set_mode.c src/ui/ui_set_raid.c src/ui/ui_set_fwup.c src/ui/ui_set_models.c
    src/ui/ui_set_system.c src/ui/ui_set_account.c src/ui/ui_set_display.c src/ui/ui_set_backup.c
    src/ui/ui_fmt.c src/ui/ui_layout.c src/ui/ui_live.c src/ui/ui_zoom.c src/ui/ui_logs.c src/ui/ui_menu.c src/ui/ui_osk.c src/ui/ui_play.c src/ui/ui_scale.c src/ui/ui_calendar.c src/ui/ui_ptz.c src/ui/ui_session.c src/ui/ui_status.c src/ui/ui_system.c src/ui/ui_theme.c src/ui/ui_week.c src/ui/ui_set_views.c src/ui/ui_alarm.c src/ui/ui_ai.c src/ui/ui_feed.c src/ui/ui_camset.c src/ui/ui_camset_all.c src/ui/ui_detect.c src/ui/ui_areas.c
    ${CMAKE_BINARY_DIR}/ui_strings.c)
if(VIGIL_HAS_UI OR (BUILD_TESTING AND (NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR)))
  include(cmake/lvgl.cmake)
  add_library(vigil_ui STATIC ${VIGIL_UI_SOURCES})
  target_include_directories(vigil_ui PUBLIC src/ui src/hal)
  target_link_libraries(vigil_ui PUBLIC lvgl)
  # Chinese is offered where its characters are built in
  set_source_files_properties(src/ui/ui_i18n.c PROPERTIES COMPILE_DEFINITIONS "VG_FONT_CJK=$<BOOL:${VIGIL_UI_CJK}>")
endif()
set(VIGIL_KVM_SOURCES src/app/kvm.c src/app/kvm_enc.c src/app/kvm_input.c)
# The code vigild runs per byte of video or per pixel is built for speed
# whatever the build type (the firmware builds -Os): the sources' packet
# parsing, au_norm, the GOP cache, the pre-record, the stream taps, the web
# live view, detection's decoders, the zero channel's pixel loops and JPEG
# encoder (jpeg_enc.c is in every vigild: snapshots), the platform's UI
# flush and scale (hal_ui_*.c, *_ui_scale.c) and LVGL's software drawing
# to the colour formats vigil's displays use. On an NT98321 this is
# +25 KB of code (0.7 % of vigild). Files whose per-AU work is a memcpy
# (the recorder, MP4, the NETIP and RTSP servers) stay -Os: -O2 made them
# 39 KB larger.
file(GLOB _hot_sources ${CMAKE_SOURCE_DIR}/src/core/source/*.c)
list(APPEND _hot_sources ${CMAKE_SOURCE_DIR}/src/app/kvm.c ${CMAKE_SOURCE_DIR}/src/app/kvm_enc.c
     ${CMAKE_SOURCE_DIR}/src/app/jpeg_enc.c)
foreach(_f au_blk au_norm gop_cache rec_pre stream_tap yolo yunet)
  list(APPEND _hot_sources ${CMAKE_SOURCE_DIR}/src/core/${_f}.c)
endforeach()
list(APPEND _hot_sources ${CMAKE_SOURCE_DIR}/src/api/web_live.c)
foreach(_f ${VIGIL_PLATFORM_SOURCES})
  if(_f MATCHES "/hal_ui_[^/]*\\.c$|_ui_scale\\.c$|/sp420\\.c$|/alsa_pick\\.c$")
    list(APPEND _hot_sources ${_f})
  endif()
endforeach()
foreach(_f ${LVGL_SOURCES})
  if(_f MATCHES "/src/draw/sw/|/src/misc/lv_color" AND NOT _f MATCHES "_to_(i1|l8|al88)\\.c$")
    list(APPEND _hot_sources ${_f})
  endif()
endforeach()
set_property(SOURCE ${_hot_sources} APPEND PROPERTY COMPILE_OPTIONS -O2)
if(VIGIL_HAS_UI)
  list(APPEND VIGILD_SOURCES src/app/frontend_ui.c src/app/ui_bridge.c src/app/ui_mode_bridge.c src/app/ui_logs_bridge.c src/app/ui_bak.c
       src/app/ui_play_bridge.c src/app/ui_ai_bridge.c src/app/ui_models_bridge.c src/app/ui_cam_bridge.c src/app/jpeg_dec.c
       src/app/input_evdev.c ${VIGIL_KVM_SOURCES})
  target_link_libraries(vigil_platform PRIVATE lvgl)
else()
  list(APPEND VIGILD_SOURCES src/app/frontend_headless.c src/ui/ui_layout.c src/app/kvm_none.c)
endif()

# ---- API: CivetWeb + crypt(3); -DVIGIL_API=OFF drops both --------------------
if(VIGIL_API)
  include(cmake/api.cmake)
else()
  list(APPEND VIGILD_SOURCES src/api/api_none.c)
endif()

add_executable(vigild ${VIGILD_SOURCES} $<TARGET_OBJECTS:vigil_platform>)
target_include_directories(vigild PRIVATE src/app src/api src/ui ${VIGIL_PLATFORM_INCLUDES})
target_compile_definitions(vigild PRIVATE ${VIGIL_PLATFORM_DEFS} ${VIGIL_VERSION_DEFS})
target_link_libraries(vigild PRIVATE vigil_sys vigil_core ${VIGIL_PLATFORM_LIBS})
if(VIGIL_PLATFORM_AFE)
  target_link_libraries(vigild PRIVATE vigil_afe)
endif()
if(VIGIL_PLATFORM_LPR)
  target_link_libraries(vigild PRIVATE vigil_lpr)
endif()
# the CPU's motion measure: detection's fallback, and the Heatmap's
# motion from the tiles where there is no engine (tile_motion.c)
target_link_libraries(vigild PRIVATE vigil_motion)
if(VIGIL_API)
  target_link_libraries(vigild PRIVATE vigil_api)
  target_compile_definitions(vigild PRIVATE VIGIL_HAVE_USERS)
endif()
if(VIGIL_HAS_UI)
  target_link_libraries(vigild PRIVATE vigil_ui)
  # jpeg_dec.c (LVGL's TJpgDec) is there: a picture given to face search is decoded
  target_compile_definitions(vigild PRIVATE VIGIL_JPEG_DEC)
endif()
install(TARGETS vigild RUNTIME DESTINATION bin)

if(COMMAND vigil_platform_extras)
  vigil_platform_extras()
endif()

# ---- tests: host builds only ------------------------------------------------
# Cross-built, the tests run under CMAKE_CROSSCOMPILING_EMULATOR (Windows: wine).
if(BUILD_TESTING AND (NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR))
  add_subdirectory(tests)
endif()
