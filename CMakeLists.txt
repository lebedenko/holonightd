# SPDX-License-Identifier: GPL-3.0-or-later
# holonightd - Lightweight daemon for routine maintenance automation.
# Copyright (C) 2026 holonightd contributors
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.

cmake_minimum_required(VERSION 3.25)

project(holonightd VERSION 0.1.0 LANGUAGES CXX)

include(GNUInstallDirs)
install(FILES LICENSE THIRD_PARTY_NOTICES.md LICENSES/GPL-3.0-or-later.txt
  DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/${PROJECT_NAME}")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)

find_package(SQLite3 REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(tomlplusplus 3.4 CONFIG REQUIRED)
option(BUILD_SYSTEMD "Enable systemd journal and notification support" ON)
if(BUILD_SYSTEMD)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(LIBSYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
  add_compile_definitions(HOLONIGHTD_HAS_SYSTEMD)
else()
  message(STATUS "Systemd support disabled; using existing fallback behavior.")
endif()

option(HOLONIGHTD_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

add_library(holonightd_project_options INTERFACE)
target_compile_features(holonightd_project_options INTERFACE cxx_std_23)

add_library(holonightd_project_warnings INTERFACE)
target_compile_options(
    holonightd_project_warnings
    INTERFACE
        $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion>
        $<$<AND:$<BOOL:${HOLONIGHTD_WARNINGS_AS_ERRORS}>,$<CXX_COMPILER_ID:GNU,Clang>>:-Werror>
)

add_subdirectory(libs)
add_subdirectory(apps)

# ============================================================
# Tests & Coverage
# ============================================================
option(BUILD_TESTS "Build unit tests" OFF)
option(ENABLE_COVERAGE "Instrument for gcov/gcovr coverage reporting" OFF)

if(DEFINED BUILD_TESTS AND
   NOT "${BUILD_TESTS}" STREQUAL "ON" AND
   NOT "${BUILD_TESTS}" STREQUAL "OFF" AND
   NOT "${BUILD_TESTS}" STREQUAL "1" AND
   NOT "${BUILD_TESTS}" STREQUAL "0" AND
   NOT "${BUILD_TESTS}" STREQUAL "TRUE" AND
   NOT "${BUILD_TESTS}" STREQUAL "FALSE" AND
   NOT "${BUILD_TESTS}" STREQUAL "YES" AND
   NOT "${BUILD_TESTS}" STREQUAL "NO")
  message(FATAL_ERROR "BUILD_TESTS must be ON or OFF, got: '${BUILD_TESTS}'")
endif()

if(BUILD_TESTS)
  enable_testing()

  find_package(GTest 1.14 CONFIG REQUIRED)
  foreach(target GTest::gtest GTest::gtest_main GTest::gmock)
    if(NOT TARGET ${target})
      message(FATAL_ERROR "Installed GTest must provide ${target}. Run task deps to validate prerequisites.")
    endif()
  endforeach()

  if(ENABLE_COVERAGE)
    find_program(GCOVR gcovr REQUIRED)
    add_custom_target(clean-coverage-counters
      COMMAND find ${CMAKE_BINARY_DIR} -name "*.gcda" -delete
      COMMENT "Cleaning stale gcov counters"
      VERBATIM
    )
    foreach(target holonight_config holonight_logging holonight_process holonight_storage
                   holonight_health holonight_agent
                   holonight-healthd holonight-agentd holonight-agent-event hn-agent-run)
      target_compile_options(${target} PRIVATE --coverage)
      target_link_options(${target} PUBLIC --coverage)
    endforeach()

    add_custom_target(coverage
      COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/coverage
      COMMAND ${GCOVR} -r ${CMAKE_SOURCE_DIR} --object-directory=${CMAKE_BINARY_DIR}
              --html-details ${CMAKE_BINARY_DIR}/coverage/index.html
              --exclude "${CMAKE_SOURCE_DIR}/tests/"
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
      COMMENT "Generating coverage report"
      VERBATIM
    )
  endif()

  add_subdirectory(tests)
  if(ENABLE_COVERAGE)
    target_compile_options(holonightd_tests PRIVATE --coverage)
    target_link_options(holonightd_tests PRIVATE --coverage)
  endif()
endif()

# ============================================================
# Installation
# ============================================================
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/config/holonightd.example.toml")
  install(FILES config/holonightd.example.toml
          DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/holonight
          RENAME holonightd.conf.example)
endif()

if(CMAKE_INSTALL_PREFIX STREQUAL "/usr" OR CMAKE_INSTALL_PREFIX STREQUAL "/usr/local")
  set(SYSTEMD_WANTED_BY "multi-user.target")
  set(HEALTHD_CONFIG_ARGUMENT " --config \"${CMAKE_INSTALL_FULL_DATADIR}/holonight/healthd.toml\"")
  set(HEALTHD_STATE_SETTINGS "StateDirectory=holonight-healthd\nWorkingDirectory=%S/holonight-healthd\n")
  install(FILES config/healthd.toml DESTINATION ${CMAKE_INSTALL_DATADIR}/holonight)
  set(AGENT_UNIT_DIR "lib/systemd/user")
  set(AGENT_SUITE_PART_OF "")
  set(SUITE_SERVICES "holonight-healthd.service")
else()
  set(SYSTEMD_WANTED_BY "default.target")
  set(AGENT_UNIT_DIR "share/systemd/user")
  set(AGENT_SUITE_PART_OF "PartOf=holonight-services.target")
  set(SUITE_SERVICES "holonight-agentd.service holonight-healthd.service")
endif()

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/systemd/holonight-agentd.service.in
  ${CMAKE_CURRENT_BINARY_DIR}/systemd/holonight-agentd.service
  @ONLY
)

configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/systemd/holonight-healthd.service.in
  ${CMAKE_CURRENT_BINARY_DIR}/systemd/holonight-healthd.service
  @ONLY
)

configure_file(systemd/holonight-services.target.in systemd/holonight-services.target @ONLY)

if(NOT DEFINED SYSTEMD_UNIT_DIR)
  if(CMAKE_INSTALL_PREFIX STREQUAL "/usr" OR CMAKE_INSTALL_PREFIX STREQUAL "/usr/local")
    if(PKG_CONFIG_FOUND)
      pkg_get_variable(SYSTEMD_SYSTEM_UNIT_DIR systemd systemdsystemunitdir)
    endif()
    if(SYSTEMD_SYSTEM_UNIT_DIR)
      set(SYSTEMD_UNIT_DIR "${SYSTEMD_SYSTEM_UNIT_DIR}")
    else()
      set(SYSTEMD_UNIT_DIR "lib/systemd/system")
    endif()
  else()
    set(SYSTEMD_UNIT_DIR "share/systemd/user")
  endif()

endif()

install(FILES
          ${CMAKE_CURRENT_BINARY_DIR}/systemd/holonight-healthd.service
          ${CMAKE_CURRENT_BINARY_DIR}/systemd/holonight-services.target
        DESTINATION ${SYSTEMD_UNIT_DIR})

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/systemd/holonight-agentd.service
        DESTINATION ${AGENT_UNIT_DIR})

# ============================================================
# Format & Tidy Targets
# ============================================================
find_program(CLANG_FORMAT clang-format)

file(GLOB_RECURSE ALL_SOURCE_FILES
    LIST_DIRECTORIES false
    CONFIGURE_DEPENDS
    include/*.h include/*.hpp apps/*.cpp apps/*.h apps/*.hpp libs/*.cpp libs/*.h libs/*.hpp tests/*.cpp tests/*.h tests/*.hpp
)

if(CLANG_FORMAT)
  add_custom_target(format
        COMMAND ${CLANG_FORMAT} -i ${ALL_SOURCE_FILES}
        COMMENT "Running clang-format"
        VERBATIM
    )
  add_custom_target(format-check
        COMMAND ${CLANG_FORMAT} --dry-run --Werror ${ALL_SOURCE_FILES}
        COMMENT "Checking clang-format"
        VERBATIM
    )
endif()

# Use the same direct compilation-database check as task tidy.
add_custom_target(tidy
  COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/scripts/quality.py" tidy --build "${CMAKE_BINARY_DIR}"
  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
  VERBATIM
)

set(SYSTEMD_USER_UNIT_DIR "${CMAKE_INSTALL_LIBDIR}/systemd/user" CACHE PATH "Systemd user unit installation directory")
configure_file(systemd/holonight-trash-cleanup.service.in systemd/holonight-trash-cleanup.service @ONLY)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/systemd/holonight-trash-cleanup.service"
    systemd/holonight-trash-cleanup.timer
    DESTINATION "${SYSTEMD_USER_UNIT_DIR}")
# Use a relative symlink and install it through CMake so the installer owns it.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/systemd/timers.target.wants")
file(CREATE_LINK ../holonight-trash-cleanup.timer
    "${CMAKE_CURRENT_BINARY_DIR}/systemd/timers.target.wants/holonight-trash-cleanup.timer" SYMBOLIC)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/systemd/timers.target.wants/holonight-trash-cleanup.timer"
    DESTINATION "${SYSTEMD_USER_UNIT_DIR}/timers.target.wants")
