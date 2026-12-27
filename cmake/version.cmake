# SPDX-License-Identifier: GPL-3.0-or-later
#
# vigil's version: the date of its last commit (UTC), 26.12.27, which says how
# old a recorder's vigil is without a table of releases. VIGIL_HASH, that
# commit's short hash, tells two of one day apart; empty where nobody knows it.
#
# A build that has the commit but not its .git (Buildroot unpacks a tarball)
# passes both: -DVIGIL_DATE=26.12.27 -DVIGIL_HASH=a7c83da.
set(VIGIL_DATE "" CACHE STRING "Version: the date of the last commit, YY.MM.DD (empty: ask git)")
set(VIGIL_HASH "" CACHE STRING "Short hash of the last commit (empty: ask git)")

set(_date "${VIGIL_DATE}")
set(_hash "${VIGIL_HASH}")
# Only this directory's own .git: unpacked inside another project's checkout,
# git would answer with that project's commit.
if(NOT _date AND EXISTS ${CMAKE_SOURCE_DIR}/.git)
  find_program(VIGIL_GIT git)
  mark_as_advanced(VIGIL_GIT)
  if(VIGIL_GIT)
    execute_process(COMMAND ${CMAKE_COMMAND} -E env TZ=UTC ${VIGIL_GIT} log -1 --abbrev=7
                            --date=format-local:%y.%m.%d --format=%cd\;%h
                    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} OUTPUT_VARIABLE _said
                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_said MATCHES "^([0-9.]+);([0-9a-f]+)$")
      set(_date ${CMAKE_MATCH_1})
      set(_hash ${CMAKE_MATCH_2})
    endif()
    # a new commit in a build directory that exists: configure again
    execute_process(COMMAND ${VIGIL_GIT} rev-parse --git-path logs/HEAD
                    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR} OUTPUT_VARIABLE _log
                    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    get_filename_component(_log "${_log}" ABSOLUTE BASE_DIR ${CMAKE_SOURCE_DIR})
    if(EXISTS "${_log}")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_log}")
    endif()
  endif()
endif()
# A source tarball's files carry their commit's time.
if(NOT _date)
  file(TIMESTAMP ${CMAKE_SOURCE_DIR}/CMakeLists.txt _date "%y.%m.%d" UTC)
endif()
if(NOT _date MATCHES "^[0-9][0-9]\\.[0-9][0-9]\\.[0-9][0-9]$")
  message(FATAL_ERROR "VIGIL_DATE '${_date}': a date as 26.12.27")
endif()
if(NOT _hash MATCHES "^[0-9a-f]*$")
  message(FATAL_ERROR "VIGIL_HASH '${_hash}': a commit's hash")
endif()
message(STATUS "vigil ${_date} (${_hash})")
set(VIGIL_VERSION_DEFS VIGIL_VERSION="${_date}" VIGIL_HASH="${_hash}")
