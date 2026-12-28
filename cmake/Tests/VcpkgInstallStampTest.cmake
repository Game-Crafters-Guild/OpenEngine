# Contract test for cmake/VcpkgInstallStamp.cmake, run by ctest as
#   cmake -DSCRIPT=<module> -DWORK=<scratch dir> -P <this file>
# A scratch tree holds a manifest, overlays, a git checkout that stands for vcpkg, a compiler and an
# install root. Each case records an install, changes one thing, and asks the module again in a
# child process. No case runs vcpkg.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "VcpkgInstallStampTest.cmake: SCRIPT and WORK are required")
endif()

set(manifest "${WORK}/tree")
set(installed "${WORK}/build/vcpkg_installed")
set(stamp "${installed}/vcpkg/ge-install-stamp.txt")
set(checkout "${WORK}/vcpkg")

# The child process: one configure up to the point where vcpkg would run, and, for an install that
# succeeds, the record after it.
if(DEFINED STEP)
    include("${SCRIPT}")
    ge_vcpkg_packages_are_current(current "${installed}" "${manifest}" "${checkout}" "${checkout}/vcpkg.exe")
    if(current)
        message(STATUS "RESULT: current")
        return()
    endif()
    message(STATUS "RESULT: vcpkg runs")
    if(EXISTS "${stamp}")
        message(FATAL_ERROR "the stamp is still there while vcpkg runs")
    endif()
    if(STEP STREQUAL "install")
        # cmake/VcpkgPin.cmake sets the first when it resolves the tools, the second only for a tool
        # that is not the pinned one.
        set_property(GLOBAL PROPERTY GE_VCPKG_PINNED_TOOLS "${WORK}/downloads/cmake;${WORK}/downloads/pwsh")
        if(UNPINNED)
            set_property(GLOBAL PROPERTY GE_VCPKG_UNPINNED_TOOL "${UNPINNED}")
        endif()
        ge_vcpkg_record_install("${installed}")
    endif()
    return()
endif()

find_program(GIT_EXECUTABLE NAMES git REQUIRED)
set(git "${GIT_EXECUTABLE}" -C "${checkout}" -c user.name=test -c user.email=test@example.invalid
    -c commit.gpgsign=false -c core.hooksPath=none -c core.autocrlf=false)

function(run)
    execute_process(COMMAND ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "'${ARGN}' failed (exit ${rc}): ${out}")
    endif()
endfunction()

