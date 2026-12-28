# Lets a configure whose vcpkg packages are current run without vcpkg.
#
# Each `vcpkg install` takes the locks of the checkout's buildtrees and packages folders, also when
# there is nothing to install, so the trees that share a checkout wait for each other. A finished
# install writes ${installedDir}/vcpkg/ge-install-stamp.txt: one "<input> <hash>" line for each input
# that decides what vcpkg installs, and one for each part of the result. A configure that computes the
# same lines has the packages that an install would give.
#
# An input that this file cannot read, such as the compiler of a toolchain that a triplet
# chainloads (Emscripten), gives no stamp: vcpkg runs in each configure of that tree.

set(GE_VCPKG_INSTALL_STAMP "vcpkg/ge-install-stamp.txt")

# Sets ${outVar} to TRUE when the packages in ${installedDir} are what an install from
# ${manifestDir} with the checkout ${vcpkgDir} would give. FALSE says why in the log and removes the
# stamp, so an install that then fails or stops leaves none. Call before anything runs vcpkg.
function(ge_vcpkg_packages_are_current outVar installedDir manifestDir vcpkgDir vcpkgExe)
    set(${outVar} FALSE PARENT_SCOPE)
    set(stampFile "${installedDir}/${GE_VCPKG_INSTALL_STAMP}")
    z_ge_vcpkg_install_inputs(inputs unknown "${manifestDir}" "${vcpkgDir}" "${vcpkgExe}")
    set_property(GLOBAL PROPERTY GE_VCPKG_INSTALL_INPUTS "${inputs}")

    set(reason "${unknown}")
    if(reason STREQUAL "" AND NOT EXISTS "${stampFile}")
        set(reason "${installedDir} has no record of a finished install")
    endif()
    if(reason STREQUAL "")
        file(STRINGS "${stampFile}" tools REGEX "^tool ")
        list(TRANSFORM tools REPLACE "^tool (.+) [^ ]+$" "\\1")
        z_ge_vcpkg_install_result(result reason "${installedDir}" "${tools}")
    endif()
    if(reason STREQUAL "")
        file(READ "${stampFile}" recorded)
        z_ge_vcpkg_first_difference(reason "${recorded}" "${inputs}${result}")
    endif()
    if(reason STREQUAL "")
        message(STATUS "vcpkg packages: current, vcpkg does not run (${stampFile})")
        set(${outVar} TRUE PARENT_SCOPE)
        return()
    endif()
    message(STATUS "vcpkg packages: vcpkg runs, because ${reason}")
    file(REMOVE "${stampFile}")
endfunction()

# Writes the stamp for the inputs that ge_vcpkg_packages_are_current() read before the install. Call
# after each configure-time installer succeeded and the install guards accepted its result. A tool
# that is not the pinned one gives no stamp: the pinned one can appear later and replace it.
function(ge_vcpkg_record_install installedDir)
    get_property(inputs GLOBAL PROPERTY GE_VCPKG_INSTALL_INPUTS)
    get_property(tools GLOBAL PROPERTY GE_VCPKG_PINNED_TOOLS)
    get_property(unpinnedTool GLOBAL PROPERTY GE_VCPKG_UNPINNED_TOOL)
    if("${inputs}" STREQUAL "")
        return()
    endif()
    if("${tools}" STREQUAL "" OR NOT "${unpinnedTool}" STREQUAL "")
        message(STATUS "vcpkg packages: no stamp, because vcpkg does not use its pinned tools (${unpinnedTool})")
        return()
    endif()
    z_ge_vcpkg_install_result(result incomplete "${installedDir}" "${tools}")
    if(NOT incomplete STREQUAL "")
        message(WARNING
            "${incomplete}, and vcpkg does not restore it. Delete ${installedDir} and configure "
            "again; the packages come back from the vcpkg binary cache.")
        return()
    endif()
    file(WRITE "${installedDir}/${GE_VCPKG_INSTALL_STAMP}" "${inputs}${result}")
