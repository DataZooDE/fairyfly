# Set vcpkg triplet for static linking
set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")

# Set toolchain file - must be before project() call
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VCPKG_ROOT})
        file(TO_CMAKE_PATH "$ENV{VCPKG_ROOT}" VCPKG_ROOT_PATH)
        set(CMAKE_TOOLCHAIN_FILE "${VCPKG_ROOT_PATH}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "" FORCE)
    elseif(EXISTS "C:/Users/jr/Desktop/Projects/vcpkg/scripts/buildsystems/vcpkg.cmake")
        set(CMAKE_TOOLCHAIN_FILE "C:/Users/jr/Desktop/Projects/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "" FORCE)
    endif()
endif()

cmake_minimum_required(VERSION 3.20)

# Set vcpkg root for package location
if(NOT DEFINED VCPKG_INSTALLED_DIR)
    set(VCPKG_INSTALLED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg_installed" CACHE STRING "vcpkg installed directory")
endif()

# Force static linking on Windows
if(WIN32)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

# Set the project name and version: calendar version YYYY.MM.DD, or YYYY.MM.DD.N (N >= 1) for a further release on
# the same day. Keep it equal to FAIRYFLY_VERSION in src/include/version.h and "version" in vcpkg.json
# (packaging/set_version.ps1 sets all three; configuring fails when they differ). Here and in vcpkg.json the plain
# numbers (2026.10.5), in version.h the zero-padded form (2026.10.05) that --version prints and the tag uses.
project(fairyfly VERSION 2026.12.25.1 LANGUAGES CXX)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/calendar_version.cmake)
fairyfly_check_calendar_version("${PROJECT_VERSION}")   # a real date (2026.2.30 is refused), N 1..99
math(EXPR _ff_minor "${PROJECT_VERSION_MINOR}")
math(EXPR _ff_patch "${PROJECT_VERSION_PATCH}")
if(_ff_minor LESS 10)
    set(_ff_minor "0${_ff_minor}")
endif()
if(_ff_patch LESS 10)
    set(_ff_patch "0${_ff_patch}")
endif()
# zero-padded calendar form, as FAIRYFLY_VERSION prints it (2026.09.30, 2026.10.24.1)
set(FAIRYFLY_VERSION_STRING "${PROJECT_VERSION_MAJOR}.${_ff_minor}.${_ff_patch}")
if(NOT "${PROJECT_VERSION_TWEAK}" STREQUAL "")
    math(EXPR _ff_tweak "${PROJECT_VERSION_TWEAK}")
    if(_ff_tweak GREATER 65535)
        message(FATAL_ERROR "same-day release number ${_ff_tweak} does not fit a Windows version field (max 65535)")
    endif()
    string(APPEND FAIRYFLY_VERSION_STRING ".${_ff_tweak}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/include/version.h vcpkg.json)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/include/version.h" _ff_header)
string(REGEX MATCH "FAIRYFLY_VERSION = \"([0-9.]+)\"" _ff_match "${_ff_header}")
if(NOT CMAKE_MATCH_1 STREQUAL FAIRYFLY_VERSION_STRING)
    message(FATAL_ERROR "src/include/version.h has FAIRYFLY_VERSION \"${CMAKE_MATCH_1}\", CMakeLists.txt ${FAIRYFLY_VERSION_STRING}: set both (and vcpkg.json) with packaging/set_version.ps1")
endif()
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg.json" _ff_manifest)
string(JSON _ff_vcpkg_version GET "${_ff_manifest}" version)
if(NOT _ff_vcpkg_version STREQUAL PROJECT_VERSION)  # both plain numbers (2026.10.5): vcpkg refuses leading zeros
    message(FATAL_ERROR "vcpkg.json has version \"${_ff_vcpkg_version}\", CMakeLists.txt ${PROJECT_VERSION}: set both (and version.h) with packaging/set_version.ps1")
endif()
# Release (built from the tag v<version>) or development build: the shown version gets "-dev+<short commit>" for the
# latter (cmake/build_kind.cmake, include/build_version.h); the numbers above and every package version stay as they are.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_kind.cmake)
fairyfly_build_kind("${FAIRYFLY_VERSION_STRING}" FAIRYFLY_BUILD_RELEASE FAIRYFLY_BUILD_COMMIT FAIRYFLY_DISPLAY_VERSION)
if(FAIRYFLY_BUILD_RELEASE)
    set(FAIRYFLY_BUILD_RELEASE_CXX true)
    message(STATUS "fairyfly ${FAIRYFLY_DISPLAY_VERSION} (release build)")
else()
    set(FAIRYFLY_BUILD_RELEASE_CXX false)
    message(STATUS "fairyfly ${FAIRYFLY_DISPLAY_VERSION} (development build; FAIRYFLY_BUILD_KIND=${FAIRYFLY_BUILD_KIND})")
endif()
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/build_info.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/build_info.cpp @ONLY)

# Require C++20
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Enable SEH (Structured Exception Handling) for catching OS-level exceptions
# /EHa enables both C++ exceptions and SEH with proper unwinding
if(MSVC)
    add_compile_options(/EHa)
    # Enable multiprocessor compilation - uses all available CPU cores
    add_compile_options(/MP)
endif()

# Group generated projects in Visual Studio
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# Use ccache if it is available with the selected generator
find_program(CCACHE_PROGRAM ccache)
if(CCACHE_PROGRAM)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    message(STATUS "Using ccache: ${CCACHE_PROGRAM}")
endif()

# Set default build type to Release if not specified
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Output directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# Find packages via vcpkg
find_package(CLI11 CONFIG REQUIRED)
find_package(CImg CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(PNG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)  # libffl: TLS to the cloud gateway, ES256 verification of call assertions

# Vendored datazoo-link (Layer 1 core synced via scripts/sync_datazoo_link.py - do not edit the copy):
add_subdirectory(${CMAKE_SOURCE_DIR}/third_party/datazoo-link/datazoo-link-core)

# libffl (third_party/libffl, vendored from the gateway with scripts/sync_libffl.py - do not edit the copy):
# ffl/1 link protocol, call assertion verification, pairing, DPAPI-protected device state, the link agent.
# Reuses datazoo::link_core for strict JSON / RFC 8785 JCS / JWS (Phase 5).
include(${CMAKE_SOURCE_DIR}/third_party/libffl/SOURCES.cmake)
add_library(ffl STATIC ${LIBFFL_SOURCES})
target_include_directories(ffl PUBLIC ${CMAKE_SOURCE_DIR}/third_party/libffl/src)
target_include_directories(ffl SYSTEM PUBLIC ${CMAKE_SOURCE_DIR}/third_party/libffl/third_party/cpp-httplib
                                              ${CMAKE_SOURCE_DIR}/third_party/libffl/third_party/qrcodegen)
# CPPHTTPLIB_HEADER_MAX_LENGTH: github.com's redirect to a release asset carries a ~9 KB Content-Security-Policy header
# (2026-10-24), more than cpp-httplib's default 8 KiB line limit, and `fairyfly update` failed with "Failed to read
# connection".
target_compile_definitions(ffl PUBLIC CPPHTTPLIB_OPENSSL_SUPPORT CPPHTTPLIB_TCP_NODELAY=true
                                      CPPHTTPLIB_WEBSOCKET_MAX_PAYLOAD_LENGTH=8454144 CPPHTTPLIB_HEADER_MAX_LENGTH=65536)
target_link_libraries(ffl PUBLIC datazoo::link_core OpenSSL::SSL OpenSSL::Crypto nlohmann_json::nlohmann_json yaml-cpp::yaml-cpp spdlog::spdlog)
if(WIN32)
    target_link_libraries(ffl PUBLIC ws2_32 mswsock crypt32 user32 shell32)
endif()

# Platform-specific settings
if(WIN32)
    # Windows-specific settings for COM support
    add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()

# Enable PNG support in CImg
add_compile_definitions(cimg_use_png)

# Include directories
include_directories(${CMAKE_SOURCE_DIR}/src)

# Core library sources (shared between main executable and tests)
set(FAIRYFLY_LIB_SOURCES
    src/action_status.cpp
    src/hang_detector.cpp
    src/hang_watch.cpp
    src/startup_settings.cpp
    src/startup_assistant.cpp
    src/startup_prompt_win32.cpp
    src/sap_logon_entries.cpp
    src/sap_scripting_setup.cpp
    src/sap_scripting_setup_win32.cpp
    src/session_preparation.cpp
    src/startup_coordination.cpp
    src/field_fill_info.cpp
    src/fill_fields.cpp
    src/tab_guard.cpp
    src/server_clock.cpp
    src/read_only_guard.cpp
    src/read_only_rules.cpp
    src/gui_rules.cpp
    src/tree_navigation.cpp
    src/screen_diff.cpp
    src/cli_entry.cpp
    src/audit_log.cpp
    src/build_version.cpp
    src/audit_retention.cpp
    src/cli_handler_audit.cpp
    src/automation_engine.cpp
    src/com/wrapper.cpp
    src/com/wrapper_helpers.cpp
    src/com/element.cpp
    src/com/tree_view.cpp
    src/com/control_views.cpp
    src/com/window.cpp
    src/com/session.cpp
    src/com/connection.cpp
    src/com/application.cpp
    src/com_automation_engine.cpp
    src/trace.cpp
    src/cli_handler.cpp
    src/cli_handler_doctor.cpp
    src/doctor_checks.cpp
    src/screen_filter.cpp
    src/output_format.cpp
    src/connection_manager.cpp
    src/sap_gui_base.cpp
    src/element_type_registry.cpp
    src/screen_element_collector.cpp
    src/table_data_extractor.cpp
    src/formatters/table_formatter.cpp
    src/formatters/markdown_table_formatter.cpp
    src/formatters/toon_encoder.cpp
    src/string_utils.cpp
    src/base64.cpp
    src/semantic_classifier.cpp
    src/sensitive_data.cpp
    src/display_text_policy.cpp
    src/element_metadata_builder.cpp
    src/html_viewer_reader.cpp
    src/object_tree_diag.cpp
    src/object_tree.cpp
    src/bulk_screen_reader.cpp
    src/element_renderer_registry.cpp
    src/element_renderers.cpp
    src/grid_analyzer.cpp
    src/formatters/grid_renderer.cpp
    src/formatters/screen_markdown_formatter.cpp
    src/formatters/compact_json.cpp
    src/connection_launcher.cpp
    src/login_flow.cpp
    src/screenshot_handler.cpp
    src/screen_reader.cpp
    src/element_metadata_extractor.cpp
    src/commands/command_registry.cpp
    src/commands/attach_command.cpp
    src/commands/launch_command.cpp
    src/commands/login_command.cpp
    src/commands/disconnect_command.cpp
    src/commands/connections_command.cpp
    src/commands/tcode_command.cpp
    src/commands/click_command.cpp
    src/commands/fill_command.cpp
    src/commands/get_command.cpp
    src/commands/list_command.cpp
    src/commands/screen_command.cpp
    src/commands/mcp_command.cpp
    src/commands/link_command.cpp
    src/commands/update_command.cpp
    src/commands/proxy_command.cpp
    src/commands/menu_command.cpp
    src/commands/command_groups.cpp
    src/commands/cli_app.cpp
    src/command_table.cpp
    src/commands/press_f4_command.cpp
    src/commands/doctor_command.cpp
    src/commands/send_key_command.cpp
    src/commands/close_command.cpp
    src/commands/batch_command.cpp
    src/com_automation_engine_actions.cpp
    src/cli_handler_window_actions.cpp
    src/cli_handler_credentials.cpp
    src/credential_store.cpp
    src/credential_resolver.cpp
    src/console_prompt.cpp
    src/console_output.cpp
    src/commands/credentials_command.cpp
    src/menu_label.cpp
    src/menu_navigation.cpp
    src/mcp/json_rpc.cpp
    src/mcp/transport.cpp
    src/mcp/server.cpp
    src/mcp/policy.cpp
    src/mcp/tool_catalog.cpp
    src/mcp/tool_catalog_write.cpp
    src/mcp/result_shaper.cpp
    src/mcp/dispatcher.cpp
    src/mcp/mcp_audit.cpp
    src/mcp/run_mcp.cpp
    src/link/main_thread_tools.cpp
    src/link/link_runner.cpp
    src/link/link_control.cpp
    src/link/link_console.cpp
    src/link/link_tray_entry.cpp
    src/link/desktop_approval.cpp
    src/link/desktop_approval_win32.cpp
    src/link/trail_recorder.cpp
    src/link/trail_screen_source.cpp
    src/link/system_proxy.cpp
    src/link/system_proxy_win32.cpp
    src/link/proxy_config.cpp
    src/link/proxy_sources_win32.cpp
    src/link/proxy_cli.cpp
    src/tray/proxy_window.cpp
    src/tray/proxy_window_win32.cpp
    src/tray/pair_window.cpp
    src/tray/pair_window_win32.cpp
    src/update/update_model.cpp
    src/update/updater.cpp
    src/mcp/http_tray_runner.cpp
    src/system/powershell_runner.cpp
    src/system/window_owner.cpp
    src/system/sap_gui_process.cpp
    src/system/process_probe.cpp
    src/system/cert_scripts.cpp
    src/setup/setup_validators.cpp
    src/setup/setup_model.cpp
    src/setup/setup_service.cpp
    src/setup/http_sys_config_win.cpp
    src/setup/cert_store_win.cpp
    src/setup/firewall_win.cpp
    src/setup/elevator_win.cpp
    src/setup/system_probe_win.cpp
    src/setup/winhttp_client.cpp
    src/setup/http_probe.cpp
    src/setup/verify_win.cpp
    src/setup/setup_doctor.cpp
    src/auth/crypto.cpp
    src/auth/ip.cpp
    src/auth/secret_backend.cpp
    src/auth/token_store.cpp
    src/auth/authenticator.cpp
    src/auth/scopes.cpp
    src/auth/authorize.cpp
    src/auth/token_cli.cpp
    src/commands/mcp_token_command.cpp
    src/mcp/call_executor.cpp
    src/mcp/session_executor_pool.cpp
    src/mcp/session_route_plan.cpp
    src/mcp/session_route_coordinator.cpp
    src/mcp/session_worker_protocol.cpp
    src/mcp/session_worker_main.cpp
    src/mcp/session_worker_process.cpp
    src/mcp/session_worker_broker.cpp
    src/mcp/session_worker_provider.cpp
    src/mcp/session_leases.cpp
    src/mcp/protocol_session.cpp
    src/mcp/http_endpoint.cpp
    src/mcp/http_sys_mapping.cpp
    src/mcp/http_sys_server.cpp
    src/mcp/http_auth.cpp
    src/config/environment.cpp
    src/config/data_dir.cpp
    src/config/mcp_config.cpp
    src/config/client_config.cpp
    src/config/mcp_doctor.cpp
    src/tray/tray_model.cpp
    src/tray/tray_controller.cpp
    src/tray/link_tray.cpp
    src/tray/tray_win32.cpp
    src/commands/mcp_config_command.cpp
    src/commands/mcp_client_config_command.cpp
    src/commands/mcp_doctor_command.cpp
    src/commands/mcp_setup_command.cpp
)

# Create static library for core functionality (compiled once, linked by both exe and tests)
add_library(fairyfly_core STATIC ${FAIRYFLY_LIB_SOURCES})
# the build kind and commit (configured above): only this file is compiled again when HEAD moves
target_sources(fairyfly_core PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated/build_info.cpp)

if(MSVC)
    target_precompile_headers(fairyfly_core PRIVATE
        <nlohmann/json.hpp>
        <spdlog/spdlog.h>
        <fmt/format.h>
    )
endif()

# Set library properties
target_include_directories(fairyfly_core PUBLIC ${CMAKE_SOURCE_DIR}/src)

# The publisher `fairyfly update apply` accepts: O= and C= of the release's Authenticode leaf certificate (compared
# normalised, not the whole subject). A fork that signs its own releases sets its own (docs/SIGNING.md, "Updates").
set(FAIRYFLY_UPDATE_SIGNER_ORGANIZATION "DataZoo GmbH" CACHE STRING "Organisation (O=) an update must be signed by")
set(FAIRYFLY_UPDATE_SIGNER_COUNTRY "DE" CACHE STRING "Country (C=) of the update signer; empty: not checked")
if(FAIRYFLY_UPDATE_SIGNER_ORGANIZATION STREQUAL "")
    message(FATAL_ERROR "FAIRYFLY_UPDATE_SIGNER_ORGANIZATION must not be empty (it would accept no signed update)")
endif()
target_compile_definitions(fairyfly_core PUBLIC
    "FAIRYFLY_UPDATE_SIGNER_ORGANIZATION=\"${FAIRYFLY_UPDATE_SIGNER_ORGANIZATION}\""
    "FAIRYFLY_UPDATE_SIGNER_COUNTRY=\"${FAIRYFLY_UPDATE_SIGNER_COUNTRY}\"")

# How the build is installed (include/packaging.h, docs/MSIX.md): msi = the per-user MSI (packaging/fairyfly.wxs), which
# updates itself from the GitHub releases and starts the trays through HKCU Run values; msix = a Microsoft Store package:
# read-only, updated by the Store, the link tray started at logon by the StartupTask of packaging/msix/AppxManifest.xml.in.
set(FAIRYFLY_PACKAGE "msi" CACHE STRING "Installer this build is for: msi (default) or msix (Microsoft Store)")
set_property(CACHE FAIRYFLY_PACKAGE PROPERTY STRINGS msi msix)
if(NOT FAIRYFLY_PACKAGE MATCHES "^(msi|msix)$")
    message(FATAL_ERROR "FAIRYFLY_PACKAGE is \"${FAIRYFLY_PACKAGE}\": msi or msix")
endif()
if(FAIRYFLY_PACKAGE STREQUAL "msix")
    target_compile_definitions(fairyfly_core PUBLIC FAIRYFLY_PACKAGE_MSIX=1)
    # The package manifest, rendered into the build tree for MakeAppx (packaging/msix/New-MsixLayout.ps1, docs/MSIX.md).
    # The identity defaults to fairyfly's Partner Center product identity (cmake/msix_manifest.cmake); -D overrides it.
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/msix_manifest.cmake)
    set(FAIRYFLY_MSIX_IDENTITY_NAME "${FAIRYFLY_MSIX_DEFAULT_IDENTITY_NAME}" CACHE STRING
        "MSIX Identity Name (Partner Center: Package/Identity/Name)")
    set(FAIRYFLY_MSIX_PUBLISHER "${FAIRYFLY_MSIX_DEFAULT_PUBLISHER}" CACHE STRING
        "MSIX Identity Publisher (Partner Center: Package/Identity/Publisher, CN=...)")
    set(FAIRYFLY_MSIX_PUBLISHER_DISPLAY_NAME "${FAIRYFLY_MSIX_DEFAULT_PUBLISHER_DISPLAY_NAME}" CACHE STRING
        "MSIX PublisherDisplayName (Partner Center: Package/Properties/PublisherDisplayName)")
    fairyfly_msix_version(FAIRYFLY_MSIX_VERSION "${PROJECT_VERSION}")
    fairyfly_render_msix_manifest("${CMAKE_CURRENT_SOURCE_DIR}/packaging/msix/AppxManifest.xml.in"
        "${CMAKE_BINARY_DIR}/msix/AppxManifest.xml" "${FAIRYFLY_MSIX_VERSION}" "${FAIRYFLY_MSIX_IDENTITY_NAME}"
        "${FAIRYFLY_MSIX_PUBLISHER}" "${FAIRYFLY_MSIX_PUBLISHER_DISPLAY_NAME}")
    message(STATUS "fairyfly package: msix ${FAIRYFLY_MSIX_VERSION} (no self-update, StartupTask autostart)")
else()
    target_compile_definitions(fairyfly_core PUBLIC FAIRYFLY_PACKAGE_MSIX=0)
endif()

# Link library dependencies
target_link_libraries(fairyfly_core PUBLIC
    ffl
    CLI11::CLI11
    CImg::CImg
    ZLIB::ZLIB
    PNG::PNG
    nlohmann_json::nlohmann_json
    spdlog::spdlog
    fmt::fmt
    yaml-cpp::yaml-cpp
)

# Windows-specific COM libraries
if(WIN32)
    target_link_libraries(fairyfly_core PUBLIC
        ole32
        oleaut32
        gdi32
        user32
        uiautomationcore
        advapi32
        bcrypt
        ws2_32
        httpapi
        crypt32
        wintrust
        winhttp
        secur32
        shell32
        ws2_32
        wtsapi32
    )
endif()

# Compiler warnings for library
if(MSVC)
    target_compile_options(fairyfly_core PRIVATE /W4)
else()
    target_compile_options(fairyfly_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

# Create executable (only main.cpp, links against library)
if(WIN32)
    # Executable and tray icon resources (assets/icons via src/tray/fairyfly.rc; regenerate with assets/generate_icons.py)
    enable_language(RC)
    # Version information (ProductName "fairyfly", calendar version) embedded in fairyfly.exe: used for code signing
    # (product name = project name, product version consistent across builds). FAIRYFLY_VERSION_STRING is checked
    # against version.h above; the binary FILEVERSION/PRODUCTVERSION carry the same-day release N as 4th field.
    math(EXPR FAIRYFLY_VER_MAJOR "${PROJECT_VERSION_MAJOR}")
    math(EXPR FAIRYFLY_VER_MINOR "${PROJECT_VERSION_MINOR}")
    math(EXPR FAIRYFLY_VER_PATCH "${PROJECT_VERSION_PATCH}")
    set(FAIRYFLY_VER_TWEAK 0)
    if(NOT "${PROJECT_VERSION_TWEAK}" STREQUAL "")
        math(EXPR FAIRYFLY_VER_TWEAK "${PROJECT_VERSION_TWEAK}")
    endif()
    set(FAIRYFLY_RC_NAME fairyfly)
    set(FAIRYFLY_RC_DESCRIPTION "fairyfly - SAP GUI automation CLI and MCP server")
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/version_info.rc.in ${CMAKE_CURRENT_BINARY_DIR}/version_info.rc @ONLY)
    add_executable(fairyfly src/main.cpp src/tray/fairyfly.rc ${CMAKE_CURRENT_BINARY_DIR}/version_info.rc)

    # fairyfly-tray.exe: a Windows-subsystem starter for the trays, so the Start menu and the autostart open no console
    # window (fairyfly.exe is a console program). Nothing of fairyfly_core; shipped next to fairyfly.exe by the MSI.
    set(FAIRYFLY_RC_NAME fairyfly-tray)
    set(FAIRYFLY_RC_DESCRIPTION "fairyfly - starts the fairyfly tray")
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/version_info.rc.in ${CMAKE_CURRENT_BINARY_DIR}/version_info_tray.rc @ONLY)
    add_executable(fairyfly_tray WIN32 src/tray_launcher/fairyfly_tray.cpp src/tray_launcher/fairyfly_tray.rc
                   ${CMAKE_CURRENT_BINARY_DIR}/version_info_tray.rc)
    set_target_properties(fairyfly_tray PROPERTIES OUTPUT_NAME fairyfly-tray)
    target_compile_definitions(fairyfly_tray PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(fairyfly_tray PRIVATE /W4 /utf-8)
    target_link_libraries(fairyfly_tray PRIVATE shell32 user32 advapi32)
    add_dependencies(fairyfly fairyfly_tray)   # building fairyfly also builds its tray starter (CI, Makefile)
else()
    add_executable(fairyfly src/main.cpp)
endif()

# Link executable against core library (all dependencies inherited)
target_link_libraries(fairyfly PRIVATE fairyfly_core)

# The Visual Studio output path can have path-specific SAP GUI ROT attachment
# problems on this workstation. Stage the runnable binary away from build
# intermediates after every link; copy_if_different keeps this inexpensive.
add_custom_command(TARGET fairyfly POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/bin/$<CONFIG>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:fairyfly>"
            "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/$<TARGET_FILE_NAME:fairyfly>"
    VERBATIM
)

# Enable testing
enable_testing()

# Add subdirectories
add_subdirectory(tests)

# Installation rules
install(TARGETS fairyfly
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
)

# CPack configuration for packaging
set(CPACK_PACKAGE_NAME "fairyfly")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "LLM-powered SAP GUI automation CLI")
set(CPACK_PACKAGE_VENDOR "fairyfly")
include(CPack)
