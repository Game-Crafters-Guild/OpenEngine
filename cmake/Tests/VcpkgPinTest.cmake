# Contract test for cmake/VcpkgPin.cmake: cmake -DSCRIPT=<pin script> -DWORK=<scratch> -P <this file>.
# Each case calls a pin function in a child CMake, so this driver can read the text of a FATAL_ERROR.
# The cases run real git on local repositories and file:// remotes, with no network.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "VcpkgPinTest.cmake: SCRIPT and WORK are required")
endif()

find_program(GIT_EXECUTABLE NAMES git)
if(NOT GIT_EXECUTABLE)
    message(FATAL_ERROR
        "VcpkgPinTest.cmake: git is not on PATH. The configure under test clones vcpkg with "
        "git, so a machine without it cannot build this repo either.")
endif()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

# --- the recorded pin itself -------------------------------------------------

include("${SCRIPT}")
# CMake's regex has no bounded repetition, so the width is a separate check.
string(LENGTH "${GE_VCPKG_COMMIT}" pinLength)
if(NOT GE_VCPKG_COMMIT MATCHES "^[0-9a-f]+$" OR NOT pinLength EQUAL 40)
    message(FATAL_ERROR
        "the recorded pin is not a full commit hash: GE_VCPKG_COMMIT='${GE_VCPKG_COMMIT}'. "
        "A branch name or an abbreviation would let two trees provision different checkouts.")
endif()

# make_checkout(<dir> <out first commit> <out second commit>) — a two-commit
# local repository with no remote.
function(make_checkout dir firstVar secondVar)
    file(MAKE_DIRECTORY "${dir}")
    execute_process(COMMAND ${GIT_EXECUTABLE} init --quiet "${dir}" COMMAND_ERROR_IS_FATAL ANY)
    foreach(subject IN ITEMS first second)
        file(WRITE "${dir}/revision" "${subject}")
        execute_process(COMMAND ${GIT_EXECUTABLE} -C "${dir}" add revision COMMAND_ERROR_IS_FATAL ANY)
        execute_process(
            COMMAND ${GIT_EXECUTABLE} -C "${dir}"
                    -c user.name=test -c user.email=test@example.invalid
                    commit --quiet -m "${subject}"
            COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND ${GIT_EXECUTABLE} -C "${dir}" rev-parse HEAD
            OUTPUT_VARIABLE sha OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        set(${subject}Sha "${sha}")
    endforeach()
    set(${firstVar} "${firstSha}" PARENT_SCOPE)
    set(${secondVar} "${secondSha}" PARENT_SCOPE)
endfunction()

# run_pin(<out rc> <out normalized output> <pin> <call>) — drives one pin
# function against ${pin}, which the driver sets after including the script so a
# case can pin a commit that exists in its own scratch checkout.
function(run_pin rcVar textVar pin call)
    set(driver "${WORK}/drive.cmake")
    file(WRITE "${driver}"
        "include(\"${SCRIPT}\")\n"
        "set(GE_VCPKG_COMMIT \"${pin}\")\n"
        "${call}\n")
    execute_process(COMMAND ${CMAKE_COMMAND} -P "${driver}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    # CMake indents and may break the lines of a message(); collapse all
    # whitespace so an assertion on the text cannot fail on formatting.
    string(REGEX REPLACE "[ \t\r\n]+" " " text "${out}${err}")
    set(${rcVar} "${rc}" PARENT_SCOPE)
    set(${textVar} "${text}" PARENT_SCOPE)
endfunction()

function(expect_states case text)
    foreach(needle IN LISTS ARGN)
        string(FIND "${text}" "${needle}" at)
        if(at LESS 0)
            message(FATAL_ERROR "${case}: the report does not state \"${needle}\".\n  Message: ${text}")
        endif()
    endforeach()
endfunction()

function(expect_silent_about case text)
    foreach(needle IN LISTS ARGN)
        string(FIND "${text}" "${needle}" at)
        if(NOT at LESS 0)
            message(FATAL_ERROR "${case}: the report states \"${needle}\" and must not.\n  Message: ${text}")
        endif()
    endforeach()
endfunction()

# expect_no_staging(<case> <dir>) — provisioning fetches into <dir>.fetch-<hex>
# and removes that folder on every path, the failures included.
function(expect_no_staging case dir)
    file(GLOB staging LIST_DIRECTORIES true "${dir}.fetch-*")
    if(staging)
        message(FATAL_ERROR "${case}: a staging folder is left behind: ${staging}")
    endif()
endfunction()

# --- a tree that has not provisioned vcpkg -----------------------------------

run_pin(rc text "0123456789012345678901234567890123456789"
        "ge_check_vcpkg_clone_pin(\"${WORK}/absent\")")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "a tree without a vcpkg checkout: the check failed (exit ${rc}): ${text}")
endif()
string(STRIP "${text}" stripped)
if(NOT stripped STREQUAL "")
    message(FATAL_ERROR
        "a tree without a vcpkg checkout: the check reported on a checkout that does not "
        "exist yet.\n  Message: ${text}")
endif()

# --- a vcpkg directory that is not a git checkout ----------------------------

file(MAKE_DIRECTORY "${WORK}/unpacked")
run_pin(rc text "0123456789012345678901234567890123456789"
        "ge_check_vcpkg_clone_pin(\"${WORK}/unpacked\")")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "a vcpkg directory that is not a git checkout: the check failed (exit ${rc}): ${text}")