# Makes the scratch tree again, so that each case starts from the same state.
function(make_tree)
    file(REMOVE_RECURSE "${WORK}")
    file(WRITE "${manifest}/vcpkg.json" "{ \"name\": \"tree\" }")
    file(WRITE "${manifest}/vcpkg-configuration.json"
        "{ \"overlay-ports\": [\"ports\"], \"overlay-triplets\": [\"triplets\"] }")
    file(WRITE "${manifest}/ports/zlib/portfile.cmake" "one")
    file(WRITE "${manifest}/triplets/here.cmake"
        "# reads ENV{FROM_A_COMMENT}\n"
        "if(NOT DEFINED ENV{READ_BY_TRIPLET})\nendif()\n"
        "set(VCPKG_ENV_PASSTHROUGH PASSED_ONE\n    PASSED_TWO)\n"
        "list(APPEND VCPKG_ENV_PASSTHROUGH \"PASSED_THREE;PASSED_FOUR\")\n"
        "set(VCPKG_ENV_PASSTHROUGH_UNTRACKED UNTRACKED)\n")
    file(WRITE "${manifest}/triplets/other.cmake" "")
    file(WRITE "${manifest}/triplets/cross.cmake" "set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE cross.cmake)")
    file(WRITE "${manifest}/triplets/indirect.cmake" "set(VCPKG_ENV_PASSTHROUGH \${NAMES})")
    file(WRITE "${WORK}/more-ports/fmt/portfile.cmake" "one")
    file(WRITE "${WORK}/more-triplets/here.cmake" "if(DEFINED ENV{READ_BY_FIRST_FOLDER})\nendif()\n")

    file(WRITE "${checkout}/vcpkg.exe" "one")
    file(WRITE "${checkout}/scripts/ports.cmake" "one")
    file(WRITE "${checkout}/triplets/builtin.cmake" "")
    run(${git} init --quiet)
    run(${git} add scripts triplets)
    run(${git} commit --quiet -m one)
    file(WRITE "${checkout}/triplets/untracked.cmake" "")

    file(WRITE "${WORK}/downloads/cmake" "one")
    file(WRITE "${WORK}/downloads/pwsh" "one")
    file(WRITE "${WORK}/ProgramData/Microsoft/VisualStudio/Packages/_Instances/1/state.json" "one")
    foreach(compiler cc c++)
        file(WRITE "${WORK}/bin/${compiler}" "#!/bin/sh\necho 'compiler 1'\n")
        file(CHMOD "${WORK}/bin/${compiler}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
    endforeach()

    file(WRITE "${installed}/vcpkg/status" "Package: zlib\n")
    file(MAKE_DIRECTORY "${installed}/vcpkg/updates")
    file(WRITE "${installed}/vcpkg/info/zlib_1_here.list" "here/\nhere/include/\nhere/include/zlib.h\n")
    file(WRITE "${installed}/here/include/zlib.h" "")
    file(SIZE "${WORK}/bin/cc" size)
    file(TIMESTAMP "${WORK}/bin/cc" time "%s" UTC)
    file(WRITE "${installed}/vcpkg/compiler-file-hash-cache.json"
        "{ \"${WORK}/bin/cc\": { \"hash\": \"0\", \"size\": ${size}, \"timestamp\": ${time} } }")
endfunction()

# step(<check|install> <out text> [NAME=value for the environment | -DNAME=value]...)
function(step kind textVar)
    set(environment "ProgramData=${WORK}/ProgramData" "CC=${WORK}/bin/cc" "CXX=${WORK}/bin/c++")
    set(definitions -DVCPKG_TARGET_TRIPLET=here)
    foreach(argument IN LISTS ARGN)
        if(argument MATCHES "^-D")
            list(APPEND definitions "${argument}")
        else()
            list(APPEND environment "${argument}")
        endif()
    endforeach()
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env ${environment}
                ${CMAKE_COMMAND} -DSTEP=${kind} -DSCRIPT=${SCRIPT} -DWORK=${WORK} ${definitions}
                -P ${CMAKE_CURRENT_FUNCTION_LIST_FILE}
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    string(REGEX REPLACE "[ \t\r\n]+" " " text "${out}${err}")
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "${case}: ${text}")
    endif()
    set(${textVar} "${text}" PARENT_SCOPE)
endfunction()

function(expect text needle)
    string(FIND "${text}" "${needle}" at)
    if(at LESS 0)
        message(FATAL_ERROR "${case}: expected '${needle}' in: ${text}")
    endif()
endfunction()

# start(<case> [arguments of step]...): an install that finished, and an unchanged configure after it.
macro(start name)
    set(case "${name}")
    make_tree()
    step(install text ${ARGN})
    expect("${text}" "has no record of a finished install")
    step(check text ${ARGN})
    expect("${text}" "RESULT: current")
endmacro()

# The change made since start() makes vcpkg run, and the log names ${needle} as the reason. An
# install that fails after that leaves no stamp, so the next configure runs vcpkg again.
macro(expect_vcpkg_runs needle)
    step(check text ${ARGN})
    expect("${text}" "RESULT: vcpkg runs")
    expect("${text}" "${needle}")
    step(check text ${ARGN})
    expect("${text}" "RESULT: vcpkg runs")
endmacro()

# --- the inputs ---------------------------------------------------------------
# No option names other.cmake: it stands for the host triplet that vcpkg takes by itself.
foreach(file "tree/vcpkg.json" "tree/vcpkg-configuration.json" "tree/ports/zlib/portfile.cmake"
        "tree/triplets/here.cmake" "tree/triplets/other.cmake" "vcpkg/vcpkg.exe")
    start("a changed ${file}")
    file(APPEND "${WORK}/${file}" " ")
    expect_vcpkg_runs("${WORK}/${file} changed")
endforeach()

start("an added port file")
file(WRITE "${manifest}/ports/zlib/fix.patch" "")
expect_vcpkg_runs("ports/zlib/fix.patch changed")

start("a removed port file")
file(REMOVE "${manifest}/ports/zlib/portfile.cmake")
expect_vcpkg_runs("ports/zlib/portfile.cmake changed")

foreach(argument "VCPKG_OVERLAY_PORTS=${WORK}/more-ports" "-DVCPKG_OVERLAY_PORTS=${WORK}/more-ports")
    start("a changed port of ${argument}" "${argument}")
    file(APPEND "${WORK}/more-ports/fmt/portfile.cmake" " ")
    expect_vcpkg_runs("more-ports/fmt/portfile.cmake changed" "${argument}")