endfunction()

# Turns the manifest install of the vcpkg toolchain off for one project() call. The toolchain writes
# the value that it sees into the cache, so ge_vcpkg_resume_manifest_install() must follow; the
# cache entry tells the next configure to do it when project() stops with an error.
macro(ge_vcpkg_suspend_manifest_install)
    set(GE_VCPKG_MANIFEST_INSTALL_SUSPENDED TRUE CACHE INTERNAL
        "VCPKG_MANIFEST_INSTALL is OFF for one project() call only")
    set(VCPKG_MANIFEST_INSTALL OFF)
endmacro()

# Undoes ge_vcpkg_suspend_manifest_install(). Call at the start of a configure and after project().
macro(ge_vcpkg_resume_manifest_install)
    if(GE_VCPKG_MANIFEST_INSTALL_SUSPENDED)
        unset(GE_VCPKG_MANIFEST_INSTALL_SUSPENDED CACHE)
        unset(VCPKG_MANIFEST_INSTALL)
        set(VCPKG_MANIFEST_INSTALL ON CACHE BOOL "Install the dependencies listed in your manifest" FORCE)
    endif()
endmacro()

# Appends "<name> <hash of value>" to ${linesVar}.
function(z_ge_vcpkg_add_value linesVar name value)
    string(SHA256 hash "${value}")
    set(${linesVar} "${${linesVar}}${name} ${hash}\n" PARENT_SCOPE)
endfunction()

# Appends "<label> <hash of size and time>" for ${program}, as vcpkg identifies a compiler.
function(z_ge_vcpkg_add_program linesVar label program)
    set(identity "absent")
    if(EXISTS "${program}")
        file(SIZE "${program}" size)
        file(TIMESTAMP "${program}" time "%s" UTC)
        set(identity "${size} ${time}")
    endif()
    z_ge_vcpkg_add_value(${linesVar} "${label}" "${identity}")
    set(${linesVar} "${${linesVar}}" PARENT_SCOPE)
endfunction()

# Appends one line for each file below ${folder}.
function(z_ge_vcpkg_add_folder linesVar folder)
    set(lines "${${linesVar}}")
    file(GLOB_RECURSE files "${folder}/*")
    foreach(file IN LISTS files)
        file(SHA256 "${file}" hash)
        string(APPEND lines "${file} ${hash}\n")
    endforeach()
    set(${linesVar} "${lines}" PARENT_SCOPE)
endfunction()

# Sets ${outVar} to the folders that vcpkg reads overlays of ${kind} (ports or triplets) from, in its
# order: the CMake variable (the command line of vcpkg), the configuration, the environment.
function(z_ge_vcpkg_overlay_folders outVar kind manifestDir)
    string(TOUPPER "VCPKG_OVERLAY_${kind}" variable)
    set(folders ${${variable}})
    if(EXISTS "${manifestDir}/vcpkg-configuration.json")
        file(READ "${manifestDir}/vcpkg-configuration.json" configuration)
        string(JSON count ERROR_VARIABLE noneListed LENGTH "${configuration}" "overlay-${kind}")
        if(NOT noneListed AND count GREATER 0)
            math(EXPR last "${count} - 1")
            foreach(index RANGE ${last})
                string(JSON folder GET "${configuration}" "overlay-${kind}" ${index})
                list(APPEND folders "${folder}")
            endforeach()
        endif()
    endif()
    file(TO_CMAKE_PATH "$ENV{${variable}}" environmentFolders)
    list(APPEND folders ${environmentFolders})
    set(absolute "")
    foreach(folder IN LISTS folders)
        cmake_path(ABSOLUTE_PATH folder BASE_DIRECTORY "${manifestDir}" NORMALIZE)
        list(APPEND absolute "${folder}")
    endforeach()
    list(REMOVE_DUPLICATES absolute)
    set(${outVar} "${absolute}" PARENT_SCOPE)
