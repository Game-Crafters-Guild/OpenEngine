# Contract test for cmake/StageRuntimeDependencies.cmake, run by ctest as
#   cmake -DSCRIPT=<staging script> -DWORK=<scratch dir> -P <this file>
# The staging step keeps the module that it scans: a file of the same name in a search dir never replaces it.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "StageRuntimeDependenciesTest.cmake: SCRIPT and WORK are required")
endif()

set(_dest "${WORK}/dest")
set(_output "${WORK}/output")
set(_module "${_dest}/StagedModule.dll")

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${_dest}" "${_output}")

# Two valid images with different bytes: data after the end of an image does not change what a scan reads.
file(COPY_FILE "${CMAKE_COMMAND}" "${_module}")
file(COPY_FILE "${CMAKE_COMMAND}" "${_output}/StagedModule.dll")
file(APPEND "${_output}/StagedModule.dll" "an older link of the module")
file(SHA256 "${_module}" _fresh_hash)

set(_dependency "${_dest}/StagedDependency.dll")
file(COPY_FILE "${CMAKE_COMMAND}" "${_dependency}")
file(COPY_FILE "${CMAKE_COMMAND}" "${_output}/StagedDependency.dll")
file(APPEND "${_output}/StagedDependency.dll" "a newer link of the dependency")
file(SHA256 "${_output}/StagedDependency.dll" _dependency_hash)

execute_process(
    COMMAND ${CMAKE_COMMAND}
        "-DGE_RUNTIME_DEPS_EXECUTABLE=${_module}"
        "-DGE_RUNTIME_DEPS_DEST_DIR=${_dest}"
        "-DGE_RUNTIME_DEPS_SEARCH_DIRS=${_output}"
        "-DGE_RUNTIME_DEPS_LOCK_DIR=${WORK}/locks"
        -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the staging script failed (${_rc}):\n${_out}${_err}")
endif()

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
