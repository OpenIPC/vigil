# Molchip FY01 (MC6830 NVR, MC6630 DVR): network cameras decoded into HDMI
# tiles by the shared HiSilicon HAL, whose API the FY01 SDK follows with
# other names (src/platform/molchip/include). Kernel modules: the
# firmware's load_fullhan.
#
#   FY01_SDK=<sdk root>   the MC6630 SDK V1.3.0 (the directory holding
#                         mpp/include and prebuilt/lib), -D or environment
#
# Its archives were built against uClibc for the hard-float ABI; the
# firmware is musl and soft-float (softfp). They are linked in copies with
# the calls that differ renamed (molchip/uclibc_abi.c), and without
# .ARM.attributes, whose only news is that ABI, which ld refuses to mix.
set(FY01_SDK "" CACHE PATH "MC6630 SDK V1.3.0: see cmake/platforms/fy01.cmake")
if(NOT FY01_SDK AND NOT "$ENV{FY01_SDK}" STREQUAL "")
  set(FY01_SDK "$ENV{FY01_SDK}" CACHE PATH "" FORCE)
endif()
set(_inc ${FY01_SDK}/mpp/include)
set(_lib ${FY01_SDK}/prebuilt/lib)
set(_libs mpi audio_codec g7xx)
if(NOT EXISTS "${_inc}/mpi_vdec.h" OR NOT EXISTS "${_inc}/fy_type.h")
  message(FATAL_ERROR "set FY01_SDK to the MC6630 SDK V1.3.0 root (mpp/include, prebuilt/lib); now '${FY01_SDK}'")
endif()

# What the archives call outside themselves, checked against what was
# audited for uClibc -> musl (molchip/uclibc_abi.c), as for hi3536cv100:
# another SDK drop that calls anything else stops the build here.
set(_uc_audited
  _GLOBAL_OFFSET_TABLE_ __aeabi_uldivmod __aeabi_unwind_cpp_pr1 __assert __ctype_b __ctype_toupper __errno_location
  __fgetc_unlocked __fputc_unlocked __stack_chk_fail __stack_chk_guard __stdin __tls_get_addr _setjmp access acos atan
  atan2 atof atoi atol calloc ceil clock_gettime close cos cosf exit exp fclose feof ferror fflush fgetc fgets floor
  fopen fopen64 fprintf fputc fputs fread free fseek ftell fwrite getenv gettimeofday ioctl log log10 longjmp malloc
  memcmp memcpy memmove memset mmap mmap64 munmap nanosleep open open64 perror pow powf prctl printf pthread_attr_destroy
  pthread_attr_getinheritsched pthread_attr_init pthread_attr_setinheritsched pthread_attr_setschedparam
  pthread_attr_setschedpolicy pthread_attr_setstacksize pthread_cancel pthread_cond_destroy pthread_cond_init
  pthread_cond_signal pthread_cond_timedwait pthread_create pthread_join pthread_mutex_destroy pthread_mutex_init
  pthread_mutex_lock pthread_mutex_unlock pthread_mutexattr_destroy pthread_mutexattr_init pthread_mutexattr_setpshared
  pthread_timedjoin_np putchar putenv puts qsort read realloc remove select sem_destroy sem_init sem_post sem_timedwait
  sin sinf sleep snprintf sprintf sqrt sqrtf sscanf stderr stdout strcasecmp strchr strcmp strcpy strerror strlen
  strncmp strncpy strrchr strstr strtol tan tanh tcgetattr tcsetattr ungetc usleep vfprintf vfscanf vprintf vsnprintf
  vsprintf write writev)
find_program(VIGIL_NM NAMES ${CMAKE_NM} ${CROSS_PREFIX}nm nm)
find_program(VIGIL_OBJCOPY NAMES ${CMAKE_OBJCOPY} ${CROSS_PREFIX}objcopy objcopy)
set(_uc_renamed mmap mmap64 open64 fopen64 acos atan atan2 atof ceil cos cosf exp floor log log10 pow powf sin sinf sqrt
    sqrtf tan tanh)