endfunction()

# Sets ${linesVar} to the lines of the inputs, or ${unknownVar} to the input that cannot be read.
function(z_ge_vcpkg_install_inputs linesVar unknownVar manifestDir vcpkgDir vcpkgExe)
    set(${linesVar} "" PARENT_SCOPE)
    set(${unknownVar} "" PARENT_SCOPE)
    set(lines "")

    foreach(file "${manifestDir}/vcpkg.json" "${manifestDir}/vcpkg-configuration.json" "${vcpkgExe}")
        if(NOT EXISTS "${file}")
            set(${unknownVar} "${file} does not exist" PARENT_SCOPE)
            return()
        endif()
        file(SHA256 "${file}" hash)
        string(APPEND lines "${file} ${hash}\n")
    endforeach()

    foreach(variable VCPKG_TARGET_TRIPLET VCPKG_HOST_TRIPLET VCPKG_MANIFEST_FEATURES
            VCPKG_MANIFEST_NO_DEFAULT_FEATURES VCPKG_FEATURE_FLAGS VCPKG_INSTALL_OPTIONS
            VCPKG_OVERLAY_PORTS VCPKG_OVERLAY_TRIPLETS)
        z_ge_vcpkg_add_value(lines "${variable}" "${${variable}}")
    endforeach()

    z_ge_vcpkg_overlay_folders(portFolders ports "${manifestDir}")
    z_ge_vcpkg_overlay_folders(tripletFolders triplets "${manifestDir}")
    foreach(folder IN LISTS portFolders tripletFolders)
        if(NOT IS_DIRECTORY "${folder}")
            set(${unknownVar} "the overlay folder ${folder} does not exist" PARENT_SCOPE)
            return()
        endif()
        z_ge_vcpkg_add_folder(lines "${folder}")
    endforeach()

    # The scripts and built-in triplets of the checkout are part of each package's ABI hash. Without
    # --git-dir, git would read the repository around a folder that has no .git of its own.
    set(git git --no-optional-locks -C "${vcpkgDir}" --git-dir=.git)
    execute_process(COMMAND ${git} rev-parse HEAD
        OUTPUT_VARIABLE head RESULT_VARIABLE headResult ERROR_QUIET)
    execute_process(COMMAND ${git} diff --no-ext-diff --no-textconv HEAD -- scripts triplets
        OUTPUT_VARIABLE localChanges RESULT_VARIABLE diffResult ERROR_QUIET)
    if(NOT headResult EQUAL 0 OR NOT diffResult EQUAL 0)
        set(${unknownVar} "git cannot read the vcpkg checkout ${vcpkgDir}" PARENT_SCOPE)
        return()
    endif()
    z_ge_vcpkg_add_value(lines "${vcpkgDir}" "${head}${localChanges}")

    set(environmentNames VCPKG_FEATURE_FLAGS VCPKG_DEFAULT_HOST_TRIPLET VCPKG_VISUAL_STUDIO_PATH
        VCPKG_KEEP_ENV_VARS VCPKG_FORCE_SYSTEM_BINARIES)
    foreach(triplet IN LISTS VCPKG_TARGET_TRIPLET VCPKG_HOST_TRIPLET)
        z_ge_vcpkg_triplet_environment(lines names unknown "${triplet}"
            ${tripletFolders} "${vcpkgDir}/triplets" "${vcpkgDir}/triplets/community")
        if(NOT unknown STREQUAL "")
            set(${unknownVar} "${unknown}" PARENT_SCOPE)
            return()
        endif()
        list(APPEND environmentNames ${names})
    endforeach()
    list(REMOVE_DUPLICATES environmentNames)
    foreach(name IN LISTS environmentNames)
        # A triplet can tell an empty variable from one that is not set.
        set(value "not set")
        if(DEFINED ENV{${name}})
            set(value "=$ENV{${name}}")
        endif()
        z_ge_vcpkg_add_value(lines "ENV{${name}}" "${value}")
    endforeach()

    z_ge_vcpkg_compiler_choice(compilers unknown)
    if(NOT unknown STREQUAL "")
        set(${unknownVar} "${unknown}" PARENT_SCOPE)
        return()
    endif()
    set(${linesVar} "${lines}${compilers}" PARENT_SCOPE)
