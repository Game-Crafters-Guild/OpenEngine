# Contract test for ge_discover_tests in cmake/TestDiscovery.cmake.
# A build does not start a test program to list its cases, ctest lists and runs the cases of a program that needs 6 s
# for its list, and the mode and the properties of a call are kept.
foreach(_required SCRIPT WORK GENERATOR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "TestDiscoveryTest: SCRIPT, WORK and GENERATOR are required")
    endif()
endforeach()

set(_makeProgramArgs "")
if(DEFINED MAKE_PROGRAM AND NOT MAKE_PROGRAM STREQUAL "")
    set(_makeProgramArgs "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()

set(_source "${WORK}/source")
set(_build "${WORK}/build")
file(REMOVE_RECURSE "${WORK}")

# Answers the two requests of ctest as a GoogleTest program does. Each list request leaves a "<program>.listed" file.
file(WRITE "${_source}/main.cpp" [=[
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

int main(int argc, char** argv)
{
    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];
        if (argument == "--gtest_list_tests")
        {
            std::ofstream(std::string(argv[0]) + ".listed") << "listed\n";
            std::this_thread::sleep_for(std::chrono::seconds(LIST_SECONDS));
            std::puts("Suite.\n  Case");
            return 0;
        }
        if (argument == "--gtest_filter=Suite.Case")
            return 0;
    }
    return 1;
}
]=])
file(WRITE "${_source}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(TestDiscoveryCase LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
find_package(Threads REQUIRED)
enable_testing()
include("${SCRIPT}")
foreach(_program SlowToList OwnArguments)
    add_executable(${_program} main.cpp)
    target_link_libraries(${_program} PRIVATE Threads::Threads)
    set_target_properties(${_program} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>" SUFFIX ".exe")
endforeach()
target_compile_definitions(SlowToList PRIVATE LIST_SECONDS=6)
target_compile_definitions(OwnArguments PRIVATE LIST_SECONDS=0)
ge_discover_tests(SlowToList TEST_PREFIX SlowToList.)
ge_discover_tests(OwnArguments TEST_PREFIX OwnArguments.
    DISCOVERY_MODE POST_BUILD PROPERTIES LABELS OwnLabel)
]=])

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_source}" -B "${_build}"
    -G "${GENERATOR}" ${_makeProgramArgs} "-DSCRIPT=${SCRIPT}"
    -DCMAKE_BUILD_TYPE=DebugFast -DCMAKE_CONFIGURATION_TYPES=DebugFast
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config DebugFast COMMAND_ERROR_IS_FATAL ANY)

set(_programs "${_build}/bin/DebugFast")
if(EXISTS "${_programs}/SlowToList.exe.listed")
    message(FATAL_ERROR "the build started a test program to list its cases")
endif()
if(NOT EXISTS "${_programs}/OwnArguments.exe.listed")
    message(FATAL_ERROR "ge_discover_tests did not keep the DISCOVERY_MODE of its call")
endif()

function(run_ctest expected)
    execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${_build}" -C DebugFast ${ARGN}
        RESULT_VARIABLE _exitCode OUTPUT_VARIABLE _output ERROR_VARIABLE _output)
    if(NOT _exitCode EQUAL 0 OR NOT _output MATCHES "${expected}")
        message(FATAL_ERROR "ctest ${ARGN} ended with ${_exitCode} and without '${expected}':\n${_output}")
    endif()
endfunction()

run_ctest("SlowToList\\.Suite\\.Case.*Total Tests: 2" -N)
run_ctest("OwnArguments\\.Suite\\.Case.*Total Tests: 1" -N -L OwnLabel)
run_ctest("100% tests passed.* out of 2")
