# Contract test for setup_dependencies() of cmake/Dependencies.cmake, run by ctest as
#   cmake -DSCRIPT=<module> -DWORK=<scratch dir> -P <this file>
# A scratch project holds a vcpkg checkout that is not bootstrapped yet, as a fresh clone does.
# Its vcpkg program fails on each call and its toolchain prints the settings of its install.
#
# Covered: the setup bootstraps the checkout and calls no vcpkg install of its own, because that
# install does not know the overlay ports and features of the toolchain; the toolchain gets the clean
# options once, also in later configures, and an option of the user stays.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "VcpkgProvisionTest.cmake: SCRIPT and WORK are required")
endif()

file(REMOVE_RECURSE "${WORK}")
set(vcpkg "${WORK}/dependencies/vcpkg")
file(WRITE "${vcpkg}/scripts/buildsystems/vcpkg.cmake" [[
if(NOT SEEN)
    set(SEEN TRUE)
    message(STATUS "TOOLCHAIN INSTALLS WITH <${VCPKG_INSTALL_OPTIONS}>")
    set(VCPKG_INSTALL_OPTIONS "${VCPKG_INSTALL_OPTIONS}" CACHE STRING "doc" FORCE)
endif()
]])
if(CMAKE_HOST_WIN32)
    # A program that CMake can start and that fails: cmake.exe without its modules beside it.
    file(TO_NATIVE_PATH "${CMAKE_COMMAND}" program)
    file(WRITE "${vcpkg}/bootstrap-vcpkg.bat" "@copy /y \"${program}\" \"%~dp0vcpkg.exe\" >nul\r\n")
else()
    file(WRITE "${vcpkg}/bootstrap-vcpkg.sh"
        "#!/bin/sh\nprintf '#!/bin/sh\\nexit 1\\n' > \"$(dirname \"$0\")/vcpkg\"\nchmod +x \"$(dirname \"$0\")/vcpkg\"\n")
endif()
file(WRITE "${WORK}/CMakeLists.txt" [[
cmake_minimum_required(VERSION 3.25)
include("${SCRIPT}")
setup_dependencies()
project(VcpkgProvisionTest NONE)
]])

# Configures the scratch project and stops when that fails or when its output has no ${expected}.
function(configure case expected)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -S "${WORK}" -B "${WORK}/build" "-DSCRIPT=${SCRIPT}" ${ARGN}
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${case}: the configure failed (${rc}):\n${out}${err}")
    endif()
    string(FIND "${out}" "${expected}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "${case}: the output has no '${expected}':\n${out}${err}")
    endif()
endfunction()

set(clean "--clean-buildtrees-after-build;--clean-packages-after-build")
configure("a checkout that is not bootstrapped" "TOOLCHAIN INSTALLS WITH <${clean}>")
if(NOT EXISTS "${vcpkg}/vcpkg.exe" AND NOT EXISTS "${vcpkg}/vcpkg")
    message(FATAL_ERROR "the setup did not bootstrap ${vcpkg}")
endif()
configure("the next configure" "TOOLCHAIN INSTALLS WITH <${clean}>")
configure("an option of the user" "TOOLCHAIN INSTALLS WITH <--no-print-usage;${clean}>"
    "-DVCPKG_INSTALL_OPTIONS=--no-print-usage")

file(REMOVE_RECURSE "${WORK}")
message(STATUS "VcpkgProvisionTest: all cases passed")
