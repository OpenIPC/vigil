# The HTTP/WebSocket API (src/api, docs/api.md): CivetWeb (third_party/
# civetweb, MIT) built lean -- no TLS, CGI, Lua or file serving; just
# the callbacks and WebSockets -- and crypt(3) for the password check.
if(NOT EXISTS ${CMAKE_SOURCE_DIR}/third_party/civetweb/src/civetweb.c)
  message(FATAL_ERROR "third_party/civetweb is empty: git submodule update --init")
endif()
add_library(civetweb STATIC ${CMAKE_SOURCE_DIR}/third_party/civetweb/src/civetweb.c)
target_include_directories(civetweb PUBLIC ${CMAKE_SOURCE_DIR}/third_party/civetweb/include)
target_compile_definitions(civetweb PRIVATE NO_SSL NO_CGI NO_FILES NO_CACHING
                           USE_WEBSOCKET)
target_compile_options(civetweb PRIVATE -w)
target_link_libraries(civetweb PUBLIC Threads::Threads)

# glibc 2.38+ and libxcrypt: crypt() in libcrypt, declared in <crypt.h>;
# musl: in libc, <crypt.h> too; uClibc: libcrypt, declared in <unistd.h>.
include(CheckIncludeFile)
include(CheckFunctionExists)
include(CheckLibraryExists)
check_include_file(crypt.h VIGIL_HAVE_CRYPT_H)
check_function_exists(crypt VIGIL_CRYPT_IN_LIBC)
set(_crypt_lib "")
if(NOT VIGIL_CRYPT_IN_LIBC)
  check_library_exists(crypt crypt "" VIGIL_HAVE_LIBCRYPT)
  if(NOT VIGIL_HAVE_LIBCRYPT)
    message(FATAL_ERROR "VIGIL_API needs crypt(3) (libc or libcrypt); or configure with -DVIGIL_API=OFF")
  endif()
  set(_crypt_lib crypt)
endif()

# The web interface's pages, built in (cmake/embed.cmake): the login form
# as it is (vigild puts its message in), the rest gzip-compressed here
# when the build host has gzip, sent as they are stored. A page added by
# another feature is one more file in _web_serve (docs/web.md).
set(_web_raw ${CMAKE_SOURCE_DIR}/src/api/web/login.html)
set(_web_serve ${CMAKE_SOURCE_DIR}/src/api/web/index.html ${CMAKE_SOURCE_DIR}/src/api/web/app.css
               ${CMAKE_SOURCE_DIR}/src/api/web/app.js ${CMAKE_SOURCE_DIR}/src/api/web/live.js
               ${CMAKE_SOURCE_DIR}/src/api/web/settings.js ${CMAKE_SOURCE_DIR}/src/api/web/groups.js
               ${CMAKE_SOURCE_DIR}/src/api/web/storage.js ${CMAKE_SOURCE_DIR}/src/api/web/network.js
               ${CMAKE_SOURCE_DIR}/src/api/web/system.js
               ${CMAKE_SOURCE_DIR}/src/api/web/models.js
               ${CMAKE_SOURCE_DIR}/src/api/web/views.js
               ${CMAKE_SOURCE_DIR}/src/api/web/alarm.js
               ${CMAKE_SOURCE_DIR}/src/api/web/channels.js
               ${CMAKE_SOURCE_DIR}/src/api/web/backup.js
               ${CMAKE_SOURCE_DIR}/src/api/web/ai.js
               ${CMAKE_SOURCE_DIR}/src/api/web/playback.js
               ${CMAKE_SOURCE_DIR}/src/api/web/logs.js ${CMAKE_SOURCE_DIR}/src/api/web/login.js ${CMAKE_SOURCE_DIR}/src/api/web/logo.svg ${CMAKE_SOURCE_DIR}/src/api/web/kvm.html
               ${CMAKE_SOURCE_DIR}/src/api/web/kvm.js ${CMAKE_SOURCE_DIR}/src/api/web/talk-worklet.js
               ${CMAKE_SOURCE_DIR}/web/theme.css)
# H.265 in software for browsers without it (live.js): OpenIPC's
# hevc-wasm, a submodule, served from the recorder as built there (MIT;
# its de265.wasm is libde265's, LGPL-3.0: COPYING.libde265 beside it).
# About 150 KB compressed. Off: no software decoder, H.264 where the
# camera has it, as before.
option(VIGIL_WEB_HEVC "Serve OpenIPC's H.265 WebAssembly decoder to browsers without H.265" ON)
set(_hevc_dist ${CMAKE_SOURCE_DIR}/third_party/hevc-wasm/dist)
if(VIGIL_WEB_HEVC)
  if(EXISTS ${_hevc_dist}/de265.wasm)
    # libde265's licence goes with the WebAssembly made from it, served
    # beside it (/COPYING.libde265).
    list(APPEND _web_serve ${_hevc_dist}/decoder-worker.js ${_hevc_dist}/demux.js ${_hevc_dist}/paint.js
                           ${_hevc_dist}/de265.js ${_hevc_dist}/de265.wasm
                           ${CMAKE_SOURCE_DIR}/third_party/hevc-wasm/COPYING.libde265)
  else()
    message(WARNING "web interface: third_party/hevc-wasm is missing (git submodule update --init); "
                   "no software H.265 for browsers")
  endif()
