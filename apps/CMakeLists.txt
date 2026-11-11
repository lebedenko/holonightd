# SPDX-License-Identifier: GPL-3.0-or-later

add_subdirectory(healthd)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/agentd/CMakeLists.txt")
    add_subdirectory(agentd)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/agent-event/CMakeLists.txt")
    add_subdirectory(agent-event)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/agent-run/CMakeLists.txt")
    add_subdirectory(agent-run)
endif()

add_executable(holonight-trash-cleanup trash/main.cpp)
target_link_libraries(holonight-trash-cleanup PRIVATE holonight_trash holonightd_project_warnings)
file(RELATIVE_PATH TRASH_LIBRARY_PATH "${CMAKE_INSTALL_FULL_LIBEXECDIR}" "${CMAKE_INSTALL_FULL_LIBDIR}")
set_target_properties(holonight-trash-cleanup PROPERTIES INSTALL_RPATH "$ORIGIN/${TRASH_LIBRARY_PATH}")
install(TARGETS holonight-trash-cleanup DESTINATION ${CMAKE_INSTALL_LIBEXECDIR})
