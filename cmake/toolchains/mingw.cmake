# Windows x86-64 with MinGW-w64 (its POSIX threads, winpthreads):
#   cmake -B build-win --toolchain cmake/toolchains/mingw.cmake \
#         -DVIGIL_WIN_DEPS=<prefix of scripts/windows/build-deps.sh>
# docs/windows.md. MINGW_TRIPLE picks another toolchain's prefix.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(MINGW_TRIPLE x86_64-w64-mingw32 CACHE STRING "MinGW-w64 toolchain prefix")
set(VIGIL_WIN_DEPS "$ENV{VIGIL_WIN_DEPS}" CACHE PATH "libyaml and mbedTLS built for Windows")

# Debian's packages name the POSIX-threads compiler -posix; elsewhere it is
# the only one.
find_program(_mingw_cc NAMES ${MINGW_TRIPLE}-gcc-posix ${MINGW_TRIPLE}-gcc REQUIRED)
set(CMAKE_C_COMPILER ${_mingw_cc})
set(CMAKE_RC_COMPILER ${MINGW_TRIPLE}-windres)

set(CMAKE_FIND_ROOT_PATH /usr/${MINGW_TRIPLE} ${VIGIL_WIN_DEPS})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