endif()
find_program(VIGIL_GZIP gzip)
set(_web_gz "")
if(VIGIL_GZIP)
  set(_web_gz -DGZIP=${VIGIL_GZIP})
else()
  message(STATUS "web interface: no gzip on the build host; its pages are built in uncompressed")
endif()
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/web_gz)
# The pages' languages (docs/i18n.md): /i18n.js is one of these.
set(_web_i18n "")
foreach(l keys en es pt ru zh)
  list(APPEND _web_i18n ${CMAKE_BINARY_DIR}/web_i18n/i18n_${l}.js)
endforeach()
add_custom_command(OUTPUT ${_web_i18n}
                   COMMAND ${CMAKE_COMMAND} -DAWK=${VIGIL_AWK} -DTSV=${CMAKE_SOURCE_DIR}/i18n/strings.tsv
                           -DJS=${CMAKE_SOURCE_DIR}/src/api/web/i18n.js -DWEB=${CMAKE_BINARY_DIR}/web_i18n
                           -P ${CMAKE_SOURCE_DIR}/cmake/i18n.cmake
                   DEPENDS ${CMAKE_SOURCE_DIR}/i18n/strings.tsv ${CMAKE_SOURCE_DIR}/src/api/web/i18n.js
                           ${CMAKE_SOURCE_DIR}/cmake/i18n.cmake VERBATIM)
list(APPEND _web_serve ${_web_i18n})
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/web_assets.c
                   COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_BINARY_DIR}/web_assets.c "-DIN=${_web_raw}"
                           "-DSERVE=${_web_serve}" ${_web_gz} -DTMP=${CMAKE_BINARY_DIR}/web_gz
                           -P ${CMAKE_SOURCE_DIR}/cmake/embed.cmake
                   DEPENDS ${_web_raw} ${_web_serve} ${CMAKE_SOURCE_DIR}/cmake/embed.cmake VERBATIM)

add_library(vigil_api STATIC ${CMAKE_SOURCE_DIR}/src/api/api.c ${CMAKE_SOURCE_DIR}/src/api/api_disc.c
            ${CMAKE_SOURCE_DIR}/src/api/api_ptz.c ${CMAKE_SOURCE_DIR}/src/api/api_analog.c ${CMAKE_SOURCE_DIR}/src/api/api_talk.c ${CMAKE_SOURCE_DIR}/src/api/api_listen.c
            ${CMAKE_SOURCE_DIR}/src/api/api_ai.c ${CMAKE_SOURCE_DIR}/src/api/api_models.c ${CMAKE_SOURCE_DIR}/src/api/api_camset.c
            ${CMAKE_SOURCE_DIR}/src/api/api_alarm.c
            ${CMAKE_SOURCE_DIR}/src/api/api_p2p.c ${CMAKE_SOURCE_DIR}/src/api/api_plugins.c
            ${CMAKE_SOURCE_DIR}/src/api/api_rtmp.c
            ${CMAKE_SOURCE_DIR}/src/api/web.c ${CMAKE_SOURCE_DIR}/src/api/web_live.c
            ${CMAKE_BINARY_DIR}/web_assets.c
            ${CMAKE_SOURCE_DIR}/src/api/api_mgmt.c ${CMAKE_SOURCE_DIR}/src/api/api_fw.c ${CMAKE_SOURCE_DIR}/src/api/api_perm.c ${CMAKE_SOURCE_DIR}/src/api/api_snap.c
            ${CMAKE_SOURCE_DIR}/src/api/api_vbackup.c
            ${CMAKE_SOURCE_DIR}/src/api/api_rec.c
            ${CMAKE_SOURCE_DIR}/src/api/api_users.c ${CMAKE_SOURCE_DIR}/src/api/auth.c
            ${CMAKE_SOURCE_DIR}/src/api/api_logs.c
            ${CMAKE_SOURCE_DIR}/src/api/api_backup.c ${CMAKE_SOURCE_DIR}/src/api/backup.c
            ${CMAKE_SOURCE_DIR}/src/api/netip_srv.c ${CMAKE_SOURCE_DIR}/src/api/netip_play.c ${CMAKE_SOURCE_DIR}/src/api/rtsp_server.c
            ${CMAKE_SOURCE_DIR}/src/api/rtsp_play.c
            ${CMAKE_SOURCE_DIR}/src/api/users.c ${CMAKE_SOURCE_DIR}/src/api/onvif.c
            ${CMAKE_SOURCE_DIR}/src/api/onvif_rec.c)
target_include_directories(vigil_api PUBLIC ${CMAKE_SOURCE_DIR}/src/api)
target_compile_definitions(vigil_api PRIVATE ${VIGIL_VERSION_DEFS}
                           $<$<BOOL:${VIGIL_HAVE_CRYPT_H}>:VIGIL_HAVE_CRYPT_H>)
target_link_libraries(vigil_api PUBLIC vigil_sys vigil_core civetweb ${_crypt_lib})
