# Contract test for cmake/StageRuntimeDependencies.cmake, run by ctest as
#   cmake -DSCRIPT=<staging script> -DWORK=<scratch dir> [-DCASE=<case>] -P <this file>
# The staging step keeps the module that it scans: a file of the same name in a search dir never replaces it.
# With CASE=UnchangedFileIsNotRead, a second step does not read the dependency that it staged in the first.
# With CASE=ForeignLibraryInUseIsKept, a linker holds a library that the module does not import.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "StageRuntimeDependenciesTest.cmake: SCRIPT and WORK are required")
endif()

set(_dest "${WORK}/dest")
set(_output "${WORK}/output")
set(_module "${_dest}/StagedModule.dll")

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${_dest}" "${_output}")

# Writes <output>/StagedDependency.dll as a copy of cmake.exe followed by <tail>, with the last-write time
# 2026-01-01 00:00:00 UTC. Two tails of one length give two files that only a content compare tells apart.
function(write_dependency_with_fixed_time _tail)
    set(_tmp "${WORK}/fixed-time")
    file(REMOVE_RECURSE "${_tmp}")
    file(MAKE_DIRECTORY "${_tmp}")
    file(COPY_FILE "${CMAKE_COMMAND}" "${_tmp}/StagedDependency.dll")
    file(APPEND "${_tmp}/StagedDependency.dll" "${_tail}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar cf "${WORK}/fixed-time.tar" "--mtime=2026-01-01 00:00:00 UTC"
        StagedDependency.dll WORKING_DIRECTORY "${_tmp}" RESULT_VARIABLE _rc_pack)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${WORK}/fixed-time.tar"
        WORKING_DIRECTORY "${_output}" RESULT_VARIABLE _rc_unpack)
    if(NOT _rc_pack EQUAL 0 OR NOT _rc_unpack EQUAL 0)
        message(FATAL_ERROR "cannot write StagedDependency.dll with a fixed time (${_rc_pack}, ${_rc_unpack})")
    endif()
endfunction()

# With WHILE_IN_USE <file>, the step runs while a process holds <file> open as a linker does.
function(stage)
    set(_holder "")
    if(ARGV0 STREQUAL "WHILE_IN_USE")
        set(_holder powershell -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/RunWhileFileIsInUse.ps1" "${ARGV1}")
    endif()
    execute_process(
        COMMAND ${_holder} ${CMAKE_COMMAND}
            "-DGE_RUNTIME_DEPS_EXECUTABLE=${_module}"
            "-DGE_RUNTIME_DEPS_DEST_DIR=${_dest}"
            "-DGE_RUNTIME_DEPS_SEARCH_DIRS=${_output}"
            "-DGE_STAGED_STATE_DIR=${WORK}/state"
            -P ${SCRIPT}
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "the staging script failed (${_rc}):\n${_out}${_err}")
    endif()
endfunction()

# Two valid images with different bytes: data after the end of an image does not change what a scan reads.
file(COPY_FILE "${CMAKE_COMMAND}" "${_module}")
file(COPY_FILE "${CMAKE_COMMAND}" "${_output}/StagedModule.dll")
file(APPEND "${_output}/StagedModule.dll" "an older link of the module")
file(SHA256 "${_module}" _fresh_hash)

set(_dependency "${_dest}/StagedDependency.dll")
file(COPY_FILE "${CMAKE_COMMAND}" "${_dependency}")
write_dependency_with_fixed_time("a newer link of the dependency")
file(SHA256 "${_output}/StagedDependency.dll" _dependency_hash)

if(CASE STREQUAL "ForeignLibraryInUseIsKept")
    file(SHA256 "${_dependency}" _older_hash)
    stage(WHILE_IN_USE "${_output}/StagedDependency.dll")
    file(SHA256 "${_dependency}" _kept_hash)
    if(NOT _kept_hash STREQUAL _older_hash)
        message(FATAL_ERROR "the step changed the staged copy of a library that it could not read")
    endif()
endif()

stage()

file(SHA256 "${_module}" _staged_hash)
if(NOT _staged_hash STREQUAL _fresh_hash)
    message(FATAL_ERROR
        "the staging step replaced the module that it scans with the older file of the same name in "
        "${_output}; the module must keep its fresh link")
endif()

file(SHA256 "${_dependency}" _refreshed_hash)
if(NOT _refreshed_hash STREQUAL _dependency_hash)
    message(FATAL_ERROR "the staging step did not refresh StagedDependency.dll from ${_output}")
endif()

if(CASE STREQUAL "UnchangedFileIsNotRead")
    write_dependency_with_fixed_time("a NEWER link of the dependency")
    stage()
    file(SHA256 "${_dependency}" _second_hash)
    if(NOT _second_hash STREQUAL _dependency_hash)
        message(FATAL_ERROR
            "the second staging step read StagedDependency.dll, whose source and staged copy did not change "
            "since the first step")
    endif()
endif()
