# Builds GitUnreal's core without Unreal: the library, its tests and the gitunreal command-line tool.
# The same sources are compiled by Unreal's build tool as the GitUnrealCore module of the plugin.
#
#   cmake -S . -B build
#   cmake --build build --config Release
#   ctest --test-dir build -C Release --output-on-failure

cmake_minimum_required(VERSION 3.20)
project(GitUnreal LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static runtime: gitunreal.exe runs without the Visual C++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(NOT WIN32)
	message(FATAL_ERROR "GitUnreal's core builds on Windows for now; Mac and Linux support is still to come.")
endif()

set(CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/Plugins/GitUnreal/Source/GitUnrealCore)

# Every core source except the Unreal module glue, which only Unreal builds.
file(GLOB CORE_SOURCES CONFIGURE_DEPENDS ${CORE_DIR}/Private/*.cpp)
list(FILTER CORE_SOURCES EXCLUDE REGEX ".*/GitUnrealCoreModule\\.cpp$")

add_library(GitUnrealCore STATIC ${CORE_SOURCES})
target_include_directories(GitUnrealCore PUBLIC ${CORE_DIR}/Public PRIVATE ${CORE_DIR}/Private)
target_link_libraries(GitUnrealCore PUBLIC winhttp)
target_compile_definitions(GitUnrealCore PUBLIC UNICODE _UNICODE)

if(MSVC)
	# Strict warnings, as errors, so the CMake build catches what Unreal's stricter settings would reject.
	# The core never throws or catches; /EHsc only keeps the standard library's headers quiet. (Unreal builds
	# the same files with exceptions off: a throw from the standard library would end the process there.)
	target_compile_options(GitUnrealCore PUBLIC /W4 /WX /permissive- /utf-8 /EHsc /D_HAS_EXCEPTIONS=1)
endif()

# Tests
enable_testing()
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/Tests/Core/*.cpp)
# The test helpers are shared with the editor's automation tests, and live with them.
set(TEST_SUPPORT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/Plugins/GitUnreal/Source/GitUnrealEditor/Private/Tests)
add_executable(GitUnrealTests ${TEST_SOURCES} ${TEST_SUPPORT_DIR}/GitUnrealTestSupport.cpp)
target_include_directories(GitUnrealTests PRIVATE ${TEST_SUPPORT_DIR})
target_link_libraries(GitUnrealTests PRIVATE GitUnrealCore ws2_32)
add_test(NAME GitUnrealTests COMMAND GitUnrealTests)

# Command-line tool
add_executable(gitunreal ${CMAKE_CURRENT_SOURCE_DIR}/Tools/Cli/GitUnrealCli.cpp)
target_link_libraries(gitunreal PRIVATE GitUnrealCore)
# The tool has the plugin's version (gitunreal --version).
set(UPLUGIN ${CMAKE_CURRENT_SOURCE_DIR}/Plugins/GitUnreal/GitUnreal.uplugin)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${UPLUGIN})
file(READ ${UPLUGIN} UPLUGIN_JSON)
string(JSON PLUGIN_VERSION GET "${UPLUGIN_JSON}" VersionName)
target_compile_definitions(gitunreal PRIVATE GITUNREAL_VERSION="${PLUGIN_VERSION}")
