# SPDX-License-Identifier: GPL-3.0-or-later
# With the SigmaStar display's geometry and hi3536dv100's picture reading
# (plain C; the platforms' own code needs the SDK).
add_executable(test_core test_core.c ${CMAKE_SOURCE_DIR}/src/platform/sigmastar/sstar_geom.c
               ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/common/hi_pic.c
               ${CMAKE_SOURCE_DIR}/src/platform/pic/sp420.c
               ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/common/hi_mmz.c
               ${CMAKE_SOURCE_DIR}/src/platform/pic/px_scale.c)
target_include_directories(test_core PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/sigmastar
                           ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/common
                           ${CMAKE_SOURCE_DIR}/src/platform/pic
                           ${CMAKE_SOURCE_DIR}/src/platform/novatek)
target_link_libraries(test_core PRIVATE vigil_core)
add_test(NAME core COMMAND test_core ${CMAKE_CURRENT_SOURCE_DIR}/data)

# The XM8536D decoder's H.265 register images against a working decoder's
# on the board (tests/vc8kd_vectors.h): pure code, run on the host.
add_executable(test_vc8kd test_vc8kd.c ${CMAKE_SOURCE_DIR}/src/platform/xiongmai/vc8kd_h265.c
               ${CMAKE_SOURCE_DIR}/src/platform/xiongmai/vc8kd_h264.c)
target_include_directories(test_vc8kd PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/xiongmai ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_vc8kd PRIVATE vigil_core)
add_test(NAME vc8kd COMMAND test_vc8kd)
# Pictures of the past kept off the screen: the count, and the KMS platforms' mosaic.
if(NOT WIN32)                       # the mosaic is Linux's KMS
  add_executable(test_catch_up test_catch_up.c ${CMAKE_SOURCE_DIR}/src/platform/drm/mosaic.c
    ${CMAKE_SOURCE_DIR}/src/platform/pic/sp420.c ${CMAKE_SOURCE_DIR}/src/platform/pic/px_scale.c)
  target_include_directories(test_catch_up PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/drm ${CMAKE_SOURCE_DIR}/src/platform/pic)
  target_link_libraries(test_catch_up PRIVATE vigil_core)
  add_test(NAME catch_up COMMAND test_catch_up)
  # Decoded pictures put in the order they are shown.
  add_executable(test_pic_order test_pic_order.c)
  target_include_directories(test_pic_order PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/pic)
  add_test(NAME pic_order COMMAND test_pic_order)
endif()
# The FTP client and the uploads to FTP shares, against a small FTP
# server of the test's own; the FTP share in the configuration.
add_executable(test_ftp test_ftp.c)
target_link_libraries(test_ftp PRIVATE vigil_core)
add_test(NAME ftp COMMAND test_ftp)
add_executable(test_hls test_hls.c)
target_link_libraries(test_hls PRIVATE vigil_core)
add_test(NAME hls COMMAND test_hls)
# Lost things: the box's comparison, the scan, the search over a made-up recording.
add_executable(test_lost test_lost.c ${PROJECT_SOURCE_DIR}/src/app/lost_pic.c)
target_include_directories(test_lost PRIVATE ${PROJECT_SOURCE_DIR}/src/app)
target_link_libraries(test_lost PRIVATE vigil_core m)
add_test(NAME lost COMMAND test_lost)

# The cameras' sound: formats, RTP and NETIP audio, A/V timestamps.
# With the ALSA output's choices (plain C; alsa_out.c itself needs libasound).
add_executable(test_audio test_audio.c ${CMAKE_SOURCE_DIR}/src/platform/alsa/alsa_pick.c)
target_include_directories(test_audio PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/alsa)
target_link_libraries(test_audio PRIVATE vigil_core)
add_test(NAME audio COMMAND test_audio ${CMAKE_CURRENT_SOURCE_DIR}/data)
# The Novatek sound's pure parts (gain, mono, its devices) and the line out's resampling.
add_executable(test_nvt_audio test_nvt_audio.c ${CMAKE_SOURCE_DIR}/src/platform/novatek/nvt_audio_pcm.c)
target_include_directories(test_nvt_audio PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/novatek)
target_link_libraries(test_nvt_audio PRIVATE vigil_core m)
add_test(NAME nvt_audio COMMAND test_nvt_audio)
# Talking to the cameras: G.711, XM's talk messages, the back channel's
# SDP, the sessions with fake backends.
add_executable(test_talk test_talk.c)
target_link_libraries(test_talk PRIVATE vigil_core m)
add_test(NAME talk COMMAND test_talk)
# Licence plates around the networks (src/platform/lpr): against the
# reference pipeline's numbers, and a camera's reads on a fake engine.
if(NOT WIN32)
  add_executable(test_lpr test_lpr.c)
  target_link_libraries(test_lpr PRIVATE vigil_lpr)
  add_test(NAME lpr COMMAND test_lpr)