endforeach()

start("another commit of the vcpkg checkout")
file(APPEND "${checkout}/scripts/ports.cmake" "two")
run(${git} commit --quiet -a -m two)
expect_vcpkg_runs("${checkout} changed")

start("a local change in the scripts of the vcpkg checkout")
file(APPEND "${checkout}/scripts/ports.cmake" "local")
expect_vcpkg_runs("${checkout} changed")

start("a local change while git shows changes with another program" GIT_EXTERNAL_DIFF=true)
file(APPEND "${checkout}/scripts/ports.cmake" "local")
expect_vcpkg_runs("${checkout} changed" GIT_EXTERNAL_DIFF=true)

start("a changed triplet that the vcpkg checkout does not track" -DVCPKG_TARGET_TRIPLET=untracked)
file(APPEND "${checkout}/triplets/untracked.cmake" " ")
expect_vcpkg_runs("triplets/untracked.cmake changed" -DVCPKG_TARGET_TRIPLET=untracked)

foreach(argument VCPKG_TARGET_TRIPLET=other VCPKG_HOST_TRIPLET=builtin VCPKG_MANIFEST_FEATURES=tools
        VCPKG_MANIFEST_NO_DEFAULT_FEATURES=ON VCPKG_INSTALL_OPTIONS=--debug)
    start("-D${argument}")
    string(REGEX REPLACE "=.*" "" name "${argument}")
    expect_vcpkg_runs("${name} changed" "-D${argument}")
endforeach()

foreach(name READ_BY_TRIPLET PASSED_ONE PASSED_TWO PASSED_THREE PASSED_FOUR VCPKG_VISUAL_STUDIO_PATH)
    start("the environment variable ${name}")
    expect_vcpkg_runs("ENV{${name}} changed" "${name}=1")
endforeach()

# vcpkg takes the triplet of its command line before the one of the configuration.
start("a variable that the triplet of the first folder reads" "-DVCPKG_OVERLAY_TRIPLETS=${WORK}/more-triplets")
expect_vcpkg_runs("ENV{READ_BY_FIRST_FOLDER} changed"
    "-DVCPKG_OVERLAY_TRIPLETS=${WORK}/more-triplets" READ_BY_FIRST_FOLDER=1)

start("an environment variable that no input reads")
step(check text FROM_A_COMMENT=1 UNTRACKED=1)
expect("${text}" "RESULT: current")

start("another compiler choice")
if(CMAKE_HOST_WIN32)
    file(APPEND "${WORK}/ProgramData/Microsoft/VisualStudio/Packages/_Instances/1/state.json" "two")
    expect_vcpkg_runs("_Instances/1/state.json changed")
else()
    file(WRITE "${WORK}/bin/c++" "#!/bin/sh\necho 'compiler 2'\n")
    expect_vcpkg_runs("bin/c++ changed")
endif()

# --- the result ---------------------------------------------------------------
start("a compiler replaced in place")
file(APPEND "${WORK}/bin/cc" "# a new build of the same version\n")
expect_vcpkg_runs("bin/cc changed")

start("a compiler record that is not complete")
file(WRITE "${installed}/vcpkg/compiler-file-hash-cache.json" "{")
expect_vcpkg_runs("compiler-file-hash-cache.json is not complete")

start("a pinned tool replaced")
file(APPEND "${WORK}/downloads/pwsh" "two")
expect_vcpkg_runs("downloads/pwsh changed")

start("a pinned tool deleted")
file(REMOVE "${WORK}/downloads/cmake")
expect_vcpkg_runs("downloads/cmake changed")

start("an install that another program ran")
file(APPEND "${installed}/vcpkg/status" "Package: fmt\n")
expect_vcpkg_runs("vcpkg/status changed")

start("an install that another program did not finish")
file(WRITE "${installed}/vcpkg/updates/0" "")
expect_vcpkg_runs("shows an install that did not finish")

start("a deleted package database")
file(REMOVE "${installed}/vcpkg/status")
expect_vcpkg_runs("vcpkg/status does not exist")

start("a deleted install root")
file(REMOVE_RECURSE "${installed}")
expect_vcpkg_runs("has no record of a finished install")