set(_uc_args --remove-section=.ARM.attributes)
foreach(_s ${_uc_renamed})
  list(APPEND _uc_args --redefine-sym ${_s}=vg_uc_${_s})
endforeach()
set(_uc ${CMAKE_BINARY_DIR}/fy01-lib)
file(MAKE_DIRECTORY ${_uc})
set(_uc_def "")
set(_uc_und "")
set(VIGIL_PLATFORM_LIBS -Wl,--start-group)
foreach(_l ${_libs})
  set(_a "${_lib}/lib${_l}.a")
  if(NOT EXISTS "${_a}")
    message(FATAL_ERROR "FY01_SDK '${FY01_SDK}' lacks prebuilt/lib/lib${_l}.a")
  endif()
  execute_process(COMMAND ${VIGIL_NM} -g "${_a}" OUTPUT_VARIABLE _o ERROR_QUIET RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "nm of ${_a} failed (${_rc})")
  endif()
  string(REGEX MATCHALL "[ \t][A-TV-Za-z] [A-Za-z0-9_.$]+" _d "${_o}")
  string(REGEX MATCHALL "[ \t]U [A-Za-z0-9_.$]+" _u "${_o}")
  list(TRANSFORM _d REPLACE "^.. " "")
  list(TRANSFORM _u REPLACE "^.U " "")
  list(APPEND _uc_def ${_d})
  list(APPEND _uc_und ${_u})
  execute_process(COMMAND ${VIGIL_OBJCOPY} ${_uc_args} "${_a}" "${_uc}/lib${_l}.a" RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "objcopy of ${_a} failed (${_rc})")
  endif()
  list(APPEND VIGIL_PLATFORM_LIBS ${_uc}/lib${_l}.a)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_a})
endforeach()
list(REMOVE_DUPLICATES _uc_und)
list(REMOVE_ITEM _uc_und ${_uc_def})
list(REMOVE_ITEM _uc_und ${_uc_audited})
if(_uc_und)
  string(REPLACE ";" " " _new "${_uc_und}")
  message(FATAL_ERROR "the FY01 SDK's archives call what was not audited for uClibc -> musl "
                      "(molchip/uclibc_abi.c, cmake/platforms/fy01.cmake): ${_new}")
endif()
# musl's 128 KiB thread stacks are too small for the API (hi3520dv200.cmake).
# Their unwind tables refer to libgcc_s, which the firmware does not have.
list(APPEND VIGIL_PLATFORM_LIBS -Wl,--end-group -static-libgcc -Wl,-z,stack-size=1048576 -Wl,-z,noexecstack m)

set(VIGIL_HAS_UI ON)
set(VIGIL_UI_COLOR_DEPTH 32)
set(_hi ${CMAKE_SOURCE_DIR}/src/platform/hisilicon)     # only its common/, the shared HAL
set(_mc ${CMAKE_SOURCE_DIR}/src/platform/molchip)
set(VIGIL_PLATFORM_SOURCES
  ${_hi}/common/hi_display.c
  ${_hi}/common/hal_ui_hifb.c
  ${_hi}/common/hi_pic.c
  ${_hi}/common/hi_mmz.c
  ${_hi}/common/hi_tlv320aic31.c
  ${_hi}/common/hal_hi_mpp.c
  ${_hi}/common/hi_zero_mpp.c
  ${_mc}/fy_audio.c
  ${_mc}/fy_hdmi.c
  ${_mc}/fy_vgs.c
  ${_mc}/fy_vo.c
  ${_mc}/fy_still.c
  ${_mc}/fy_wbc.c
  ${_mc}/uclibc_abi.c)
set(VIGIL_PLATFORM_INCLUDES ${_mc}/include ${_mc} ${_hi}/common ${_inc})
# The UI layer: per-pixel alpha instead of a colour key, 128 its opaque;
# the pointer on the HD device's cursor layer. Its pictures are NV12.
set(VIGIL_PLATFORM_DEFS VG_FY01 HI_FB_PIXEL_ALPHA=128 HI_SP420_VU=0 HI_CURSOR_ALIGN=8 HI_CURSOR_FB="/dev/fb2")