endif()
# The gate before the recorder's look: alarms, the measure, cycles, activity.
add_executable(test_detgate test_detgate.c)
target_link_libraries(test_detgate PRIVATE vigil_core)
add_test(NAME detgate COMMAND test_detgate)
# A picture's motion measured on the CPU, on made-up pictures.
add_executable(test_mgate test_mgate.c)
target_link_libraries(test_mgate PRIVATE vigil_motion)
add_test(NAME mgate COMMAND test_mgate)
# The analog front end: the decoder chips' drivers on a fake I2C bus.
add_executable(test_afe test_afe.c)
target_link_libraries(test_afe PRIVATE vigil_afe)
add_test(NAME afe COMMAND test_afe)
add_executable(test_afe_techpoint test_afe_techpoint.c)
target_link_libraries(test_afe_techpoint PRIVATE vigil_afe)
add_test(NAME afe_techpoint COMMAND test_afe_techpoint)
if(NOT WIN32)                       # Linux's I2C buses
  add_executable(test_afe_i2c test_afe_i2c.c)
  target_link_libraries(test_afe_i2c PRIVATE vigil_afe)
  add_test(NAME afe_i2c COMMAND test_afe_i2c)
endif()
add_executable(test_afe_techwell test_afe_techwell.c)
target_link_libraries(test_afe_techwell PRIVATE vigil_afe)
add_test(NAME afe_techwell COMMAND test_afe_techwell)
add_executable(test_afe_nextchip2 test_afe_nextchip2.c)
target_link_libraries(test_afe_nextchip2 PRIVATE vigil_afe)
add_test(NAME afe_nextchip2 COMMAND test_afe_nextchip2)
add_executable(test_afe_sofia test_afe_sofia.c)
target_link_libraries(test_afe_sofia PRIVATE vigil_afe)
add_test(NAME afe_sofia COMMAND test_afe_sofia)
# A mode's analog part: the AFE's plan, hi3520dv200's VI, pools, media
# memory and budgets (plain C, no SDK) on a fake bus.
add_executable(test_dvr_plan test_dvr_plan.c ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/hi3520dv200/hi_dvr_plan.c)
target_include_directories(test_dvr_plan PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/hi3520dv200)
target_link_libraries(test_dvr_plan PRIVATE vigil_afe vigil_core)
add_test(NAME dvr_plan COMMAND test_dvr_plan)
# The same for hi3521a (Hi3521A and Hi3520DV300): VI, pools, budgets, every
# catalogue row in its memory.
add_executable(test_hi3521a_plan test_hi3521a_plan.c ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/hi3521a/hi3521a_plan.c)
target_include_directories(test_hi3521a_plan PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/hi3521a)
target_link_libraries(test_hi3521a_plan PRIVATE vigil_afe vigil_core)
add_test(NAME hi3521a_plan COMMAND test_hi3521a_plan)
# And for hi3521dv100 (Hi3521DV100 and Hi3520DV400).
add_executable(test_hi3521dv100_plan test_hi3521dv100_plan.c
               ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/hi3521dv100/hi3521dv100_plan.c)
target_include_directories(test_hi3521dv100_plan PRIVATE ${CMAKE_SOURCE_DIR}/src/platform/hisilicon/hi3521dv100)
target_link_libraries(test_hi3521dv100_plan PRIVATE vigil_afe vigil_core)
add_test(NAME hi3521dv100_plan COMMAND test_hi3521dv100_plan)
# The recording store: records, boxes, the ring, power cuts, rebuild, export.
add_executable(test_rec test_rec.c)
target_link_libraries(test_rec PRIVATE vigil_core)
add_test(NAME rec COMMAND test_rec ${CMAKE_CURRENT_SOURCE_DIR}/data ${CMAKE_CURRENT_BINARY_DIR}/rec-work)
# Playing recordings into decoders: seeks, pace, keyframes only, four cameras on one clock.
add_executable(test_replay test_replay.c)
target_link_libraries(test_replay PRIVATE vigil_core)
add_test(NAME replay COMMAND test_replay ${CMAKE_CURRENT_SOURCE_DIR}/data ${CMAKE_CURRENT_BINARY_DIR}/replay-work)