start("a deleted package file")
file(REMOVE "${installed}/here/include/zlib.h")
expect_vcpkg_runs("here/include/zlib.h does not exist")
step(install text)
expect("${text}" "vcpkg does not restore it")
if(EXISTS "${stamp}")
    message(FATAL_ERROR "${case}: the install root is not complete and has a stamp")
endif()

# --- inputs that cannot be read -------------------------------------------------
foreach(row "cross|sets VCPKG_CHAINLOAD_TOOLCHAIN_FILE" "indirect|through another variable"
        "nowhere|no folder holds the triplet 'nowhere'")
    string(REPLACE "|" ";" row "${row}")
    list(GET row 0 triplet)
    list(GET row 1 reason)
    set(case "the triplet ${triplet}")
    make_tree()
    step(install text "-DVCPKG_TARGET_TRIPLET=${triplet}")
    expect("${text}" "${reason}")
    step(check text "-DVCPKG_TARGET_TRIPLET=${triplet}")
    expect("${text}" "RESULT: vcpkg runs")
endforeach()

# dependencies/vcpkg is inside the repository of the engine, which git then reads in its place.
set(case "a vcpkg folder that is not a git checkout, inside another repository")
make_tree()
file(REMOVE_RECURSE "${checkout}/.git")
run("${GIT_EXECUTABLE}" init --quiet "${WORK}")
run(${git} commit --quiet --allow-empty -m one)
step(install text)
expect("${text}" "git cannot read the vcpkg checkout")
step(check text)
expect("${text}" "RESULT: vcpkg runs")

set(case "a tool of the system in place of the pinned one")
make_tree()
step(install text -DUNPINNED=cmake)
expect("${text}" "no stamp, because vcpkg does not use its pinned tools (cmake)")
step(check text)
expect("${text}" "has no record of a finished install")

# --- VCPKG_MANIFEST_INSTALL is off for one project() call only -------------------
# The toolchain below has the option of the vcpkg toolchain and can stop as a failed project() does.
file(WRITE "${WORK}/option/toolchain.cmake" [[
include(CMakeDependentOption)
if(NOT SEEN)
    set(SEEN TRUE)
    set(VCPKG_MANIFEST_MODE ON)
    cmake_dependent_option(VCPKG_MANIFEST_INSTALL "doc" ON "VCPKG_MANIFEST_MODE" OFF)
    message(STATUS "TOOLCHAIN INSTALLS: ${VCPKG_MANIFEST_INSTALL}")
    if(STOP)
        message(FATAL_ERROR "project() stops")
    endif()
endif()
]])
file(WRITE "${WORK}/option/CMakeLists.txt" [[
cmake_minimum_required(VERSION 3.25)
include("${SCRIPT}")
ge_vcpkg_resume_manifest_install()
if(CURRENT)
    ge_vcpkg_suspend_manifest_install()
endif()
project(Option NONE)
ge_vcpkg_resume_manifest_install()
message(STATUS "AFTER: ${VCPKG_MANIFEST_INSTALL}")
]])
function(configure_option textVar)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -S ${WORK}/option -B ${WORK}/option/build -DSCRIPT=${SCRIPT}
                -DCMAKE_TOOLCHAIN_FILE=${WORK}/option/toolchain.cmake ${ARGN}
        OUTPUT_VARIABLE out ERROR_VARIABLE err)
    set(${textVar} "${out}${err}" PARENT_SCOPE)
endfunction()

set(case "a configure without vcpkg, then one that needs it")
configure_option(text -DCURRENT=ON -DSTOP=OFF)
expect("${text}" "TOOLCHAIN INSTALLS: OFF")
expect("${text}" "AFTER: ON")
configure_option(text -DCURRENT=OFF)
expect("${text}" "TOOLCHAIN INSTALLS: ON")

set(case "a configure without vcpkg that stops in project()")
configure_option(text -DCURRENT=ON -DSTOP=ON)
expect("${text}" "TOOLCHAIN INSTALLS: OFF")
expect("${text}" "project() stops")
configure_option(text -DCURRENT=OFF -DSTOP=OFF)
expect("${text}" "TOOLCHAIN INSTALLS: ON")

set(case "a tree that turned the manifest install off")
configure_option(text -DVCPKG_MANIFEST_INSTALL=OFF)
expect("${text}" "TOOLCHAIN INSTALLS: OFF")
configure_option(text)
expect("${text}" "TOOLCHAIN INSTALLS: OFF")

file(REMOVE_RECURSE "${WORK}")
message(STATUS "VcpkgInstallStampTest: all cases passed")
