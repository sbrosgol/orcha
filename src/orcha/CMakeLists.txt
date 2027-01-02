cmake_minimum_required(VERSION 3.22)

# Suppress FindBoost deprecation warning (CMake 3.30+)
# This must be set before project() for vcpkg compatibility
if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

# De-duplicate libraries on link lines where the linker allows it (CMake 3.29+).
# Without it a static dep reached both directly and transitively (e.g.
# OpenSSL::Crypto in test_new_features) is listed twice and Apple ld warns
# "ignoring duplicate libraries".
if(POLICY CMP0156)
    cmake_policy(SET CMP0156 NEW)
endif()

project(orcha VERSION 2.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# vcpkg integration (if present)
if(DEFINED ENV{VCPKG_ROOT} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
endif()

find_package(Boost REQUIRED COMPONENTS thread system)
find_package(OpenSSL REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(boost_url CONFIG REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

include_directories(${CMAKE_SOURCE_DIR})

# Generate version header from template
configure_file(
    ${CMAKE_SOURCE_DIR}/core/Version.hpp.in
    ${CMAKE_BINARY_DIR}/generated/core/Version.hpp
    @ONLY
)
include_directories(${CMAKE_BINARY_DIR}/generated)

# Core libraries
add_library(core STATIC
        core/ICommand.hpp
        core/CommandRegistry.cpp
        core/CommandRegistry.hpp
        core/PluginManager.cpp
        core/PluginManager.hpp
        core/PluginDenylist.hpp
        core/PluginSources.hpp
)

add_library(logger STATIC
        utils/Logger.cpp
        utils/Logger.hpp
)

add_library(config STATIC
        config/YamlConfiguration.cpp
        config/YamlConfiguration.hpp
        config/IConfiguration.hpp
        config/PluginUploadConfig.hpp
)

target_link_libraries(core PUBLIC nlohmann_json::nlohmann_json)
target_link_libraries(config PUBLIC yaml-cpp::yaml-cpp nlohmann_json::nlohmann_json PRIVATE yaml_json)

# Header-only utils library (modern CMake!)
add_library(utils INTERFACE)
target_include_directories(utils INTERFACE ${CMAKE_SOURCE_DIR}/utils)

# YAML <-> JSON for definitions. yaml-cpp stays PRIVATE: YamlJson.hpp does not
# include it, so the HTTP layer (agent/HttpBody.hpp) builds without it.
add_library(yaml_json STATIC
        utils/YamlJson.cpp
        utils/YamlJson.hpp
)
target_link_libraries(yaml_json PUBLIC nlohmann_json::nlohmann_json PRIVATE yaml-cpp::yaml-cpp)

# Plugin upload: signature/format checks and staged install. OpenSSL stays
# PRIVATE (PluginPackage.hpp/PluginInstaller.hpp do not include it).
add_library(plugin_install STATIC
        core/PluginPackage.cpp
        core/PluginPackage.hpp
        core/PluginInstaller.cpp
        core/PluginInstaller.hpp
)
target_link_libraries(plugin_install PUBLIC core logger PRIVATE OpenSSL::Crypto)

add_library(workflow STATIC
        workflow/WorkflowEngine.cpp
        workflow/WorkflowEngine.hpp
        workflow/IWorkflowEngine.hpp
        workflow/IdempotencyKey.cpp
        workflow/IdempotencyKey.hpp
        workflow/Expression.cpp
        workflow/Expression.hpp
)
# OpenSSL: HMAC for step idempotency keys (IdempotencyKey.hpp does not include it).
target_link_libraries(workflow PUBLIC core utils logger PRIVATE yaml_json OpenSSL::Crypto)

# Jobs persistence (SQLite-backed job/run store + execution service)
add_library(jobs STATIC
        jobs/IJobStore.hpp
        jobs/SqliteJobStore.cpp
        jobs/SqliteJobStore.hpp
        jobs/JobService.hpp
        jobs/RunJobCommand.hpp
        jobs/CronExpr.hpp
        jobs/JobScheduler.cpp
        jobs/JobScheduler.hpp
        jobs/RunQueue.cpp
        jobs/RunQueue.hpp
        jobs/FieldCipher.cpp
        jobs/FieldCipher.hpp
)
# OpenSSL: AES-GCM for run arguments/outputs at rest (FieldCipher.hpp does not include it).
target_link_libraries(jobs PUBLIC core workflow logger
        unofficial::sqlite3::sqlite3 PRIVATE OpenSSL::Crypto)

# The built-in ai step: provider-neutral model requests (docs/ai-steps.md).
add_library(ai STATIC
        config/AiConfig.hpp
        ai/AiCommand.cpp
        ai/AiCommand.hpp
        ai/ModelClient.cpp
        ai/ModelClient.hpp
        ai/OpenAiCompatible.cpp
        ai/OutputSchema.cpp
        ai/OutputSchema.hpp
)
# OpenSSL: HTTPS through commands/HttpClient.hpp (ModelClient.hpp does not include it).
target_link_libraries(ai PUBLIC core workflow Boost::url PRIVATE Boost::system OpenSSL::SSL OpenSSL::Crypto)

add_library(agent STATIC
        agent/CommandAgent.cpp
        agent/CommandAgent.hpp
        agent/HttpServer.cpp
        agent/HttpServer.hpp
        agent/Http.hpp
        agent/HttpJson.hpp
        agent/HttpBody.hpp
        agent/IRouteHandler.hpp
        agent/AuthMiddleware.hpp
        agent/AdminAccount.cpp
        agent/AdminAccount.hpp
        agent/routes/SetupRoute.hpp
        agent/dashboard_embedded.hpp
        agent/routes/HealthRoute.hpp
        agent/routes/WorkflowRoute.hpp
        agent/routes/SwaggerRoute.hpp
        agent/routes/PluginAdminRoute.hpp
        agent/routes/JobRoute.hpp
        agent/routes/DefinitionRoute.hpp
        agent/routes/PluginUploadRoute.hpp
        agent/routes/CircuitBreakerRoute.hpp
        agent/routes/DashboardRoute.hpp
)



# Boost.Beast (header-only) powers the HTTP server; needs Boost::system + threads.
target_link_libraries(agent PUBLIC core workflow jobs yaml_json plugin_install Boost::thread Boost::system logger)
# Admin account hashing (PBKDF2); AdminAccount.hpp does not include OpenSSL.
target_link_libraries(agent PRIVATE OpenSSL::Crypto)

# Main executable
add_executable(orcha
        main.cpp
)
target_link_libraries(orcha PRIVATE agent config ai)

target_precompile_headers(core PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
target_precompile_headers(agent PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
target_precompile_headers(workflow PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
target_precompile_headers(config PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
target_precompile_headers(ai PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
target_precompile_headers(jobs PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
target_precompile_headers(orcha PRIVATE ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
# `logger` is a small, dependency-light library; skip PCH there (it's only
# two TUs, so the missed savings are negligible).

# --- Automatically add all command plugins from /commands ---
# Each plugin builds into ${CMAKE_BINARY_DIR}/commands/<Name>/ so its
# manifest.json sits beside the shared library (the plugin discovery
# matches them by directory).
file(GLOB COMMAND_DIRS RELATIVE "${CMAKE_SOURCE_DIR}/commands" "${CMAKE_SOURCE_DIR}/commands/*")

foreach(subdir ${COMMAND_DIRS})
    if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/commands/${subdir}")
        if(EXISTS "${CMAKE_SOURCE_DIR}/commands/${subdir}/CMakeLists.txt")
            add_subdirectory(commands/${subdir})
            message(STATUS "Added command plugin: ${subdir}")
            if(TARGET ${subdir})
                set_target_properties(${subdir} PROPERTIES
                    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/commands/${subdir}"
                    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/commands/${subdir}")
                # Reuse the project PCH: every plugin pulls in nlohmann/json via
                # core/ICommand.hpp, which is the single biggest parse cost.
                target_precompile_headers(${subdir} PRIVATE
                    ${CMAKE_SOURCE_DIR}/orcha_pch.hpp)
            endif()
            if(EXISTS "${CMAKE_SOURCE_DIR}/commands/${subdir}/manifest.json")
                configure_file(
                    "${CMAKE_SOURCE_DIR}/commands/${subdir}/manifest.json"
                    "${CMAKE_BINARY_DIR}/commands/${subdir}/manifest.json"
                    COPYONLY)
            endif()
        endif()
    endif()
endforeach()

message(STATUS "Registered command plugins from commands/ directory.")

if(NOT WIN32)
    target_link_libraries(core PUBLIC dl)
endif()

# Test executable for dependency resolver
# core exposes nlohmann_json transitively (PUBLIC), so it is not listed again.
add_executable(test_dependency_resolver
        tests/test_dependency_resolver_main.cpp
)
target_link_libraries(test_dependency_resolver PRIVATE core)

# Test executable for new architecture features.
# workflow brings core (+nlohmann_json, logger, utils), agent brings yaml_json and
# config brings yaml-cpp transitively, so only the direct deps are listed
# here to avoid duplicate-library link warnings.
add_executable(test_new_features
        tests/test_new_features_main.cpp
)
# jobs brings workflow/core/nlohmann_json/sqlite transitively; config brings yaml-cpp;
# agent brings the HTTP server (Boost.Beast) for the shutdown tests.
target_link_libraries(test_new_features PRIVATE agent config ai OpenSSL::Crypto   # agent brings jobs; ai brings Boost::url; OpenSSL signs test uploads
        OpenSSL::SSL)   # commands/HttpClient.hpp (limit tests)
# Lets tests read checked-in files (e.g. orcha.yaml.example).
target_compile_definitions(test_new_features PRIVATE ORCHA_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Test-only plugin used by the registry lifetime regression test (a command that
# is still executing when it is unregistered).
add_library(orcha_test_slow_plugin MODULE tests/plugins/SlowTestPlugin.cpp)
target_link_libraries(orcha_test_slow_plugin PRIVATE nlohmann_json::nlohmann_json)
add_dependencies(test_new_features orcha_test_slow_plugin)
target_compile_definitions(test_new_features PRIVATE
        ORCHA_TEST_SLOW_PLUGIN_PATH="$<TARGET_FILE:orcha_test_slow_plugin>")

# Same plugin built without the ABI export, as a pre-versioning plugin would be;
# the registry must refuse to load it.
add_library(orcha_test_legacy_plugin MODULE tests/plugins/SlowTestPlugin.cpp)
target_link_libraries(orcha_test_legacy_plugin PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(orcha_test_legacy_plugin PRIVATE ORCHA_TEST_LEGACY_ABI)
add_dependencies(test_new_features orcha_test_legacy_plugin)
target_compile_definitions(test_new_features PRIVATE
        ORCHA_TEST_LEGACY_PLUGIN_PATH="$<TARGET_FILE:orcha_test_legacy_plugin>")

# Same plugin with the current ABI version but another build fingerprint
# (standard library / language mode / JSON library); the registry must refuse it.
add_library(orcha_test_foreign_plugin MODULE tests/plugins/SlowTestPlugin.cpp)
target_link_libraries(orcha_test_foreign_plugin PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(orcha_test_foreign_plugin PRIVATE ORCHA_TEST_FOREIGN_FINGERPRINT)
add_dependencies(test_new_features orcha_test_foreign_plugin)
target_compile_definitions(test_new_features PRIVATE
        ORCHA_TEST_FOREIGN_PLUGIN_PATH="$<TARGET_FILE:orcha_test_foreign_plugin>")

# Same plugin, but its command is always "echo" whatever it is named: a plugin
# claiming a command it was not named (or signed) for; the loader must refuse it.
add_library(orcha_test_impostor_plugin MODULE tests/plugins/SlowTestPlugin.cpp)
target_link_libraries(orcha_test_impostor_plugin PRIVATE nlohmann_json::nlohmann_json)
target_compile_definitions(orcha_test_impostor_plugin PRIVATE ORCHA_TEST_COMMAND_NAME="echo")
add_dependencies(test_new_features orcha_test_impostor_plugin)
target_compile_definitions(test_new_features PRIVATE
        ORCHA_TEST_IMPOSTOR_PLUGIN_PATH="$<TARGET_FILE:orcha_test_impostor_plugin>")

# Never ASan-instrument these fixtures. The upload tests load copies of
# them in turn at the same address (install, refused legacy upgrade, rollback
# reload), and ASan on macOS does not unregister an unloaded image's globals:
# the reloaded plugin's own string literals are then reported as
# global-buffer-overflow, which aborted every sanitizer run of the suite.
# The host code under test (registry, installer, lifetimes) stays instrumented,
# and use after unload still faults because the image is unmapped.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(orcha_test_slow_plugin PRIVATE -fno-sanitize=address)
    target_compile_options(orcha_test_legacy_plugin PRIVATE -fno-sanitize=address)
    target_compile_options(orcha_test_impostor_plugin PRIVATE -fno-sanitize=address)
    target_compile_options(orcha_test_foreign_plugin PRIVATE -fno-sanitize=address)
endif()

# Timeout/cancellation tests drive the real shell_exec and http_request plugins.
foreach(plugin ShellExec HttpRequest)
    if(TARGET ${plugin})
        add_dependencies(test_new_features ${plugin})
        string(TOUPPER ${plugin} plugin_upper)
        target_compile_definitions(test_new_features PRIVATE
                ORCHA_TEST_${plugin_upper}_PATH="$<TARGET_FILE:${plugin}>")
    endif()
endforeach()