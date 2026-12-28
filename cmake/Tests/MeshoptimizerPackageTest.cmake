# Contract test for cmake/MeshoptimizerPackage.cmake, run by ctest as
#   cmake -DSCRIPT=<module> -DWORK=<scratch dir> -P <this file>
# Each case installs a stub package and drives the module in a child process: a refusal is a message(FATAL_ERROR),
# and this driver has to outlive it. The child looks in the stub's prefix only, not on the machine.
#
# Covered: the version is the installed package's, also when the tree's vcpkg checkout holds the port of another
# version; a newer package passes, although the package's version file accepts only an equal version; an older
# package and a missing package stop the configure, and the first names both versions and the file to change.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "MeshoptimizerPackageTest.cmake: SCRIPT and WORK are required")
endif()
include(CMakePackageConfigHelpers)

set(_prefix "${WORK}/installed")
set(_package "${_prefix}/share/meshoptimizer")
file(REMOVE_RECURSE "${WORK}")
file(WRITE "${WORK}/dependencies/vcpkg/ports/meshoptimizer/vcpkg.json"
    "{ \"name\": \"meshoptimizer\", \"version\": \"1.1.1\" }\n")
file(WRITE "${WORK}/drive.cmake"
    "set(CMAKE_FIND_USE_SYSTEM_ENVIRONMENT_PATH OFF)\n"
    "set(CMAKE_FIND_USE_CMAKE_ENVIRONMENT_PATH OFF)\n"
    "list(APPEND CMAKE_PREFIX_PATH \"${_prefix}\")\n"
    "include(\"${SCRIPT}\")\n"
    "ge_require_meshoptimizer(_version)\n"
    "message(STATUS \"version=[\${_version}]\")\n")

function(install_package version)
    file(WRITE "${_package}/meshoptimizerConfig.cmake" "")
    write_basic_package_version_file("${_package}/meshoptimizerConfigVersion.cmake"
        VERSION "${version}" COMPATIBILITY ExactVersion)
endfunction()

# expect(<case> <0 for a pass, 1 for a refusal> <expected text>...). WORK is the child's CMAKE_SOURCE_DIR.
function(expect case refused)
    execute_process(COMMAND ${CMAKE_COMMAND} -P "${WORK}/drive.cmake" WORKING_DIRECTORY "${WORK}"
        RESULT_VARIABLE _result OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    string(REGEX REPLACE "[ \t\r\n]+" " " _text "${_out}${_err}")
    if((refused AND _result EQUAL 0) OR (NOT refused AND NOT _result EQUAL 0))
        message(FATAL_ERROR "${case}: exit ${_result}: ${_text}")
    endif()
    foreach(_needle IN LISTS ARGN)
        string(FIND "${_text}" "${_needle}" _at)
        if(_at LESS 0)
            message(FATAL_ERROR "${case}: the text does not state \"${_needle}\": ${_text}")
        endif()
    endforeach()
endfunction()

install_package(1.3)
expect("a checkout whose port is older than the package" 0 "version=[1.3]")
install_package(1.10)
expect("a newer package" 0 "version=[1.10]")
install_package(1.1.1)
expect("an older package" 1 "meshoptimizer 1.1.1 is installed" "1.3 or later" "vcpkg-configuration.json")
file(REMOVE_RECURSE "${_prefix}")
expect("no package" 1 "Could not find a package configuration file")
message(STATUS "MeshoptimizerPackageTest: passed")