endfunction()

# Appends the line of the file of ${triplet}, and sets ${namesVar} to the environment variables that it
# reads. The file is the one in the first folder that holds the triplet, as vcpkg looks it up.
function(z_ge_vcpkg_triplet_environment linesVar namesVar unknownVar triplet)
    set(${namesVar} "" PARENT_SCOPE)
    set(${unknownVar} "" PARENT_SCOPE)
    foreach(folder IN LISTS ARGN)
        if(NOT EXISTS "${folder}/${triplet}.cmake")
            continue()
        endif()
        file(READ "${folder}/${triplet}.cmake" code)
        string(REGEX REPLACE "#[^\n]*" "" code "${code}")
        string(REGEX REPLACE "[ \t\r\n\";]+" " " code "${code}")
        if(code MATCHES "VCPKG_CHAINLOAD_TOOLCHAIN_FILE|VCPKG_HASH_ADDITIONAL_FILES")
            set(${unknownVar} "the triplet ${triplet} sets ${CMAKE_MATCH_0}, which the stamp cannot check"
                PARENT_SCOPE)
            return()
        endif()
        if(code MATCHES "ENV{[^}]*\\$|VCPKG_ENV_PASSTHROUGH +[A-Za-z0-9_ ]*\\$")
            set(${unknownVar} "the triplet ${triplet} names an environment variable through another variable"
                PARENT_SCOPE)
            return()
        endif()
        file(SHA256 "${folder}/${triplet}.cmake" hash)
        set(${linesVar} "${${linesVar}}${folder}/${triplet}.cmake ${hash}\n" PARENT_SCOPE)
        set(names "")
        string(REGEX MATCHALL "ENV{[A-Za-z0-9_]+}" reads "${code}")
        foreach(read IN LISTS reads)
            string(REGEX REPLACE "^ENV{(.+)}$" "\\1" name "${read}")
            list(APPEND names "${name}")
        endforeach()
        string(REGEX MATCHALL "VCPKG_ENV_PASSTHROUGH +[A-Za-z0-9_ ]+" passed "${code}")
        foreach(entry IN LISTS passed)
            string(REGEX REPLACE "^VCPKG_ENV_PASSTHROUGH +" "" entry "${entry}")
            separate_arguments(entry)
            list(APPEND names ${entry})
        endforeach()
        set(${namesVar} "${names}" PARENT_SCOPE)
        return()
    endforeach()
    set(${unknownVar} "no folder holds the triplet '${triplet}'" PARENT_SCOPE)
endfunction()

# Sets ${linesVar} to what decides the compiler that vcpkg takes: the Visual Studio instances on
# Windows, elsewhere the held pair (cmake/VcpkgHostCompiler.cmake) and the version it reports.
function(z_ge_vcpkg_compiler_choice linesVar unknownVar)
    set(${linesVar} "" PARENT_SCOPE)
    set(${unknownVar} "" PARENT_SCOPE)
    set(lines "")
    if(CMAKE_HOST_WIN32)
        file(TO_CMAKE_PATH "$ENV{ProgramData}/Microsoft/VisualStudio/Packages/_Instances" instances)
        file(GLOB states "${instances}/*/state.json")
        if(NOT states)
            set(${unknownVar} "${instances} names no Visual Studio instance" PARENT_SCOPE)
            return()
        endif()
        foreach(state IN LISTS states)
            file(SHA256 "${state}" hash)
            string(APPEND lines "${state} ${hash}\n")
        endforeach()
    else()
        foreach(compiler "$ENV{CC}" "$ENV{CXX}")
            execute_process(COMMAND "${compiler}" --version
                OUTPUT_VARIABLE version RESULT_VARIABLE result ERROR_QUIET)
            if(NOT result EQUAL 0)
                set(${unknownVar} "'${compiler} --version' failed (${result})" PARENT_SCOPE)
                return()
            endif()
            string(REGEX REPLACE "\n.*" "" version "${version}")
            z_ge_vcpkg_add_value(lines "${compiler}" "${version}")
        endforeach()
    endif()
    set(${linesVar} "${lines}" PARENT_SCOPE)
