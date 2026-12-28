# RefreshStagedCopies.cmake
#
# Script-mode POST_BUILD step of a library that programs stage beside themselves
# (ge_refresh_staged_copies in cmake/OutputLayout.cmake): copies the fresh link
# over the staged copy in each folder that a program's staging fills.
# A folder without a staged copy is skipped: no program there has been built,
# and its own staging creates the copy when one is.
#
# Inputs:
# - GE_LIBRARY_FILE         : full path to the linked library
# - GE_STAGED_DIRECTORIES   : folders that staging steps fill (CMake list)
# - GE_OWN_COPY_DIRECTORIES : the folders in that list that hold another file under the library's name (optional)
# - GE_STAGED_STATE_DIR     : build-folder directory that holds the per-destination locks and records

include("${CMAKE_CURRENT_LIST_DIR}/GeStagedCopy.cmake")

if(NOT DEFINED GE_STAGED_STATE_DIR OR GE_STAGED_STATE_DIR STREQUAL "")
  message(FATAL_ERROR "RefreshStagedCopies: GE_STAGED_STATE_DIR must be set")
endif()

if(GE_OWN_COPY_DIRECTORIES)
  list(REMOVE_ITEM GE_STAGED_DIRECTORIES ${GE_OWN_COPY_DIRECTORIES})
endif()
get_filename_component(_ge_library_name "${GE_LIBRARY_FILE}" NAME)
foreach(_ge_staged_dir IN LISTS GE_STAGED_DIRECTORIES)
  if(EXISTS "${_ge_staged_dir}/${_ge_library_name}")
    # A program's own runtime staging writes into the same directory.
    ge_staged_begin("${_ge_staged_dir}" "${GE_STAGED_STATE_DIR}" "RefreshStagedCopies")
    # A copy renamed aside by an earlier refresh, while a running process held
    # it, is removed here once that process has let go.
    ge_staged_copy_cleanup("${_ge_staged_dir}")
    ge_staged_copy("${GE_LIBRARY_FILE}" "${_ge_staged_dir}" "RefreshStagedCopies")
    ge_staged_end("${_ge_staged_dir}")
  endif()
endforeach()
