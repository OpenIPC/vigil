# Generic: any Linux host / cloud instance, no media hardware. Channels
# ingest and record; status goes to the log. Its detection is a fake one,
# off unless VIGIL_FAKE_DETECT is set (hal_detect_fake.c): for tests.
set(VIGIL_PLATFORM_SOURCES ${CMAKE_SOURCE_DIR}/src/platform/generic/hal_generic.c
    ${CMAKE_SOURCE_DIR}/src/platform/generic/fake_h264.c
    ${CMAKE_SOURCE_DIR}/src/platform/generic/hal_detect_fake.c)
set(VIGIL_PLATFORM_DETECT ON)
# Sound through ALSA when libasound is found (VIGIL_ALSA), played only where
# $VIGIL_ALSA_DEVICE names a device (docs/platforms/generic.md).
set(_alsa_required OFF)
include(${CMAKE_SOURCE_DIR}/cmake/alsa.cmake)