endif()
expect_states("a vcpkg directory that is not a git checkout" "${text}"
    "is not a git checkout" "cannot be compared against the pin")

# --- a checkout on the pin ---------------------------------------------------

make_checkout("${WORK}/clone" firstSha secondSha)
run_pin(rc text "${secondSha}" "ge_check_vcpkg_clone_pin(\"${WORK}/clone\")")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "a checkout on the pin: the check failed (exit ${rc}): ${text}")
endif()
expect_states("a checkout on the pin" "${text}" "vcpkg checkout at the pinned commit ${secondSha}")
expect_silent_about("a checkout on the pin" "${text}" "is not at the pinned commit")

# --- a checkout on another commit --------------------------------------------
# The report names both commits, because "wrong commit" without the two values
# is not actionable, and states the one line that moves this tree onto the pin.

run_pin(rc text "${firstSha}" "ge_check_vcpkg_clone_pin(\"${WORK}/clone\")")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR
        "a checkout on another commit: the check refused (exit ${rc}) where it must report: ${text}")
endif()
expect_states("a checkout on another commit" "${text}"
    "vcpkg checkout is not at the pinned commit"
    "${firstSha}"
    "${secondSha}"
    "fetch origin ${firstSha}"
    "checkout --detach ${firstSha}"
    "GE_VCPKG_COMMIT in cmake/VcpkgPin.cmake")

# --- provisioning fetches only the pin, even when it is not the remote tip --

# The remote tip is a child of the pin, so a fetch of the pin's history or of
# the default branch adds a second commit. A file:// URL reaches the scratch
# repository through git's fetch protocol, with no network.
execute_process(COMMAND ${GIT_EXECUTABLE} -C "${WORK}/clone"
    -c user.name=test -c user.email=test@example.invalid
    commit --quiet --allow-empty -m tip COMMAND_ERROR_IS_FATAL ANY)

set(remote "file://${WORK}/clone")
if(CMAKE_HOST_WIN32)
    set(remote "file:///${WORK}/clone")