add_executable(test_play test_play.c)
target_link_libraries(test_play PRIVATE vigil_core)
add_test(NAME play COMMAND test_play ${CMAKE_CURRENT_SOURCE_DIR}/data ${CMAKE_CURRENT_BINARY_DIR}/play-work)
# The store over several targets: groups, balance, a disk pulled out and back.
add_executable(test_rec_multi test_rec_multi.c)
target_link_libraries(test_rec_multi PRIVATE vigil_core)
add_test(NAME rec_multi COMMAND test_rec_multi ${CMAKE_CURRENT_SOURCE_DIR}/data ${CMAKE_CURRENT_BINARY_DIR}/rec-multi)
set_tests_properties(rec_multi PROPERTIES TIMEOUT 300)
# Dahua's private protocol: hashes, packets, DHAV, events, the control connection.
add_executable(test_dahua test_dahua.c)
target_link_libraries(test_dahua PRIVATE vigil_core)
add_test(NAME dahua COMMAND test_dahua)
add_executable(test_hik test_hik.c)
target_link_libraries(test_hik PRIVATE vigil_core)
add_test(NAME hikvision COMMAND test_hik)
add_executable(test_discovery test_discovery.c)
target_link_libraries(test_discovery PRIVATE vigil_core)
add_test(NAME discovery COMMAND test_discovery ${CMAKE_CURRENT_SOURCE_DIR}/data)
# The alarm and operation logs: RAM, the disk's files, the flash copy.
add_executable(test_logs test_logs.c)
target_link_libraries(test_logs PRIVATE vigil_core)
add_test(NAME logs COMMAND test_logs ${CMAKE_CURRENT_BINARY_DIR})
add_executable(test_onvif test_onvif.c)
target_link_libraries(test_onvif PRIVATE vigil_core)
add_test(NAME onvif COMMAND test_onvif ${CMAKE_CURRENT_SOURCE_DIR}/data)
# The video backup jobs against a made-up store, into a temporary directory.
add_executable(test_vbackup test_vbackup.c bak_fake.c)
target_link_libraries(test_vbackup PRIVATE vigil_core)
add_test(NAME vbackup COMMAND test_vbackup)
add_executable(test_ptz test_ptz.c)
target_link_libraries(test_ptz PRIVATE vigil_core)
add_test(NAME ptz COMMAND test_ptz ${CMAKE_CURRENT_BINARY_DIR})
# The cameras' detection settings: XM's and ONVIF's wire, checks, JSON, the calls.
add_executable(test_detect test_detect.c)
target_link_libraries(test_detect PRIVATE vigil_core)
add_test(NAME detect COMMAND test_detect)
# The cameras' own settings: XM's and ONVIF's wire, checks, JSON, the calls.
add_executable(test_camset test_camset.c)
target_link_libraries(test_camset PRIVATE vigil_core)
add_test(NAME camset COMMAND test_camset)
add_executable(test_camset_dahua test_camset_dahua.c)
target_link_libraries(test_camset_dahua PRIVATE vigil_core)
add_test(NAME camset_dahua COMMAND test_camset_dahua ${CMAKE_CURRENT_SOURCE_DIR}/data)
add_executable(test_camset_hik test_camset_hik.c)
target_link_libraries(test_camset_hik PRIVATE vigil_core m)
add_test(NAME camset_hik COMMAND test_camset_hik ${CMAKE_CURRENT_SOURCE_DIR}/data)
# The recorder's Mode: rows from made-up budgets, the cameras moved, the
# settings and store numbers that follow them, the channels' capabilities.
add_executable(test_mode test_mode.c)
target_link_libraries(test_mode PRIVATE vigil_core)
add_test(NAME mode COMMAND test_mode ${CMAKE_CURRENT_BINARY_DIR})

if(WIN32)
  # the rest needs vigild, src/sys or src/app, not on Windows yet
  get_property(_vigil_tests DIRECTORY PROPERTY TESTS)
  set_property(TEST ${_vigil_tests} APPEND PROPERTY ENVIRONMENT "VIGIL_REC_POOL_MB_MAX=64")
  return()
endif()

# src/sys on a fake root: fake /etc, /sys, /proc and /dev files, and a
# recorder in place of ifup, mkfs, mount, date, ntpd, hostname, curl.
add_executable(test_sys test_sys.c sys_fake.c test_sys_net.c test_sys_alias.c test_sys_time.c test_sys_curl.c
               test_sys_disk.c test_sys_mgmt.c test_sys_maint.c test_sys_fwup.c test_sys_log.c test_sys_backup.c test_sys_stat.c test_sys_p2p.c test_sys_raid.c test_sys_reboot.c test_sys_mode.c
               bak_fake.c)
target_include_directories(test_sys PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_sys PRIVATE vigil_sys)
target_compile_definitions(test_sys PRIVATE FAKE_SYSUPGRADE="${CMAKE_CURRENT_SOURCE_DIR}/fake_sysupgrade.sh"
                                            FAKE_CAMEX="${CMAKE_CURRENT_SOURCE_DIR}/fake_camex.sh")
add_test(NAME sys COMMAND test_sys)

