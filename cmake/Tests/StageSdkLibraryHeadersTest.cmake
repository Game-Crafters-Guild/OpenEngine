# Exercises the staging of the library headers in a small native project with a vcpkg tree of
# its own. After a library update, an ordinary rebuild brings the SDK to the new headers.
foreach(_required SCRIPT WORK GENERATOR)
    if(NOT DEFINED ${_required})
        message(FATAL_ERROR "StageSdkLibraryHeadersTest: SCRIPT, WORK and GENERATOR are required")
    endif()
endforeach()

set(_source "${WORK}/source")
set(_build "${WORK}/build")
set(_tree "${WORK}/vcpkg_installed")
set(_library "${_tree}/test-triplet/include")
set(_sdk "${_build}/SDK/vcpkg-include")
file(REMOVE_RECURSE "${WORK}")
file(WRITE "${_source}/main.cpp" "int main() { return 0; }\n")
file(WRITE "${_source}/CMakeLists.txt"
    "cmake_minimum_required(VERSION 3.25)\n"
    "project(StageSdkLibraryHeadersCase LANGUAGES CXX)\n"
    "include(\"${SCRIPT}\")\n"
    "add_executable(HeaderHost main.cpp)\n"
    "_ge_sdk_stage_library_headers(HeaderHost \"${_sdk}\" \"${_tree}\" test-triplet)\n")

# Installs a header with an old file time, as an unpacked archive can have it.
function(install_header path content)
    set(_package "${WORK}/package")
    file(REMOVE_RECURSE "${_package}")
    file(WRITE "${_package}/${path}" "${content}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar cf "${WORK}/package.tar" "--mtime=2020-01-01" "${path}"
        WORKING_DIRECTORY "${_package}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${WORK}/package.tar"
        WORKING_DIRECTORY "${_library}" COMMAND_ERROR_IS_FATAL ANY)
endfunction()
function(build_headers)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${_build}" --config DebugFast
        --target HeaderHost COMMAND_ERROR_IS_FATAL ANY)
endfunction()
# Make compares file times in whole seconds, so an edit within the second of the last build is not seen.
function(link_host_again exit_code)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1 COMMAND_ERROR_IS_FATAL ANY)
    file(WRITE "${_source}/main.cpp" "int main() { return ${exit_code}; }\n")
    build_headers()
endfunction()
function(expect_header path content)
    if(NOT EXISTS "${_sdk}/${path}")
        message(FATAL_ERROR "the SDK has no ${path}")
    endif()
    file(READ "${_sdk}/${path}" _actual)
    if(NOT _actual STREQUAL content)
        message(FATAL_ERROR "the SDK has '${_actual}' in ${path}, and the library has '${content}'")
    endif()
endfunction()
function(expect_no_header path)
    if(EXISTS "${_sdk}/${path}")
        message(FATAL_ERROR "the SDK has ${path}, and the library does not")
    endif()
endfunction()

file(MAKE_DIRECTORY "${_library}")
install_header(library/vector.h "two members")
install_header(library/removed.h "removed by the update")
install_header(library/same.h "same")
install_header(GLES/1.0/gl.h "cannot be signed")
file(WRITE "${_tree}/vcpkg/status" "library 1.0")
# An SDK of a build tree from before this staging has headers that no record names.
file(WRITE "${_sdk}/library/unrecorded.h" "from an older library")

execute_process(COMMAND "${CMAKE_COMMAND}" -S "${_source}" -B "${_build}"
    -G "${GENERATOR}" -DCMAKE_BUILD_TYPE=DebugFast -DCMAKE_CONFIGURATION_TYPES=DebugFast
    COMMAND_ERROR_IS_FATAL ANY)
build_headers()
expect_header(library/vector.h "two members")
expect_header(library/removed.h "removed by the update")
expect_no_header(library/unrecorded.h)
expect_no_header(GLES)
file(TIMESTAMP "${_sdk}/library/same.h" _same_time "%s")
file(TIMESTAMP "${_sdk}/library/vector.h" _first_time "%s")

# File times are compared in whole seconds.
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 2.1 COMMAND_ERROR_IS_FATAL ANY)
install_header(library/vector.h "three members")
install_header(library/added.h "added by the update")
file(REMOVE "${_library}/library/removed.h")
file(WRITE "${_tree}/vcpkg/status" "library 2.0")
# LINK_DEPENDS is for Ninja and Make. A Visual Studio host stages with its next link.
if(GENERATOR MATCHES "Visual Studio")
    link_host_again(1)
else()
    build_headers()
endif()
expect_header(library/vector.h "three members")
expect_header(library/added.h "added by the update")
expect_no_header(library/removed.h)
expect_no_header(GLES)

# Ninja compiles game code again only when the staged header is newer than the object. A header
# that did not change keeps its time.
file(TIMESTAMP "${_sdk}/library/vector.h" _changed_time "%s")
file(TIMESTAMP "${_sdk}/library/same.h" _unchanged_time "%s")
if(NOT _changed_time GREATER _first_time)
    message(FATAL_ERROR "the changed header kept its old file time in the SDK")
endif()
if(NOT _unchanged_time EQUAL _same_time)
    message(FATAL_ERROR "an unchanged header got a new file time in the SDK")
endif()

# A link without a library update does not compare the headers.
file(WRITE "${_sdk}/library/same.h" "edited in the SDK")
link_host_again(2)
expect_header(library/same.h "edited in the SDK")
# A deleted SDK folder comes back with the next link.
file(REMOVE_RECURSE "${_sdk}")
link_host_again(3)
expect_header(library/same.h "same")
message(STATUS "StageSdkLibraryHeadersTest: passed")
