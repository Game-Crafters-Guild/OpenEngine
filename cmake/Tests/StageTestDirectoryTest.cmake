# Contract test for ge_stage_test_directory in cmake/OutputLayout.cmake.
# Rebuilds after source deletes and edits must prune orphans and update copies
# without relinking the test executable, while unowned files survive.
foreach(_required SCRIPT WORK GENERATOR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "StageTestDirectoryTest: SCRIPT, WORK and GENERATOR are required")
    endif()
endforeach()

set(_makeProgramArgs "")
if(DEFINED MAKE_PROGRAM AND NOT MAKE_PROGRAM STREQUAL "")
    set(_makeProgramArgs "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}")
endif()

set(_source "${WORK}/source")
set(_build "${WORK}/build")
set(_staged "${_build}/bin/DebugFast/Tests/TestData/Packages")
file(REMOVE_RECURSE "${WORK}")
file(WRITE "${_source}/main.cpp" "int main() { return 0; }\n")
file(WRITE "${_source}/Packages/eztree/Assets/Keep.material" "initial")
file(WRITE "${_source}/Packages/eztree/Assets/Removed/Orphan.png" "orphan")
file(WRITE "${_source}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.25)\n"
    "project(StageTestDirectoryCase LANGUAGES CXX)\n"
    "include(\"${SCRIPT}\")\n"
    "add_executable(TestHost main.cpp)\n"
    "add_executable(PeerHost main.cpp)\n"
    "ge_set_output_tests(TestHost)\n"
    "ge_set_output_tests(PeerHost)\n"
    "ge_stage_test_directory(TestHost \"\${CMAKE_SOURCE_DIR}/Packages\" \"TestData/Packages\")\n"
    "ge_stage_test_directory(PeerHost \"\${CMAKE_SOURCE_DIR}/Packages\" \"TestData/Packages/\")\n")

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_source}" -B "${_build}"
    -G "${GENERATOR}" ${_makeProgramArgs}
    -DCMAKE_BUILD_TYPE=DebugFast -DCMAKE_CONFIGURATION_TYPES=DebugFast
    COMMAND_ERROR_IS_FATAL ANY)

function(build_host)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config DebugFast
        --target TestHost COMMAND_ERROR_IS_FATAL ANY)
endfunction()

# Pre-existing stale files left behind by an earlier unpruned copy (before any
# mirror manifest exists) must be cleared on the first staging.
file(WRITE "${_staged}/eztree/Assets/StaleBeforeManifest.png" "pre-existing-orphan")

build_host()
if(NOT EXISTS "${_staged}/eztree/Assets/Keep.material"
   OR NOT EXISTS "${_staged}/eztree/Assets/Removed/Orphan.png")
    message(FATAL_ERROR "initial directory staging missed a source file")
endif()
if(EXISTS "${_staged}/eztree/Assets/StaleBeforeManifest.png")
    message(FATAL_ERROR "pre-existing stale file before first manifest survived initial staging")
endif()

# Unowned files beside the mirrored tree survive, and mirror records stay out
# of the staged directory.
file(WRITE "${_staged}/eztree/Assets/.assetmanifest.regenerated" "unowned")
file(REMOVE_RECURSE "${_source}/Packages/eztree/Assets/Removed")
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1 COMMAND_ERROR_IS_FATAL ANY)
file(WRITE "${_source}/Packages/eztree/Assets/Keep.material" "updated")

build_host()
if(EXISTS "${_staged}/eztree/Assets/Removed/Orphan.png"
   OR EXISTS "${_staged}/eztree/Assets/Removed")
    message(FATAL_ERROR "removed file or its emptied directory survived rebuild")
endif()
if(NOT EXISTS "${_staged}/eztree/Assets/.assetmanifest.regenerated")
    message(FATAL_ERROR "unowned file inside staged tree was removed")
endif()
file(READ "${_staged}/eztree/Assets/Keep.material" _updatedContent)
if(NOT _updatedContent STREQUAL "updated")
    message(FATAL_ERROR "edited source file did not restage without relink")
endif()
file(GLOB_RECURSE _stagedManifests "${_build}/bin/*.mirror-manifest")
file(GLOB_RECURSE _buildManifests "${_build}/stage-stamps/DebugFast/mirror-manifests/*.mirror-manifest")
list(LENGTH _buildManifests _manifestCount)
if(_stagedManifests OR NOT _manifestCount EQUAL 1)
    message(FATAL_ERROR "mirror manifest must live under stage-stamps, outside bin/")
endif()