# snapshot.c (src/app) on a faked decoder picture; snapshot_nvr decodes
# what it made with PIL.
add_executable(test_snapshot test_snapshot.c ${CMAKE_SOURCE_DIR}/src/app/snapshot.c ${CMAKE_SOURCE_DIR}/src/app/rec_thumb.c
               ${CMAKE_SOURCE_DIR}/src/app/jpeg_enc.c ${CMAKE_SOURCE_DIR}/src/app/hw_jpeg.c)
target_include_directories(test_snapshot PRIVATE ${CMAKE_SOURCE_DIR}/src/app)
target_link_libraries(test_snapshot PRIVATE vigil_sys vigil_core)

if(TARGET vigil_api)
  # api_ai.c reads the recorder's detection (recdet.h), which asks the platform: none here
  add_executable(test_api test_api.c sys_fake.c ${CMAKE_SOURCE_DIR}/src/platform/hal_detect_none.c)
  target_include_directories(test_api PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_api PRIVATE vigil_api)
  add_test(NAME api_auth COMMAND test_api)
  # Configuration export and import, the resets: two recorders on fake
  # systems, each with a key of its own.
  add_executable(test_backup test_backup.c sys_fake.c ${CMAKE_SOURCE_DIR}/src/platform/hal_detect_none.c)
  target_include_directories(test_backup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_backup PRIVATE vigil_api)
  add_test(NAME backup COMMAND test_backup)
endif()

if(TARGET lvgl)
  # LVGL's blends as built here (NEON on 32-bit ARM) keep the UI plane's
  # colour key exact.
  add_executable(test_lv_blend test_lv_blend.c)
  target_link_libraries(test_lv_blend PRIVATE lvgl)
  add_test(NAME lv_blend COMMAND test_lv_blend)
endif()

if(TARGET vigil_ui)
  # The on-screen UI on an in-memory display, with the real evdev reader,
  # the bridge and the configuration store, and fake channels.
  add_executable(test_ui test_ui.c ${CMAKE_SOURCE_DIR}/src/app/ui_bridge.c ${CMAKE_SOURCE_DIR}/src/app/ui_mode_bridge.c ${CMAKE_SOURCE_DIR}/src/app/talk_local.c ${CMAKE_SOURCE_DIR}/src/app/ui_logs_bridge.c
                 ${CMAKE_SOURCE_DIR}/src/app/buzzer.c
                 ${CMAKE_SOURCE_DIR}/src/app/ui_mgmt.c ${CMAKE_SOURCE_DIR}/src/app/ui_bak.c ${CMAKE_SOURCE_DIR}/src/app/input_evdev.c
                 ${CMAKE_SOURCE_DIR}/src/app/ui_ai_bridge.c ${CMAKE_SOURCE_DIR}/src/app/ui_models_bridge.c ${CMAKE_SOURCE_DIR}/src/app/ui_cam_bridge.c ${CMAKE_SOURCE_DIR}/src/app/jpeg_dec.c
                 ${CMAKE_SOURCE_DIR}/src/app/link_ping.c ${CMAKE_SOURCE_DIR}/src/app/cam_preview.c
                 ${CMAKE_SOURCE_DIR}/src/app/ui_play_bridge.c ${CMAKE_SOURCE_DIR}/src/app/snapshot.c ${CMAKE_SOURCE_DIR}/src/app/rec_thumb.c
                 ${CMAKE_SOURCE_DIR}/src/app/ui_status_bridge.c
                 ${CMAKE_SOURCE_DIR}/src/app/jpeg_enc.c ${CMAKE_SOURCE_DIR}/src/app/hw_jpeg.c
                 ${CMAKE_SOURCE_DIR}/src/platform/generic/hal_detect_fake.c)
  target_include_directories(test_ui PRIVATE ${CMAKE_SOURCE_DIR}/src/app)
  target_compile_definitions(test_ui PRIVATE ${VIGIL_VERSION_DEFS} VIGIL_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data"
                             VG_FONT_CJK_TEST=$<BOOL:${VIGIL_UI_CJK}>)
  target_link_libraries(test_ui PRIVATE vigil_ui vigil_sys vigil_core)
  if(TARGET vigil_api)
    target_link_libraries(test_ui PRIVATE vigil_api)
    target_compile_definitions(test_ui PRIVATE VIGIL_HAVE_USERS)
  endif()
  # Every screen as PNGs into build/screenshots, for looking at (not a test):
  # cmake --build build --target screenshots
  add_custom_target(screenshots
                    COMMAND ${CMAKE_SOURCE_DIR}/scripts/screenshots.sh ${CMAKE_BINARY_DIR}
                    DEPENDS test_ui USES_TERMINAL)
  # ... and that it still walks through every screen, with no control over
  # or against another (test_ui.c's gap check), at every UI size.
  add_test(NAME ui_screenshots COMMAND test_ui --shots ${CMAKE_CURRENT_BINARY_DIR}/shots)
  foreach(scale 70 90 100)
    add_test(NAME ui_screenshots_${scale}
             COMMAND test_ui --shots ${CMAKE_CURRENT_BINARY_DIR}/shots_${scale} --scale ${scale})
  endforeach()

  # LVGL's ARGB8888 fills and blends: vigil's NEON ones (AArch64,
  # src/arch/lv_blend_neon64.c) give LVGL's C pixels; `test_blend bench`
  # times both on a board.
  add_executable(test_blend test_blend.c)
  target_link_libraries(test_blend PRIVATE lvgl m)
  add_test(NAME blend COMMAND test_blend)

  # The zero channel: its encoders and input mapping, and src/app/kvm.c on
  # an in-memory display with the evdev reader; with --serve, the web
  # server around it for web_test.py.
  if(TARGET vigil_api)
    add_executable(test_kvm test_kvm.c ${CMAKE_SOURCE_DIR}/src/app/input_evdev.c
                   ${CMAKE_SOURCE_DIR}/src/app/kvm.c ${CMAKE_SOURCE_DIR}/src/app/kvm_enc.c
                   ${CMAKE_SOURCE_DIR}/src/app/kvm_input.c ${CMAKE_SOURCE_DIR}/src/app/jpeg_enc.c
                   ${CMAKE_SOURCE_DIR}/src/app/hw_jpeg.c ${CMAKE_SOURCE_DIR}/src/platform/generic/fake_h264.c
                   ${CMAKE_SOURCE_DIR}/src/platform/hal_detect_none.c)
    target_include_directories(test_kvm PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/src/api
                               ${CMAKE_SOURCE_DIR}/src/platform/generic)
    target_link_libraries(test_kvm PRIVATE vigil_api vigil_ui vigil_core)
    add_test(NAME kvm COMMAND test_kvm)
  endif()