endif()
set(fresh "${WORK}/fresh checkout")
run_pin(rc text "${secondSha}" "ge_vcpkg_clone_pin(\"${fresh}\" \"${remote}\")")
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "provisioning onto the pin: the checkout failed (exit ${rc}): ${text}")
endif()
execute_process(COMMAND ${GIT_EXECUTABLE} -C "${fresh}" rev-parse HEAD
    OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${GIT_EXECUTABLE} -C "${fresh}" rev-parse --is-shallow-repository
    OUTPUT_VARIABLE shallow OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND ${GIT_EXECUTABLE} -C "${fresh}" rev-list --all --count
    OUTPUT_VARIABLE count OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
file(READ "${fresh}/revision" revision)
if(NOT head STREQUAL "${secondSha}" OR NOT shallow STREQUAL "true"
   OR NOT count STREQUAL "1" OR NOT revision STREQUAL "second")
    message(FATAL_ERROR
        "expected only the pinned revision ${secondSha}, got ${head} (shallow=${shallow}, commits=${count}, revision=${revision})")
endif()
expect_no_staging("provisioning onto the pin" "${fresh}")

# --- provisioning when the pin cannot be reached -----------------------------

set(missingSha "ffffffffffffffffffffffffffffffffffffffff")
set(retry "${WORK}/retry")
run_pin(rc text "${missingSha}" "ge_vcpkg_clone_pin(\"${retry}\" \"${remote}\")")
if(rc EQUAL 0 OR EXISTS "${retry}")
    message(FATAL_ERROR
        "provisioning at an unreachable pin: expected failure without a partial checkout: ${text}")
endif()
expect_states("provisioning at an unreachable pin" "${text}"
    "has commit ${missingSha}" "fetch --depth=1 --no-tags")
expect_no_staging("provisioning at an unreachable pin" "${retry}")

# --- provisioning when the pin is not a commit -------------------------------
# The fetch gets the tree and the checkout refuses it, so this case fails after
# the fetch, where a folder renamed before the checkout would stay.

execute_process(COMMAND ${GIT_EXECUTABLE} -C "${WORK}/clone" rev-parse "${secondSha}^{tree}"
    OUTPUT_VARIABLE treeSha OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
set(notCommit "${WORK}/not a commit")
run_pin(rc text "${treeSha}" "ge_vcpkg_clone_pin(\"${notCommit}\" \"${remote}\")")
if(rc EQUAL 0 OR EXISTS "${notCommit}")
    message(FATAL_ERROR
        "provisioning at a pin that is not a commit: expected failure without a checkout: ${text}")
endif()
expect_no_staging("provisioning at a pin that is not a commit" "${notCommit}")

# --- provisioning when the folder appears during the fetch -------------------
# Another configure of the same tree can make the folder first. Provisioning
# keeps that folder as it is and tells the user to run CMake again.

set(taken "${WORK}/taken")
file(WRITE "${taken}/kept" "")
run_pin(rc text "${secondSha}" "ge_vcpkg_clone_pin(\"${taken}\" \"${remote}\")")
if(rc EQUAL 0 OR NOT EXISTS "${taken}/kept" OR EXISTS "${taken}/.git")
    message(FATAL_ERROR
        "provisioning into a folder that appeared during the fetch: expected failure that keeps the folder: ${text}")
endif()
expect_states("provisioning into a folder that appeared during the fetch" "${text}"
    "appeared while this configure fetched vcpkg" "Run CMake again")
expect_no_staging("provisioning into a folder that appeared during the fetch" "${taken}")

# --- provisioning into a link to a folder that does not exist ----------------
# EXISTS is false for such a link, so the configure provisions. Provisioning
# refuses the link before git runs and does not change it. GIT_TRACE shows
# whether git ran. A host that cannot make the link skips this case.

set(link "${WORK}/link")
file(CREATE_LINK "${WORK}/gone" "${link}" SYMBOLIC RESULT linkRc)
if(NOT linkRc STREQUAL "0")
    message(STATUS
        "provisioning into a link to a folder that does not exist: skipped, this host cannot make a symbolic link: ${linkRc}")
else()
    set(trace "${WORK}/link-git-trace.log")
    run_pin(rc text "${secondSha}"
        "set(ENV{GIT_TRACE} \"${trace}\")\nge_vcpkg_clone_pin(\"${link}\" \"${remote}\")")
    if(rc EQUAL 0 OR NOT IS_SYMLINK "${link}" OR EXISTS "${link}")
        message(FATAL_ERROR
            "provisioning into a link to a folder that does not exist: expected failure that keeps the link: ${text}")
    endif()
    if(EXISTS "${trace}")
        file(STRINGS "${trace}" firstTraced LIMIT_COUNT 1)
        message(FATAL_ERROR
            "provisioning into a link to a folder that does not exist: git ran, so provisioning did "
            "not refuse the link before the fetch. First traced command: ${firstTraced}")
    endif()
    expect_states("provisioning into a link to a folder that does not exist" "${text}"
        "${link} is a link to " "gone, a folder that does not exist"
        "Remove the link and run CMake again")
    expect_no_staging("provisioning into a link to a folder that does not exist" "${link}")
endif()

# --- provisioning when the rename fails --------------------------------------
# A program holding a file in the staging folder, or a refused write in the
# parent folder, fails the rename after the checkout. Replacing the rename
# helper triggers this path on every host without relying on filesystem state.

set(renameFail "${WORK}/rename fails")
set(renameStagingRecord "${WORK}/rename-staging.txt")
set(renameError "simulated rename error")
string(CONCAT renameCall
    "function(z_ge_vcpkg_rename_staging outVar stagingDir cloneDir)\n"
    "    if(NOT IS_DIRECTORY \"\${stagingDir}\" OR NOT EXISTS \"\${stagingDir}/revision\")\n"
    "        message(FATAL_ERROR \"rename helper received an incomplete staging folder: \${stagingDir}\")\n"
    "    endif()\n"
    "    if(NOT cloneDir STREQUAL \"${renameFail}\")\n"
    "        message(FATAL_ERROR \"rename helper received unexpected destination: \${cloneDir}\")\n"
    "    endif()\n"
    "    file(WRITE \"${renameStagingRecord}\" \"\${stagingDir}\")\n"
    "    set(\${outVar} \"${renameError}\" PARENT_SCOPE)\n"
    "endfunction()\n"
    "ge_vcpkg_clone_pin(\"${renameFail}\" \"${remote}\")")
run_pin(rc text "${secondSha}" "${renameCall}")
if(rc EQUAL 0 OR EXISTS "${renameFail}")
    message(FATAL_ERROR
        "provisioning when the rename fails: expected failure without a checkout: ${text}")
endif()
if(NOT EXISTS "${renameStagingRecord}")
    message(FATAL_ERROR
        "provisioning when the rename fails: the rename helper did not record a valid staging folder: ${text}")
endif()
file(READ "${renameStagingRecord}" recordedStaging)
if(EXISTS "${recordedStaging}")
    message(FATAL_ERROR
        "provisioning when the rename fails: staging folder ${recordedStaging} was not removed")
endif()
expect_states("provisioning when the rename fails" "${text}"
    "Could not provision vcpkg into ${renameFail} at the pinned commit ${secondSha} (cmake/VcpkgPin.cmake)."
    "Could not rename ${recordedStaging} to ${renameFail}: ${renameError}."
    "Run CMake again."
    "On Windows, a program that scans new files can hold one of them for a short time."
    "To provision manually, run:"
    "git init \"${renameFail}\""
    "git -C \"${renameFail}\" remote add origin \"${remote}\""
    "git -C \"${renameFail}\" fetch --depth=1 --no-tags origin ${secondSha}"
    "git -C \"${renameFail}\" checkout --detach ${secondSha}"
    "-DCMAKE_TOOLCHAIN_FILE=<that checkout>/scripts/buildsystems/vcpkg.cmake")
expect_no_staging("provisioning when the rename fails" "${renameFail}")

# --- the rename helper itself ------------------------------------------------
# Verifies production z_ge_vcpkg_rename_staging returns "0" on a real rename
# and propagates a non-"0" error string when file(RENAME) fails.

set(helperSrc "${WORK}/helper rename src")
set(helperDst "${WORK}/helper rename dst")
file(WRITE "${helperSrc}/marker" "ok")
set(helperRc "stale")
z_ge_vcpkg_rename_staging(helperRc "${helperSrc}" "${helperDst}")
if(NOT helperRc STREQUAL "0" OR EXISTS "${helperSrc}" OR NOT EXISTS "${helperDst}/marker")
    message(FATAL_ERROR
        "the rename helper on an existing folder: expected rc=0 and moved folder, got rc='${helperRc}'")
endif()

set(helperRc "0")
z_ge_vcpkg_rename_staging(helperRc "${WORK}/missing staging" "${WORK}/missing dest")
if(helperRc STREQUAL "0" OR helperRc STREQUAL "")
    message(FATAL_ERROR
        "the rename helper on a missing source: expected a non-zero error string, got '${helperRc}'")
endif()

# --- provisioning without git ------------------------------------------------

set(noGit "${WORK}/no git")
file(MAKE_DIRECTORY "${WORK}/empty path")
run_pin(rc text "${secondSha}"
    "set(ENV{PATH} \"${WORK}/empty path\")\nge_vcpkg_clone_pin(\"${noGit}\" \"${remote}\")")
if(rc EQUAL 0 OR EXISTS "${noGit}")
    message(FATAL_ERROR "provisioning without git: expected failure without a checkout: ${text}")
endif()
expect_states("provisioning without git" "${text}" "git did not start" "put it on PATH")
expect_no_staging("provisioning without git" "${noGit}")

file(REMOVE_RECURSE "${WORK}")
