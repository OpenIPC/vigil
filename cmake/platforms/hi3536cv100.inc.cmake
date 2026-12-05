# Hi3536CV100: hi3521dv100.cmake with HI3521DV100_MODEL=hi3536cv100 (see
# there). An NVR: no VI, no AFE, the shared HAL alone (as hi3536dv100).
set(_libs mpi hdmi jpeg VoiceEngine upvqe dnvqe)
if(NOT EXISTS "${_inc}/mpi_vdec.h" OR NOT EXISTS "${_lib}/libmpi.a")
  message(FATAL_ERROR "set HI3521DV100_INCLUDE_DIR (mpi_vdec.h of Hi3536C_MPP_V1.0.4.0: openhisilicon's "
                      "kernel/include/hi3536cv100) and HI3521DV100_LIB_DIR (its libmpi.a and the others); now "
                      "'${_inc}' and '${_lib}'")
endif()
file(STRINGS "${_inc}/hi_defines.h" _chip REGEX "HICHIP[ \t]+HI3536C_V100")
if(NOT _chip)
  message(FATAL_ERROR "'${_inc}' is not Hi3536CV100's headers (hi_defines.h's HICHIP is not HI3536C_V100)")
endif()

# The archives, copied with mmap and stat renamed to uclibc_abi.c's shims:
# the SDK's objects were built for uClibc's 32-bit off_t and 88-byte
# struct stat, which musl's mmap and stat do not take.
find_program(VIGIL_OBJCOPY NAMES ${CMAKE_OBJCOPY} ${CROSS_PREFIX}objcopy objcopy)
set(_uc ${CMAKE_BINARY_DIR}/hi3536cv100-lib)
file(MAKE_DIRECTORY ${_uc})
set(VIGIL_PLATFORM_LIBS -Wl,--start-group)
foreach(_l ${_libs})
  if(EXISTS "${_lib}/lib${_l}.a")
    execute_process(COMMAND ${VIGIL_OBJCOPY} --redefine-sym mmap=vg_uc_mmap --redefine-sym stat=vg_uc_stat
                            "${_lib}/lib${_l}.a" "${_uc}/lib${_l}.a" RESULT_VARIABLE _rc)
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "objcopy of ${_lib}/lib${_l}.a failed (${_rc})")
    endif()
    list(APPEND VIGIL_PLATFORM_LIBS ${_uc}/lib${_l}.a)
    # A changed archive copied again (configure runs again before the link).
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_lib}/lib${_l}.a)
  endif()
endforeach()
list(APPEND VIGIL_PLATFORM_LIBS -Wl,--end-group
  # musl's 128 KiB thread stacks are too small for the API's handlers
  # (hi3520dv200.cmake).
  -Wl,-z,stack-size=1048576 -Wl,-z,noexecstack m)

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
  ${_hi}/hi3536cv100/uclibc_abi.c)
set(VIGIL_PLATFORM_INCLUDES ${_inc} ${_hi}/common ${_hi}/hi3536cv100)
set(VIGIL_PLATFORM_DEFS VG_HI3536CV100)
# What has run: docs/platforms/hisilicon.md, "hi3536cv100".

function(vigil_platform_extras)
  add_executable(fbtest ${CMAKE_SOURCE_DIR}/tools/fbtest/fbtest.c ${_hi}/common/hi_display.c
                        ${_hi}/hi3536cv100/uclibc_abi.c)
  target_include_directories(fbtest PRIVATE ${VIGIL_PLATFORM_INCLUDES})
  target_compile_definitions(fbtest PRIVATE ${VIGIL_PLATFORM_DEFS})
  target_link_libraries(fbtest PRIVATE ${VIGIL_PLATFORM_LIBS} Threads::Threads)
endfunction()
