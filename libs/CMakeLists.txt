# SPDX-License-Identifier: GPL-3.0-or-later
# Shared libraries configuration for holonight services

# 1. Config Library
add_library(holonight_config
    config/Application.cpp
)
target_include_directories(holonight_config
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(holonight_config
    PUBLIC
        tomlplusplus::tomlplusplus
        holonightd_project_options
        holonightd_project_warnings
)

# 2. Logging Library
add_library(holonight_logging
    logging/Logger.cpp
)
target_include_directories(holonight_logging
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(holonight_logging
    PUBLIC
        holonightd_project_options
        holonightd_project_warnings
)
if(BUILD_SYSTEMD)
    target_link_libraries(holonight_logging PRIVATE PkgConfig::LIBSYSTEMD)
endif()

# 3. Process Library
add_library(holonight_process
    process/CommandRunner.cpp
)
target_include_directories(holonight_process
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(holonight_process
    PUBLIC
        holonightd_project_options
        holonightd_project_warnings
)

# 4. Storage Library
add_library(holonight_storage
    storage/EventStore.cpp
    storage/ObservationEvent.cpp
)
target_include_directories(holonight_storage
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(holonight_storage
    PUBLIC
        nlohmann_json::nlohmann_json
        holonightd_project_options
        holonightd_project_warnings
        SQLite3::SQLite3
        holonight_logging
)

# 5. Health Library
add_library(holonight_health
    health/Daemon.cpp
    health/FilesystemScanner.cpp
    health/HealthCheckJob.cpp
    health/LlmClient.cpp
    health/MemoryCollector.cpp
    health/PacmanCollector.cpp
    health/RuleEngine.cpp
    health/StorageCollector.cpp
    health/SystemdCollector.cpp
)
target_include_directories(holonight_health
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_link_libraries(holonight_health
    PUBLIC
        nlohmann_json::nlohmann_json
        holonightd_project_options
        holonightd_project_warnings
        holonight_config
        holonight_logging
        holonight_process
        holonight_storage
)
if(BUILD_SYSTEMD)
    target_link_libraries(holonight_health PRIVATE PkgConfig::LIBSYSTEMD)
endif()

# 6. Agent Activity Library
add_library(holonight_agent
    agent/AgentActivity.cpp
    agent/ProviderNormalizer.cpp
    agent/SessionRegistry.cpp
    agent/NotificationBridge.cpp
    agent/NotificationActionBindings.cpp
    agent/ProcessAncestryReader.cpp
    agent/ShellActivationClient.cpp
)

target_include_directories(holonight_agent
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/../include
)
target_compile_definitions(holonight_agent PRIVATE
    HOLONIGHT_AGENT_ASSET_DIR="${CMAKE_INSTALL_FULL_DATADIR}/holonight/agentd")
target_link_libraries(holonight_agent
    PUBLIC
        nlohmann_json::nlohmann_json
        holonightd_project_options
        holonightd_project_warnings
        holonight_logging
)
if(BUILD_SYSTEMD)
    target_link_libraries(holonight_agent PRIVATE PkgConfig::LIBSYSTEMD)
endif()

# Core aggregation library for backwards-compatibility in tests & builds
add_library(holonightd_core INTERFACE)
target_link_libraries(holonightd_core INTERFACE
    holonight_config
    holonight_logging
    holonight_process
    holonight_storage
    holonight_health
    holonight_agent
)

add_library(holonight_trash SHARED trash/Trash.cpp trash/Policy.cpp)
set_target_properties(holonight_trash PROPERTIES EXPORT_NAME Trash SOVERSION 0 VERSION ${PROJECT_VERSION})
target_compile_features(holonight_trash PUBLIC cxx_std_23)
target_include_directories(holonight_trash PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(holonight_trash PRIVATE tomlplusplus::tomlplusplus holonightd_project_warnings)
install(TARGETS holonight_trash EXPORT HolonightTrashConfig)
install(EXPORT HolonightTrashConfig NAMESPACE Holonight:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/HolonightTrash)
install(FILES ${PROJECT_SOURCE_DIR}/include/holonightd/Trash.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/holonightd)
