# Contract test for cmake/ParallelCustomCommands.cmake, run by ctest as
#   cmake -DSCRIPT=<the script> -DWORK=<scratch dir> -DGENERATOR=<a Visual Studio generator> -P <this file>
# A folder of a scratch project has six custom commands. Each one counts the commands that run while it runs.
#
# Covered: a build with one job runs two commands side by side and never three, a command that reads the output of
# another one runs after it, and the limit stays in the folder that asks for it.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK OR NOT DEFINED GENERATOR)
    message(FATAL_ERROR "ParallelCustomCommandsTest.cmake: SCRIPT, WORK and GENERATOR are required")
endif()

file(REMOVE_RECURSE "${WORK}")
set(source "${WORK}/source")
set(build "${WORK}/build")
set(running "${WORK}/running")
file(MAKE_DIRECTORY "${running}")

# A command waits for company, for 100 looks at most. When two commands have met, or one waited in vain, no later one waits.
file(WRITE "${source}/Count.cmake" "
file(WRITE \"${running}/\${NAME}\" \"\")
foreach(look RANGE 1 100)
    file(GLOB now \"${running}/*\")
    list(LENGTH now count)
    if(count GREATER 1 OR EXISTS \"${WORK}/waited\")
        break()
    endif()
    execute_process(COMMAND \${CMAKE_COMMAND} -E sleep 0.1)
endforeach()
file(WRITE \"${WORK}/waited\" \"\")
execute_process(COMMAND \${CMAKE_COMMAND} -E sleep 1)
file(GLOB now \"${running}/*\")
list(LENGTH now count)
file(WRITE \"\${OUT}\" \"\${count}\")
file(REMOVE \"${running}/\${NAME}\")
")
file(WRITE "${source}/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.25)
project(ParallelCustomCommandsTest NONE)
include(\"${SCRIPT}\")
add_subdirectory(commands)
")
file(WRITE "${source}/commands/CMakeLists.txt" "
ge_run_custom_commands_side_by_side()
foreach(name RANGE 1 6)
    add_custom_command(OUTPUT \"\${CMAKE_BINARY_DIR}/\${name}.count\"
        COMMAND \${CMAKE_COMMAND} -DNAME=\${name} \"-DOUT=\${CMAKE_BINARY_DIR}/\${name}.count\"
                -P \"${source}/Count.cmake\"
        VERBATIM)
    list(APPEND counts \"\${CMAKE_BINARY_DIR}/\${name}.count\")
endforeach()
add_custom_command(OUTPUT \"\${CMAKE_BINARY_DIR}/after.txt\"
    COMMAND \${CMAKE_COMMAND} -E copy \"\${CMAKE_BINARY_DIR}/6.count\" \"\${CMAKE_BINARY_DIR}/after.txt\"
    DEPENDS \"\${CMAKE_BINARY_DIR}/6.count\"
    VERBATIM)
add_custom_target(Count ALL DEPENDS \"\${CMAKE_BINARY_DIR}/after.txt\" \${counts})
")

foreach(step IN ITEMS "-G;${GENERATOR};-S;${source};-B;${build}" "--build;${build};-j;1")
    execute_process(COMMAND ${CMAKE_COMMAND} ${step} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "cmake ${step} failed (${rc}):\n${out}${err}")
    endif()
endforeach()

set(most 0)
foreach(name RANGE 1 6)
    file(READ "${build}/${name}.count" count)
    if(count GREATER most)
        set(most ${count})
    endif()
endforeach()
if(NOT most EQUAL 2)
    message(FATAL_ERROR "a build with one job ran ${most} custom commands at once, expected 2")
endif()

# A Directory.Build.props at the root of the build folder makes the editor restore the packages of each script project there.
if(EXISTS "${build}/Directory.Build.props")
    message(FATAL_ERROR "the limit reached the root of the build folder")
endif()
message(STATUS "ParallelCustomCommandsTest: all cases passed")