endif()

add_test(NAME cli_too_long COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_cli.sh $<TARGET_FILE:vigild>)

find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  # Every text the menus show is in i18n/strings.tsv, translated (docs/i18n.md)
  add_test(NAME i18n COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/i18n.py check)
  set_tests_properties(i18n PROPERTIES ENVIRONMENT "CC=${CMAKE_C_COMPILER}")
  # src/ui/theme_tokens.h and web/theme.css are generated from src/ui/theme.json
  # and committed: they must match it.
  add_test(NAME theme_tokens COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-theme.py --check)
  # src/ui/icons.[ch] are rendered from src/ui/icons/*.svg and committed.
  add_test(NAME ui_icons COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/gen-icons.py --check)
  # No word typed to confirm, no prompt(), in either interface.
  add_test(NAME ui_no_typed_confirm COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/no_typed_confirm.py
                                            ${CMAKE_SOURCE_DIR})
  if(TARGET test_ui)
    # Screenshots of the main screens against tests/ui/*.png
    # (UPDATE=1 ctest -R ui_screens rewrites them).
    add_test(NAME ui_screens
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ui_compare.py $<TARGET_FILE:test_ui>
                     ${CMAKE_CURRENT_SOURCE_DIR}/ui ${CMAKE_CURRENT_BINARY_DIR}/ui)
  endif()
  add_test(NAME snapshot_nvr COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/snapshot_nvr_test.py
                                    $<TARGET_FILE:test_snapshot> ${CMAKE_CURRENT_BINARY_DIR}/snapshot_nvr)
  set_tests_properties(snapshot_nvr PROPERTIES SKIP_RETURN_CODE 77)
  foreach(clip testsrc_640x360.h264 majestic_1080p.h265)
    add_test(NAME netip_${clip}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_netip.sh $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/${clip})
  endforeach()
  add_test(NAME netip_bad_password
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_netip.sh $<TARGET_FILE:vigild>
                   ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264 badpass)
  # An XM 4 MP main stream (size bits in the codec byte), the channel's
  # name from the camera, and a camera that does not answer for it.
  add_test(NAME netip_wide
           COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_netip.sh $<TARGET_FILE:vigild>
                   ${CMAKE_CURRENT_SOURCE_DIR}/data/majestic_1080p.h265 wide)
  foreach(case title notitle alarms noalarms)
    add_test(NAME netip_${case}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_netip.sh $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264 ${case})
  endforeach()
  foreach(case chatty stall audioonly shutdown)
    add_test(NAME fault_${case}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_faults.sh $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264 ${case})
  endforeach()
  if(TARGET vigil_api)
    # Discovery against fake NETIP, ONVIF and Dahua devices on 127.0.0.x.
    add_test(NAME discovery_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/discovery_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # A device with several channels added by hand: all of them, or the one asked for.
    add_test(NAME manual_channels_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/manual_channels_test.py $<TARGET_FILE:vigild>)
    if(TARGET test_kvm)
      # The zero channel's web server end to end: logins, the WebSocket,
      # pictures (decoded with PIL when it is there) and input.
      add_test(NAME web_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/web_test.py
                                    $<TARGET_FILE:test_kvm>)
      set_tests_properties(web_e2e PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    # The web interface: its built-in files, the API on port 80 as the
    # session's user, the live view's fMP4 (ffprobe, ffmpeg) and, with
    # Chrome or Chromium installed, the pages playing it through MSE and
    # saving a setting.
    add_test(NAME webui_e2e COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/webui_test.py
                                    $<TARGET_FILE:vigild> ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(webui_e2e PROPERTIES SKIP_RETURN_CODE 77)
    # Its texts fit their places in every language, on a desktop and a phone.
    add_test(NAME webui_fit COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/webui_fit.py
                                    $<TARGET_FILE:vigild> ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(webui_fit PROPERTIES SKIP_RETURN_CODE 77)
    # The RTSP server: logins, both codecs over TCP and UDP (ffprobe), and
    # a second vigild recording the first one's stream.
    add_test(NAME rtsp_server_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/rtsp_server_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    # The ONVIF server as a client sees it: discovery, logins, profiles.
    add_test(NAME onvif_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/onvif_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # Recordings over the RTSP server: logins and the playback permission,
    # ffprobe and ffmpeg from a time, seeks, Scale, Rate-Control no,
    # reverse, the gap and the end in ONVIF's replay header extension;
    # and ONVIF Profile G: recording search, recordings, replay.
    add_test(NAME replay_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/replay_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(replay_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
    # The NETIP server: XM's clients' logins, information, live view on one
    # connection or two, the LAN search, and vigil's own NETIP source
    # recording from it. Alone: it answers searches on UDP 34569.
    add_test(NAME netip_server_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/netip_srv_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/majestic_1080p.h265)
    set_tests_properties(netip_server_e2e PROPERTIES RUN_SERIAL TRUE)
    # Keyframes asked of a NETIP camera with a long GOP (key_req.h): at
    # once when it answers, left alone when it ignores or refuses them,
    # and a client's own request passed on; the recorder's plates read
    # from the main stream's keyframes it asks for. Alone: its NETIP server
    # answers searches on UDP 34569.
    add_test(NAME keyframe_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/keyframe_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(keyframe_e2e PROPERTIES RUN_SERIAL TRUE)
    # The passwords vigild keeps: one set through the API works at once on
    # RTSP, ONVIF and NETIP, root's too, and after a restart; none in the
    # clear in a file or the API. Alone, as netip_server_e2e.
    add_test(NAME secrets_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/secrets_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(secrets_e2e PROPERTIES RUN_SERIAL TRUE)
    # The recording store end to end: two minutes of two cameras into a
    # small pool (the ring goes round), a gap, an event, SIGKILL and the
    # recovery, the queries, exports checked with ffprobe, the MSE pieces.
    add_test(NAME rec_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/rec_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(rec_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 400 RUN_SERIAL TRUE)
    # The zero channel's stream on the generic platform's made-up encoder:
    # RTSP /ch0 and the web's fMP4 of camera 0 decoded, the API's status.
    add_test(NAME zero_stream_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/zero_stream_test.py $<TARGET_FILE:vigild>)
    set_tests_properties(zero_stream_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_test(NAME zero_stream_mjpeg_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/zero_stream_test.py $<TARGET_FILE:vigild> mjpeg)
    set_tests_properties(zero_stream_mjpeg_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    # A hybrid DVR's analog inputs on the generic platform's made-up board:
    # two inputs and a NETIP camera together, the inputs recorded into the
    # pool (a sub-stream too), their snapshot, video loss as "no signal".
    add_test(NAME capture_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/capture_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(capture_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
    # Sub-stream recording: an H.265 camera with its H.264 sub-stream recorded
    # too, the pool split between them (the sub-stream kept longer), the read
    # API with stream=sub, SIGKILL with both open, record_sub off live.
    add_test(NAME rec_sub_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/rec_sub_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(rec_sub_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RUN_SERIAL TRUE)
    # Event recording with pre and post: motion through the API in
    # motion-only hours, merged and separate recordings, a continuous
    # camera switched to motion only and back, the exports' timelines.
    add_test(NAME prepost_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/prepost_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(prepost_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200 RUN_SERIAL TRUE)
    # Video backups end to end: a minute and a half of two cameras with a
    # gap and an event, backed up through the API to a directory standing
    # for a USB stick in every way (gaps kept, split, removed; an event;
    # 1 MiB parts; a cancel), every file checked with ffprobe.
    add_test(NAME vbackup_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/vbackup_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(vbackup_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RUN_SERIAL TRUE)
    # The cameras' events: NETIP alarms and ONVIF events from fake cameras,
    # held, ended, through the status and the WebSocket.
    add_test(NAME events_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/events_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # Dahua cameras over Dahua's own protocol (dahua://) against fake ones
    # (dahua_server.py, both dialects): logins, both streams through the
    # RTSP server (ffprobe), names, the clock, events, PTZ, the LAN search
    # and adding over dahua://, a test by hand, a camera that drops.
    add_test(NAME dahua_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dahua_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(dahua_e2e PROPERTIES TIMEOUT 240)
    # The recorder's clock set while it runs, by a preloaded library: not
    # with the sanitizers, whose own has to come first.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_C_FLAGS MATCHES "-fsanitize")
      add_library(clock_shim MODULE clock_shim.c)
      add_test(NAME clock_e2e
               COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/clock_test.py $<TARGET_FILE:vigild>
                       $<TARGET_FILE:clock_shim> ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
      set_tests_properties(clock_e2e PROPERTIES TIMEOUT 90)
    endif()
    # A Dahua camera's settings, motion switch, information, log and
    # defaults over its own protocol, from what real ones answered.
    add_test(NAME dahua_settings_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/dahua_settings_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(dahua_settings_e2e PROPERTIES TIMEOUT 120)
    # A Hikvision camera's settings, detection and maintenance over ISAPI.
    add_test(NAME hik_settings_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/hik_settings_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(hik_settings_e2e PROPERTIES TIMEOUT 120)
    # The cameras' clocks set to the recorder's, over NETIP and ONVIF.
    add_test(NAME time_sync_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/time_sync_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(time_sync_e2e PROPERTIES TIMEOUT 120)
    # The cameras' sound: RTSP and NETIP cameras with G.711, AAC and Opus,
    # through vigild's RTSP server (ffprobe, ffmpeg) and NETIP server.
    add_test(NAME audio_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/audio_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(audio_e2e PROPERTIES SKIP_RETURN_CODE 77)
    # A camera's sound played through ALSA (generic built with libasound):
    # alsa-lib's file plugin as the card, volume and mute on the PCM.
    if(VIGIL_HAVE_ALSA)
      add_test(NAME alsa_e2e
               COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/alsa_test.py $<TARGET_FILE:vigild>
                       ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    endif()
    # HLS: live streams made with ffmpeg behind a small web server, two
    # sizes, encrypted, and a transport stream without a playlist.
    add_test(NAME hls_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/hls_test.py $<TARGET_FILE:vigild>)
    set_tests_properties(hls_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    # RTMP: pushes to ffmpeg playing the servers (H.264 with the camera's
    # G.711 as AAC, silence, none; H.265 with its AAC; rtmps:// through
    # socat, a certificate refused) and cameras pulled from it (docs/rtmp.md).
    add_test(NAME rtmp_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/rtmp_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data)
    set_tests_properties(rtmp_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    # Snapshots: the cameras' own (NETIP, ONVIF, a URL), the API's logins
    # (Digest too), the ONVIF server's GetSnapshotUri, pictures on events,
    # mailed, and the directory's cap.
    add_test(NAME snapshot_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/snapshot_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # ... the recorder's own picture at the main stream's size (a keyframe
    # decoded on the side) and each channel's snapshot_source.
    add_test(NAME snapshot_main_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/snapshot_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264 main)
    # Configuration export and import between two vigild with keys of
    # their own, and the reset of vigil's settings, through the API.
    add_test(NAME backup_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/backup_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(backup_e2e PROPERTIES RUN_SERIAL TRUE)
    # The alarm rules against fake cameras, a fake SMTP server and a fake
    # alarm center: actions, the latch and acknowledgement, the cooldown,
    # recording kept on, the lockout, through the API and the WebSocket.
    # The alarms' Telegram messages against a fake Bot API server.
    add_test(NAME telegram_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/telegram_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    add_test(NAME hooks_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/hooks_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    add_test(NAME alarm_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/alarm_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # vigild as a NETIP device for XM's clients, beyond netip_server_e2e:
    # PTZ, snapshots, alarms, recordings, talk, the channels' cameras, the
    # log, users and groups, the cameras' own settings, the permissions.
    add_test(NAME netip_srv_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/netip_xm_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # Every stream of 36 cameras to several viewers at once (NETIP, RTSP, a
    # browser), the pictures shared: memory, a stalled client, the ends.
    add_test(NAME viewers_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/viewers_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # The same on a board of 80 MB, where the viewers' budget is 5 MB.
    add_test(NAME viewers_small_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/viewers_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264 81920)
    set_tests_properties(viewers_e2e viewers_small_e2e PROPERTIES TIMEOUT 180)
    # A plugin (tests/plugin): its settings, state and events, clients it
    # brings from outside, every stream through it, its page, its end.
    add_test(NAME plugin_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/plugin_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(plugin_e2e PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE)   # it too answers searches
    # Talking to the cameras' speakers: a tone through the talk WebSocket
    # into fake NETIP and ONVIF back-channel cameras (their WAVs checked),
    # the cameras without talk, one talker at a time, the permission.
    add_test(NAME talk_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/talk_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # PTZ through the API against the NETIP emulator's simulated head:
    # moves that stop on their own, presets, refusals, permissions.
    add_test(NAME ptz_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ptz_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # The cameras' detection settings through the API against fake XM and
    # ONVIF cameras; the AI page's event search and statistics.
    # LLDP on a veth pair: needs NET_ADMIN and NET_RAW in a network
    # namespace of its own (a container), skipped without them.
    add_test(NAME lldp_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/lldp_test.py $<TARGET_FILE:vigild>)
    set_tests_properties(lldp_e2e PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME detect_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/detect_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # The cameras' own image, encoding and OSD through the API against fake
    # XM and ONVIF cameras: read, written, read back, refused, the session
    # taking a new encoding.
    add_test(NAME camset_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/camset_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h265
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_704x576.h264)
    # The firmware upgrade through the API on a fake system, with a fake
    # sysupgrade that stops vigild as the real one does.
    add_test(NAME fwup_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/fwup_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/fake_sysupgrade.sh)
    # RAID through the API on a fake system, with a fake mdadm that does to
    # sysfs what md does: a mirror made and recorded onto, a member failing
    # (the alarm), replaced and rebuilt, assembled after a restart, deleted.
    add_test(NAME raid_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/raid_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    set_tests_properties(raid_e2e PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300 RUN_SERIAL TRUE)
    # The scheduled reboot held by a firmware upload, and the hardware
    # watchdog on a FIFO (a thread stopped alone, the whole process
    # stopped, the magic close).
    add_test(NAME maint_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/maint_test.py $<TARGET_FILE:vigild>)
    # The memory split set at start on a fake OpenIPC system (fake
    # fw_printenv and fw_setenv): set and rebooted for once, left alone
    # once in force or within the rounding, never again for a split that
    # did not take effect, nothing with mode.auto_split off or no fw_setenv.
    add_test(NAME autosplit_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/autosplit_test.py $<TARGET_FILE:vigild>)
    set_tests_properties(autosplit_e2e PROPERTIES TIMEOUT 180)
    # an NVR split by its decoders' table (HAL_SPLIT_NVR)
    add_test(NAME autosplit_nvr_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/autosplit_test.py $<TARGET_FILE:vigild> nvr)
    set_tests_properties(autosplit_nvr_e2e PROPERTIES TIMEOUT 120)
    # Licence plates from a fake RTSP camera's ONVIF metadata track and a fake
    # majestic feed: one event per plate, the store, the search, pictures,
    # the WebSocket, the alarm for a listed plate.
    add_test(NAME plates_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/plates_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # The AI pushes of two fake NETIP cameras: the subscriptions, whole and
    # split records on msgids of their own, the pictures paired in either
    # order, kept in the images share, found by the searches, served by
    # the API, still there after a restart.
    add_test(NAME aiimg_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/aiimg_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # A stock XM camera's AI pushes: the subscriptions unanswered among the
    # video, asked on a connection of their own, the pictures on another
    # that claims the session's (2062), records with leftovers in their header.
    add_test(NAME aistock_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/aistock_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # ... and those connections open but silent: noticed, by the signs of
    # life the camera gave before; one that never gave any left alone.
    add_test(NAME aisilent_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/aisilent_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    add_test(NAME api_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/api_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
    # The alarm and operation logs from real actions, kept on the disk and
    # the flash across restarts; the logs' endpoints and exports.
    add_test(NAME logs_e2e
             COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/logs_test.py $<TARGET_FILE:vigild>
                     ${CMAKE_CURRENT_SOURCE_DIR}/data/testsrc_640x360.h264)
  endif()
  foreach(case h264:none h264:digest h264:basic h265:none h264:wrong)
    string(REPLACE ":" "_" name ${case})
    add_test(NAME rtsp_${name}
             COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/run_rtsp.sh $<TARGET_FILE:vigild> ${case})
    set_tests_properties(rtsp_${name} PROPERTIES SKIP_RETURN_CODE 77)
  endforeach()
endif()

# A pool never takes more than this in a test, whatever the test's
# configuration says (rec_pool.c): a record.path in the build tree must
# not fill the build machine's disk.
get_property(_vigil_tests DIRECTORY PROPERTY TESTS)
set_property(TEST ${_vigil_tests} APPEND PROPERTY ENVIRONMENT "VIGIL_REC_POOL_MB_MAX=64")
