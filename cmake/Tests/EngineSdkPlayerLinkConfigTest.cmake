# Usage: cmake -DSCRIPT=<EngineSdkPlayerLinkTest.cmake> -DSDK_CONFIG=<GameEngineConfig.cmake>
#   -DPLAYER_TEMPLATE=<GeneratedCMakeLists.txt.in> -DGENERATOR=<gen> [-DMAKE_PROGRAM=<prog>] -DWORK=<dir> -P <this>
# Covered: Player links SDK/lib/<CONFIG> beside a stale sibling config; missing, mismatched or bad CONFIG is refused.
# An SDK away from the folder of its build gives a game the engine version; one without a version is refused.
foreach(_required SCRIPT SDK_CONFIG PLAYER_TEMPLATE GENERATOR WORK)
    if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
        message(FATAL_ERROR
            "EngineSdkPlayerLinkConfigTest.cmake: SCRIPT, SDK_CONFIG, PLAYER_TEMPLATE, GENERATOR and WORK are required")
    endif()
endforeach()

foreach(_file SCRIPT SDK_CONFIG PLAYER_TEMPLATE)
    if(NOT EXISTS "${${_file}}")
        message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: missing ${_file} '${${_file}}'")
    endif()
endforeach()

set(_make_program_arg "")
if(DEFINED MAKE_PROGRAM AND NOT "${MAKE_PROGRAM}" STREQUAL "")
    set(_make_program_arg "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()

file(REMOVE_RECURSE "${WORK}")
set(_stub_src "${WORK}/stub-src")
set(_stub_out "${WORK}/stub-out")
file(MAKE_DIRECTORY "${_stub_src}")

# Two tiny shared libraries exported as Engine: current defines SdkProbeCurrentSymbol
# and stale defines only SdkProbeStaleSymbol, reproducing an outdated sibling config.
file(WRITE "${_stub_src}/EngineCurrent.cpp" [=[
#ifdef _WIN32
#define GE_PROBE_EXPORT __declspec(dllexport)
#else
#define GE_PROBE_EXPORT __attribute__((visibility("default")))
#endif
extern "C" GE_PROBE_EXPORT int SdkProbeCurrentSymbol()
{
    return 42;
}
]=])

file(WRITE "${_stub_src}/EngineStale.cpp" [=[
#ifdef _WIN32
#define GE_PROBE_EXPORT __declspec(dllexport)
#else
#define GE_PROBE_EXPORT __attribute__((visibility("default")))
#endif
extern "C" GE_PROBE_EXPORT int SdkProbeStaleSymbol()
{
    return 1;
}
]=])

file(WRITE "${_stub_src}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(SdkStubEngine LANGUAGES CXX)

add_library(EngineCurrent SHARED EngineCurrent.cpp)
set_target_properties(EngineCurrent PROPERTIES
    OUTPUT_NAME "Engine"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/current"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/current"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/current")

add_library(EngineStale SHARED EngineStale.cpp)
set_target_properties(EngineStale PROPERTIES
    OUTPUT_NAME "Engine"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stale"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stale"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stale")

foreach(_kind IN ITEMS current stale)
    if(_kind STREQUAL "current")
        set(_target EngineCurrent)
    else()
        set(_target EngineStale)
    endif()
    add_custom_command(TARGET ${_target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${OUT_DIR}/${_kind}-$<CONFIG>"
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_LINKER_FILE:${_target}>"
            "${OUT_DIR}/${_kind}-$<CONFIG>/$<TARGET_LINKER_FILE_NAME:${_target}>"
        VERBATIM)
endforeach()
]=])

execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${_stub_src}" -B "${WORK}/stub-build-release"
            -G "${GENERATOR}" ${_make_program_arg}
            "-DOUT_DIR=${_stub_out}" -DCMAKE_BUILD_TYPE=Release
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: failed to configure Release stub libs:\n${_out}")
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${WORK}/stub-build-release" --config Release
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: failed to build Release stub libs:\n${_out}")
endif()

# Multi-config generators also build the Debug-CRT stub in the same build directory.
# Single-config generators ignore --config, so fall back to a Debug configure when needed.
execute_process(
    COMMAND "${CMAKE_COMMAND}" --build "${WORK}/stub-build-release" --config Debug --target EngineCurrent
    RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: failed to build Debug stub lib:\n${_out}")
endif()
if(NOT IS_DIRECTORY "${_stub_out}/current-Debug")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -S "${_stub_src}" -B "${WORK}/stub-build-debug"
                -G "${GENERATOR}" ${_make_program_arg}
                "-DOUT_DIR=${_stub_out}" -DCMAKE_BUILD_TYPE=Debug
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: failed to configure Debug stub lib:\n${_out}")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --build "${WORK}/stub-build-debug" --config Debug --target EngineCurrent
        RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: failed to build Debug stub lib:\n${_out}")
    endif()
endif()

function(stage_stub_sdk sdk_dir expected_debug_instrumentation)
    file(REMOVE_RECURSE "${sdk_dir}")
    file(MAKE_DIRECTORY "${sdk_dir}/cmake" "${sdk_dir}/templates/Player"
                        "${sdk_dir}/include/Logger" "${sdk_dir}/include/UI/Controls")
    file(WRITE "${sdk_dir}/nativescripting/manifest.txt" "sdkfolder=${sdk_dir}\n")
    file(WRITE "${sdk_dir}/generated-include/EngineInterface.h" "#define GE_ENGINE_INTERFACE 0x00000000000012abull\n")
    file(COPY_FILE "${SDK_CONFIG}" "${sdk_dir}/cmake/GameEngineConfig.cmake")
    file(COPY_FILE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../Utf8CodePage.manifest"
                   "${sdk_dir}/cmake/Utf8CodePage.manifest")
    file(COPY_FILE "${PLAYER_TEMPLATE}" "${sdk_dir}/templates/Player/GeneratedCMakeLists.txt.in")
    file(WRITE "${sdk_dir}/include/Logger/LogChannel.h" [=[
#pragma once
namespace SdkStubLog { template <typename... Args> inline void Consume(const Args&...) {} }
#define GE_LOG_CHANNEL(name, label, level) inline constexpr int name = 0;
#define GE_LOG(channel, level, fmt, ...) ::SdkStubLog::Consume(channel, fmt __VA_OPT__(, __VA_ARGS__))
#define LOG_INFO(fmt, ...) ::SdkStubLog::Consume(fmt __VA_OPT__(, __VA_ARGS__))
#define LOG_WARNING(fmt, ...) ::SdkStubLog::Consume(fmt __VA_OPT__(, __VA_ARGS__))
]=])
    file(WRITE "${sdk_dir}/include/UI/Controls/ProgressBar.h" "#pragma once\n")
    file(WRITE "${sdk_dir}/templates/Player/main.cpp"
        "static_assert(GE_DEBUG_INSTRUMENTATION == ${expected_debug_instrumentation},\n"
        "              \"GE_DEBUG_INSTRUMENTATION does not match the linked SDK configuration\");\n"
        "extern \"C\" int SdkProbeCurrentSymbol();\n"
        "#ifdef _WIN32\n"
        "#include <windows.h>\n"
        "int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) { return SdkProbeCurrentSymbol() == 42 ? 0 : 1; }\n"
        "#else\n"
        "int main() { return SdkProbeCurrentSymbol() == 42 ? 0 : 1; }\n"
        "#endif\n")
endfunction()

function(stage_stub_lib sdk_dir config_name stub_subdir)
    file(MAKE_DIRECTORY "${sdk_dir}/lib/${config_name}")
    file(GLOB _files "${_stub_out}/${stub_subdir}/*")
    if(NOT _files)
        message(FATAL_ERROR "EngineSdkPlayerLinkConfigTest: no stub library in '${_stub_out}/${stub_subdir}'")
    endif()
    file(COPY ${_files} DESTINATION "${sdk_dir}/lib/${config_name}")
endfunction()

function(run_link_test case_name sdk_dir config_arg out_rc out_text)
    set(_cmd "${CMAKE_COMMAND}"
        "-DSDK=${sdk_dir}"
        "-DGENERATOR=${GENERATOR}"
        "-DWORK=${WORK}/run-${case_name}")
    if(DEFINED MAKE_PROGRAM AND NOT "${MAKE_PROGRAM}" STREQUAL "")
        list(APPEND _cmd "-DMAKE_PROGRAM=${MAKE_PROGRAM}")
    endif()
    if(NOT "${config_arg}" STREQUAL "<OMIT>")
        list(APPEND _cmd "-DCONFIG=${config_arg}")
    endif()
    list(APPEND _cmd -P "${SCRIPT}")
    execute_process(COMMAND ${_cmd} RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _out)
    string(REGEX REPLACE "[ \t\r\n]+" " " _normalized "${_out}")
    set(${out_rc} "${_rc}" PARENT_SCOPE)
    set(${out_text} "${_normalized}" PARENT_SCOPE)
endfunction()

function(expect_pass case_name sdk_dir config_name expected_player_config)
    run_link_test("${case_name}" "${sdk_dir}" "${config_name}" _rc _text)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "${case_name}: expected pass for CONFIG=${config_name}, got exit ${_rc}:\n${_text}")
    endif()
    foreach(_needle IN ITEMS "SDK libs: ${config_name}" "Player config: ${expected_player_config}")
        string(FIND "${_text}" "${_needle}" _pos)
        if(_pos LESS 0)
            message(FATAL_ERROR "${case_name}: pass output did not report '${_needle}':\n${_text}")
        endif()
    endforeach()
endfunction()

function(expect_fail case_name sdk_dir config_arg needle)
    run_link_test("${case_name}" "${sdk_dir}" "${config_arg}" _rc _text)
    if(_rc EQUAL 0)
        message(FATAL_ERROR "${case_name}: expected failure (CONFIG=${config_arg}), but the test passed:\n${_text}")
    endif()
    string(FIND "${_text}" "${needle}" _pos)
    if(_pos LESS 0)
        message(FATAL_ERROR "${case_name}: failure output did not state '${needle}':\n${_text}")
    endif()
endfunction()

# Case 1: DebugFast links SDK/lib/DebugFast (not the stale SDK/lib/Release beside it)
# and builds the Player in Release.
set(_sdk_debugfast "${WORK}/sdk-debugfast")
stage_stub_sdk("${_sdk_debugfast}" 1)
stage_stub_lib("${_sdk_debugfast}" DebugFast current-Release)
stage_stub_lib("${_sdk_debugfast}" Release stale-Release)
expect_pass("debugfast-ignores-stale-release" "${_sdk_debugfast}" DebugFast Release)

# Case 2: Debug links SDK/lib/Debug (not the stale SDK/lib/Release beside it)
# and builds the Player in Debug.
set(_sdk_debug "${WORK}/sdk-debug")
stage_stub_sdk("${_sdk_debug}" 1)
stage_stub_lib("${_sdk_debug}" Debug current-Debug)
stage_stub_lib("${_sdk_debug}" Release stale-Release)
expect_pass("debug-ignores-stale-release" "${_sdk_debug}" Debug Debug)

# Case 3: Release links SDK/lib/Release (not the stale SDK/lib/DebugFast beside it)
# and builds the Player in Release.
set(_sdk_release "${WORK}/sdk-release")
stage_stub_sdk("${_sdk_release}" 0)
stage_stub_lib("${_sdk_release}" Release current-Release)
stage_stub_lib("${_sdk_release}" DebugFast stale-Release)
expect_pass("release-ignores-stale-debugfast" "${_sdk_release}" Release Release)

# The link test copies the SDK on Linux, so only elsewhere is it in the folder of its build.
if(NOT CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    file(WRITE "${_sdk_release}/templates/Player/StagedSdkProbe.cpp" [=[
#if defined(GE_INSTALLED_ENGINE)
#error "Each new engine version compiles the whole game again in the SDK of an engine build"
#endif
]=])
    expect_pass("staged-sdk-gives-no-version" "${_sdk_release}" Release Release)
endif()

# Case 4: Missing requested config fails early instead of falling back to another staged config.
set(_sdk_missing "${WORK}/sdk-missing")
stage_stub_sdk("${_sdk_missing}" 1)
stage_stub_lib("${_sdk_missing}" Release current-Release)
expect_fail("missing-debugfast-refused" "${_sdk_missing}" DebugFast
            "no staged SDK libraries for configuration 'DebugFast'")

# Case 5: A configure that selects another SDK configuration in GameEngineLinkConfig.txt is refused.
set(_sdk_mismatch "${WORK}/sdk-mismatch")
stage_stub_sdk("${_sdk_mismatch}" 1)
stage_stub_lib("${_sdk_mismatch}" DebugFast current-Release)
file(WRITE "${_sdk_mismatch}/cmake/GameEngineConfig.cmake" [=[
add_library(GameEngine::Engine INTERFACE IMPORTED)
file(WRITE "${CMAKE_BINARY_DIR}/GameEngineLinkConfig.txt" "Release")
]=])
expect_fail("mismatched-link-config-refused" "${_sdk_mismatch}" DebugFast
            "selected SDK configuration 'Release', expected 'DebugFast'")

# Case 6: Missing or unsupported CONFIG is refused.
expect_fail("missing-config-refused" "${_sdk_debugfast}" "<OMIT>" "CONFIG")
expect_fail("unsupported-config-refused" "${_sdk_debugfast}" "Bogus" "unsupported CONFIG 'Bogus'")

# Case 7: An installed engine gives a game its version, so a new engine compiles all of the game again.
set(_sdk_installed "${WORK}/sdk-installed")
stage_stub_sdk("${_sdk_installed}" 0)
stage_stub_lib("${_sdk_installed}" Release current-Release)
file(WRITE "${_sdk_installed}/nativescripting/manifest.txt" "sdkfolder=${WORK}/engine-build/SDK\n")
file(WRITE "${_sdk_installed}/templates/Player/InstalledEngineProbe.cpp" [=[
#define GE_PROBE_TEXT_OF(value) #value
#define GE_PROBE_TEXT(value) GE_PROBE_TEXT_OF(value)
constexpr char kVersion[] = GE_PROBE_TEXT(GE_INSTALLED_ENGINE);
static_assert(sizeof(kVersion) == 17 && kVersion[12] == '1' && kVersion[15] == 'b',
              "GameEngine::Engine does not give a game the version of an installed engine");
]=])
expect_pass("installed-engine-gives-its-version" "${_sdk_installed}" Release Release)

# Case 8: An SDK whose headers have no version is refused.
file(WRITE "${_sdk_installed}/generated-include/EngineInterface.h" "#pragma once\n")
expect_fail("sdk-without-version-refused" "${_sdk_installed}" Release "does not say the engine version")

file(REMOVE_RECURSE "${WORK}")
message(STATUS "EngineSdkPlayerLinkConfigTest: passed")
