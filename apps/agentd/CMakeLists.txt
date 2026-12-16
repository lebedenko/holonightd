# SPDX-License-Identifier: GPL-3.0-or-later

add_executable(holonight-agentd
    main.cpp
)

target_link_libraries(holonight-agentd
    PRIVATE
        holonightd_project_options
        holonightd_project_warnings
        holonight_agent
        holonight_logging
)

if(BUILD_SYSTEMD)
    target_link_libraries(holonight-agentd PRIVATE PkgConfig::LIBSYSTEMD)
endif()

install(TARGETS holonight-agentd
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(FILES "${PROJECT_SOURCE_DIR}/assets/agents-icons/claude-code.svg"
        "${PROJECT_SOURCE_DIR}/assets/agents-icons/codex.svg"
        "${PROJECT_SOURCE_DIR}/assets/agents-icons/kiro.svg"
        "${PROJECT_SOURCE_DIR}/assets/agents-icons/antigravity.svg"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/holonight/agentd")
