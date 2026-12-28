# Contract test for cmake/TrackFileList.cmake, run by ctest as
#   cmake -DSCRIPT=<module> -DWORK=<scratch dir> -DGENERATOR=<generator>
#         [-DMAKE_PROGRAM=<make program>] -P <this file>
# A scratch CMake project has one rule that writes the names of a folder's
# files, and is built with the generator under test, so the build system
# itself decides whether the rule runs.
#
# Covered: the rule runs again when a file of the folder is deleted, added or
# edited, and its output then holds the files that are there; a build and a
# configure that find the same files run nothing.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK OR NOT DEFINED GENERATOR)
    message(FATAL_ERROR "TrackFileListTest.cmake: SCRIPT, WORK and GENERATOR are required")
endif()

file(REMOVE_RECURSE "${WORK}")
set(folder "${WORK}/folder")
set(lister "${WORK}/lister")
set(build "${WORK}/build")

foreach(name IN ITEMS First Second Third)
    file(WRITE "${folder}/${name}.h" "")
endforeach()

file(WRITE "${lister}/ListFolder.cmake" "
file(GLOB names RELATIVE \"${folder}\" \"${folder}/*.h\")
file(WRITE \"\${OUT}\" \"\${names}\")
file(APPEND \"\${OUT}.runs\" \"run\\n\")
")
file(WRITE "${lister}/CMakeLists.txt" "
cmake_minimum_required(VERSION 3.25)
project(TrackFileListTest NONE)
include(\"${SCRIPT}\")
file(GLOB headers CONFIGURE_DEPENDS \"${folder}/*.h\")
ge_track_file_list(headers folder-headers)
add_custom_command(OUTPUT \"\${CMAKE_BINARY_DIR}/names.txt\"
    COMMAND \${CMAKE_COMMAND} \"-DOUT=\${CMAKE_BINARY_DIR}/names.txt\" -P \"${lister}/ListFolder.cmake\"
    DEPENDS \${headers}
    VERBATIM)
add_custom_target(Names ALL DEPENDS \"\${CMAKE_BINARY_DIR}/names.txt\")
")

set(makeProgram "")
if(DEFINED MAKE_PROGRAM AND NOT MAKE_PROGRAM STREQUAL "")
    set(makeProgram "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()

function(configure)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -G "${GENERATOR}" ${makeProgram} -S "${lister}" -B "${build}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "configuring the scratch project failed (${rc}):\n${out}${err}")
    endif()
endfunction()

# build(<case> <runs> <files>) builds the scratch project, and requires that the
# rule has then run <runs> times in all and that its output names <files>.
function(build case expectedRuns expectedNames)
    execute_process(COMMAND ${CMAKE_COMMAND} --build "${build}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${case}: the build failed (${rc}):\n${out}${err}")
    endif()
    file(STRINGS "${build}/names.txt.runs" runs)
    list(LENGTH runs count)
    file(READ "${build}/names.txt" names)
    if(NOT count EQUAL expectedRuns OR NOT names STREQUAL expectedNames)
        message(FATAL_ERROR
            "${case}: the rule has run ${count} times, expected ${expectedRuns}.\n"
            "  its output: ${names}\n  the folder: ${expectedNames}")
    endif()
endfunction()

# A build system may compare file times in whole seconds.
function(wait_for_a_new_file_time)
    execute_process(COMMAND ${CMAKE_COMMAND} -E sleep 1.1)
endfunction()

configure()
build("first build" 1 "First.h;Second.h;Third.h")
wait_for_a_new_file_time()
build("build without a change" 1 "First.h;Second.h;Third.h")

wait_for_a_new_file_time()
configure()
build("build after a configure without a change" 1 "First.h;Second.h;Third.h")

file(REMOVE "${folder}/Second.h")
build("build after a file was deleted" 2 "First.h;Third.h")

wait_for_a_new_file_time()
file(WRITE "${folder}/Fourth.h" "")
build("build after a file was added" 3 "First.h;Fourth.h;Third.h")

wait_for_a_new_file_time()
file(WRITE "${folder}/First.h" "// edited")
build("build after a file was edited" 4 "First.h;Fourth.h;Third.h")
build("last build without a change" 4 "First.h;Fourth.h;Third.h")
message(STATUS "TrackFileListTest: all cases passed")