endfunction()

# Sets ${linesVar} to the lines of the result: vcpkg's package database, and each compiler and each
# tool of ${tools} that it used. ${incompleteVar} names the first part of the result that is absent.
function(z_ge_vcpkg_install_result linesVar incompleteVar installedDir tools)
    set(${linesVar} "" PARENT_SCOPE)
    set(${incompleteVar} "" PARENT_SCOPE)
    if(NOT EXISTS "${installedDir}/vcpkg/status")
        set(${incompleteVar} "${installedDir}/vcpkg/status does not exist" PARENT_SCOPE)
        return()
    endif()
    file(SHA256 "${installedDir}/vcpkg/status" hash)
    set(lines "${installedDir}/vcpkg/status ${hash}\n")

    # vcpkg keeps the changes of an install that did not finish here.
    file(GLOB unfinished "${installedDir}/vcpkg/updates/*")
    if(unfinished)
        list(GET unfinished 0 first)
        set(${incompleteVar} "${first} shows an install that did not finish" PARENT_SCOPE)
        return()
    endif()

    file(GLOB packageLists "${installedDir}/vcpkg/info/*.list")
    foreach(packageList IN LISTS packageLists)
        file(STRINGS "${packageList}" entries REGEX "[^/]$")
        foreach(entry IN LISTS entries)
            if(NOT EXISTS "${installedDir}/${entry}")
                set(${incompleteVar} "${installedDir}/${entry} does not exist" PARENT_SCOPE)
                return()
            endif()
        endforeach()
    endforeach()

    set(compilerFile "${installedDir}/vcpkg/compiler-file-hash-cache.json")
    if(EXISTS "${compilerFile}")
        file(READ "${compilerFile}" compilers)
        string(JSON count ERROR_VARIABLE broken LENGTH "${compilers}")
        if(broken)
            set(${incompleteVar} "${compilerFile} is not complete" PARENT_SCOPE)
            return()
        endif()
        foreach(index RANGE ${count})
            if(index EQUAL count)
                break()
            endif()
            string(JSON compiler MEMBER "${compilers}" ${index})
            z_ge_vcpkg_add_program(lines "${compiler}" "${compiler}")
        endforeach()
    endif()
    foreach(tool IN LISTS tools)
        z_ge_vcpkg_add_program(lines "tool ${tool}" "${tool}")
    endforeach()
    set(${linesVar} "${lines}" PARENT_SCOPE)
endfunction()

# Sets ${outVar} to a phrase that names the first input that differs, or to "" when none does.
function(z_ge_vcpkg_first_difference outVar recorded current)
    set(${outVar} "" PARENT_SCOPE)
    if(recorded STREQUAL current)
        return()
    endif()
    string(REGEX MATCHALL "[^\n]+" recordedLines "${recorded}")
    string(REGEX MATCHALL "[^\n]+" currentLines "${current}")
    foreach(line IN LISTS currentLines recordedLines)
        if(line IN_LIST recordedLines AND line IN_LIST currentLines)
            continue()
        endif()
        string(REGEX REPLACE " [^ ]*$" "" name "${line}")
        set(${outVar} "${name} changed since the last install" PARENT_SCOPE)
        return()
    endforeach()
    set(${outVar} "the record of the last install has other lines" PARENT_SCOPE)
endfunction()
