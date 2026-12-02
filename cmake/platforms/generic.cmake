# Generic: any Linux host / cloud instance, no media hardware. Channels
# ingest and record; status goes to the log.
set(VIGIL_PLATFORM_SOURCES ${CMAKE_SOURCE_DIR}/src/platform/generic/hal_generic.c
    ${CMAKE_SOURCE_DIR}/src/platform/generic/fake_h264.c)