# Two targets requesting different source trees for one destination fail configure.
set(_conflictSource "${WORK}/conflict-source")
set(_conflictBuild "${WORK}/conflict-build")
file(WRITE "${_conflictSource}/main.cpp" "int main() { return 0; }\n")
file(MAKE_DIRECTORY "${_conflictSource}/PackagesA" "${_conflictSource}/PackagesB")
file(WRITE "${_conflictSource}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.25)\n"
    "project(StageTestDirectoryConflict LANGUAGES CXX)\n"
    "include(\"${SCRIPT}\")\n"
    "add_executable(HostA main.cpp)\n"
    "add_executable(HostB main.cpp)\n"
    "ge_set_output_tests(HostA)\n"
    "ge_set_output_tests(HostB)\n"
    "ge_stage_test_directory(HostA \"\${CMAKE_SOURCE_DIR}/PackagesA\" \"TestData/Packages\")\n"
    "ge_stage_test_directory(HostB \"\${CMAKE_SOURCE_DIR}/PackagesB\" \"TestData/Packages\")\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_conflictSource}" -B "${_conflictBuild}"
    -G "${GENERATOR}" ${_makeProgramArgs}
    -DCMAKE_BUILD_TYPE=DebugFast -DCMAKE_CONFIGURATION_TYPES=DebugFast
    RESULT_VARIABLE _conflictResult OUTPUT_QUIET ERROR_QUIET)
if(_conflictResult EQUAL 0)
    message(FATAL_ERROR "conflicting source directories for one destination must fail configure")
endif()

# Empty source directory is refused instead of resolving to CMAKE_CURRENT_SOURCE_DIR.
set(_emptySource "${WORK}/empty-source")
set(_emptyBuild "${WORK}/empty-build")
file(WRITE "${_emptySource}/main.cpp" "int main() { return 0; }\n")
file(WRITE "${_emptySource}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.25)\n"
    "project(StageTestDirectoryEmpty LANGUAGES CXX)\n"
    "include(\"${SCRIPT}\")\n"
    "add_executable(HostA main.cpp)\n"
    "ge_set_output_tests(HostA)\n"
    "ge_stage_test_directory(HostA \"\" \"TestData/Packages\")\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_emptySource}" -B "${_emptyBuild}"
    -G "${GENERATOR}" ${_makeProgramArgs}
    -DCMAKE_BUILD_TYPE=DebugFast -DCMAKE_CONFIGURATION_TYPES=DebugFast
    RESULT_VARIABLE _emptyResult OUTPUT_QUIET ERROR_QUIET)
if(_emptyResult EQUAL 0)
    message(FATAL_ERROR "empty source_dir must fail configure")
endif()

# Unsafe relative_dest values (current dir, traversal segments, absolute or
# rooted paths) must fail configure before first-build clearing can touch
# anything outside the dedicated subdirectory.
function(expect_bad_relative_dest case_name relative_dest expected_error)
    set(_caseSource "${WORK}/bad-dest-${case_name}-source")
    set(_caseBuild "${WORK}/bad-dest-${case_name}-build")
    file(WRITE "${_caseSource}/main.cpp" "int main() { return 0; }\n")
    file(MAKE_DIRECTORY "${_caseSource}/Packages")
    file(WRITE "${_caseSource}/CMakeLists.txt"
        "cmake_minimum_required(VERSION 3.25)\n"
        "project(StageTestDirectoryBadDest LANGUAGES CXX)\n"
        "include(\"${SCRIPT}\")\n"
        "add_executable(HostA main.cpp)\n"
        "ge_set_output_tests(HostA)\n"
        "ge_stage_test_directory(HostA \"\${CMAKE_SOURCE_DIR}/Packages\" [=[${relative_dest}]=])\n")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_caseSource}" -B "${_caseBuild}"
        -G "${GENERATOR}" ${_makeProgramArgs}
        -DCMAKE_BUILD_TYPE=DebugFast -DCMAKE_CONFIGURATION_TYPES=DebugFast
        RESULT_VARIABLE _caseResult OUTPUT_QUIET ERROR_VARIABLE _caseError)
    if(_caseResult EQUAL 0)
        message(FATAL_ERROR
            "ge_stage_test_directory must refuse relative_dest '${relative_dest}' (case ${case_name})")
    endif()
    string(FIND "${_caseError}" "${expected_error}" _matchPos)
    if(_matchPos EQUAL -1)
        message(FATAL_ERROR
            "ge_stage_test_directory refused '${relative_dest}' with unexpected error:\n${_caseError}")
    endif()
endfunction()

get_filename_component(_workAbs "${WORK}" ABSOLUTE)
expect_bad_relative_dest("empty" "" "must not be empty")
expect_bad_relative_dest("dot" "." "must not contain '.' or '..'")
expect_bad_relative_dest("dot-segment" "TestData/./Packages" "must not contain '.' or '..'")
expect_bad_relative_dest("parent-leading" "../escape" "must not contain '.' or '..'")
expect_bad_relative_dest("parent-inner" "TestData/../escape" "must not contain '.' or '..'")
expect_bad_relative_dest("parent-backslash" "TestData\\..\\escape" "must not contain '.' or '..'")
expect_bad_relative_dest("abs-native" "${_workAbs}/abs" "must be a relative path")
expect_bad_relative_dest("abs-root" "/abs" "must be a relative path")
expect_bad_relative_dest("abs-drive" "C:/abs" "must be a relative path")
expect_bad_relative_dest("abs-unc" "\\\\server\\share" "must be a relative path")

file(REMOVE_RECURSE "${WORK}")
message(STATUS "StageTestDirectoryTest: passed")
