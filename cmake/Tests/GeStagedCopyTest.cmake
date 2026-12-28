# Contract test for the staging record of cmake/GeStagedCopy.cmake, run by ctest as
#   cmake -DSCRIPT=<GeStagedCopy.cmake> -DREFRESH=<RefreshStagedCopies.cmake> -DWORK=<scratch dir> -DCASE=<case> -P <this file>
# The stager is RefreshStagedCopies.cmake, except for a deleted destination, which it skips by design.
#
# The probe for "not read": `cmake -E tar --mtime` gives a source new bytes with the same size and
# last-write time. Only a content compare sees that change, so a step that keeps the old destination did
# not read the source.
if(NOT DEFINED SCRIPT OR NOT DEFINED REFRESH OR NOT DEFINED WORK OR NOT DEFINED CASE)
  message(FATAL_ERROR "GeStagedCopyTest.cmake: SCRIPT, REFRESH, WORK and CASE are required")
endif()

set(_lib "${WORK}/lib")
# A record line holds the source path, so this case puts a non-ASCII letter in that path.
if(CASE STREQUAL "UnchangedFileUnderANonAsciiFolderIsNotRead")
  set(_lib "${WORK}/lib-Ü")
endif()
set(_app "${WORK}/app")
set(_state "${WORK}/state")
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${_lib}" "${_app}" "${_state}")

# Writes <dir>/<name> with <content> and the last-write time 2026-01-01 00:00:00 UTC.
function(write_with_fixed_time _dir _name _content)
  set(_tmp "${WORK}/fixed-time")
  file(REMOVE_RECURSE "${_tmp}")
  file(MAKE_DIRECTORY "${_tmp}")
  file(WRITE "${_tmp}/${_name}" "${_content}")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E tar cf "${WORK}/fixed-time.tar" "--mtime=2026-01-01 00:00:00 UTC" "${_name}"
      WORKING_DIRECTORY "${_tmp}" RESULT_VARIABLE _rc_pack)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E tar xf "${WORK}/fixed-time.tar"
      WORKING_DIRECTORY "${_dir}" RESULT_VARIABLE _rc_unpack)
  if(NOT _rc_pack EQUAL 0 OR NOT _rc_unpack EQUAL 0)
    message(FATAL_ERROR "cannot write '${_dir}/${_name}' with a fixed time (${_rc_pack}, ${_rc_unpack})")
  endif()
endfunction()

# Runs the refresh of <library> into the application directory and fails the test when it fails.
function(refresh _library)
  execute_process(
      COMMAND "${CMAKE_COMMAND}"
          "-DGE_LIBRARY_FILE=${_library}"
          "-DGE_STAGED_DIRECTORIES=${_app}"
          "-DGE_STAGED_STATE_DIR=${_state}"
          -P "${REFRESH}"
      RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "the refresh of '${_library}' failed (${_rc}):\n${_out}${_err}")
  endif()
  set(REFRESH_OUTPUT "${_out}${_err}" PARENT_SCOPE)
endfunction()

function(expect_content _file _expected _why)
  file(READ "${_file}" _actual)
  if(NOT _actual STREQUAL _expected)
    message(FATAL_ERROR "${_why}: '${_file}' holds '${_actual}', expected '${_expected}'")
  endif()
endfunction()

function(expect_time _file _expected _why)
  file(TIMESTAMP "${_file}" _actual "%s.%f" UTC)
  if(NOT _actual STREQUAL _expected)
    message(FATAL_ERROR "${_why}: the last-write time of '${_file}' moved from ${_expected} to ${_actual}")
  endif()
endfunction()

if(CASE STREQUAL "UnchangedFileIsNotRead" OR CASE STREQUAL "UnchangedFileUnderANonAsciiFolderIsNotRead")
  write_with_fixed_time("${_lib}" "Lib.dll" "fresh link AAAA")
  file(WRITE "${_app}/Lib.dll" "older staged copy")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "fresh link AAAA" "the first refresh did not stage the library")
  file(TIMESTAMP "${_app}/Lib.dll" _staged_time "%s.%f" UTC)

  write_with_fixed_time("${_lib}" "Lib.dll" "fresh link BBBB")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "fresh link AAAA"
      "the second refresh read a file whose source and destination did not change since the first")
  expect_time("${_app}/Lib.dll" "${_staged_time}" "the second refresh wrote an unchanged file")

elseif(CASE STREQUAL "ChangedFileIsCopiedAgain")
  file(WRITE "${_lib}/Lib.dll" "link one")
  file(WRITE "${_app}/Lib.dll" "older staged copy")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "link one" "the first refresh did not stage the library")

  file(WRITE "${_lib}/Lib.dll" "link two, a longer one")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "link two, a longer one" "a source with a new size was not copied")

  # file(WRITE) gives the source a new time; the size stays.
  file(WRITE "${_lib}/Lib.dll" "link six, a longer one")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "link six, a longer one" "a source with a new time was not copied")

  file(WRITE "${_app}/Lib.dll" "edited out of band....")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "link six, a longer one" "a destination edited out of band was not copied again")

  file(WRITE "${WORK}/other.dll" "another file, same len")
  file(COPY_FILE "${WORK}/other.dll" "${_app}/Lib.dll")
  refresh("${_lib}/Lib.dll")
  expect_content("${_app}/Lib.dll" "link six, a longer one" "a destination replaced out of band was not copied again")

  # The refresh skips an application without a staged copy, so a deleted destination goes through the helper.
  file(WRITE "${WORK}/stage-one.cmake"
      "include(\"${SCRIPT}\")\n"
      "ge_staged_begin(\"${_app}\" \"${_state}\" Test)\n"
      "ge_staged_copy(\"${_lib}/Lib.dll\" \"${_app}\" Test)\n"
      "ge_staged_end(\"${_app}\")\n")
  file(REMOVE "${_app}/Lib.dll")
  execute_process(COMMAND "${CMAKE_COMMAND}" -P "${WORK}/stage-one.cmake" RESULT_VARIABLE _rc ERROR_VARIABLE _err)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "staging into a folder whose copy was deleted failed (${_rc}): ${_err}")
  endif()
  expect_content("${_app}/Lib.dll" "link six, a longer one" "a deleted destination was not copied again")

elseif(CASE STREQUAL "DamagedRecordTakesTheCompare")
  # Each damaged record must give the result of a step without a record: the changed bytes are copied.
  # A second file after Lib.dll keeps a record that lost its last line from naming no file.
  foreach(_damage IN ITEMS missing cut-short other-files)
    write_with_fixed_time("${_lib}" "Lib.dll" "fresh link AAAA")
    file(WRITE "${_lib}/Spare.dll" "spare link")
    file(WRITE "${_app}/Lib.dll" "older staged copy")
    file(WRITE "${_app}/Spare.dll" "older spare")
    file(REMOVE_RECURSE "${_state}")
    refresh("${_lib}/Lib.dll")
    refresh("${_lib}/Spare.dll")
    file(GLOB _records "${_state}/*.record")
    list(LENGTH _records _record_count)
    if(NOT _record_count EQUAL 1)
      message(FATAL_ERROR "the refresh wrote ${_record_count} records into '${_state}', expected 1")
    endif()
    file(STRINGS "${_records}" _lines)
    if(_damage STREQUAL "missing")
      file(REMOVE "${_records}")
    elseif(_damage STREQUAL "cut-short")
      list(POP_BACK _lines)
      list(JOIN _lines "\n" _text)
      file(WRITE "${_records}" "${_text}\n")
    else()
      list(TRANSFORM _lines REPLACE "^Lib\\.dll\\|" "Other.dll|")
      list(JOIN _lines "\n" _text)
      file(WRITE "${_records}" "${_text}\n")
    endif()

    write_with_fixed_time("${_lib}" "Lib.dll" "fresh link BBBB")
    refresh("${_lib}/Lib.dll")
    expect_content("${_app}/Lib.dll" "fresh link BBBB" "with a record that is ${_damage}, the refresh did not compare")
  endforeach()

elseif(CASE STREQUAL "ConcurrentStagersKeepAWholeRecord")
  write_with_fixed_time("${_lib}" "First.dll" "first link AAAA")
  write_with_fixed_time("${_lib}" "Second.dll" "second link AAAA")
  file(WRITE "${_app}/First.dll" "older first")
  file(WRITE "${_app}/Second.dll" "older second")
  # execute_process runs the commands of one call at the same time.
  execute_process(
      COMMAND "${CMAKE_COMMAND}" "-DGE_LIBRARY_FILE=${_lib}/First.dll" "-DGE_STAGED_DIRECTORIES=${_app}"
          "-DGE_STAGED_STATE_DIR=${_state}" -P "${REFRESH}"
      COMMAND "${CMAKE_COMMAND}" "-DGE_LIBRARY_FILE=${_lib}/Second.dll" "-DGE_STAGED_DIRECTORIES=${_app}"
          "-DGE_STAGED_STATE_DIR=${_state}" -P "${REFRESH}"
      RESULTS_VARIABLE _results ERROR_VARIABLE _err)
  if(NOT _results STREQUAL "0;0")
    message(FATAL_ERROR "two refreshes into one folder at the same time failed (${_results}): ${_err}")
  endif()
  expect_content("${_app}/First.dll" "first link AAAA" "a concurrent refresh left the first library stale")
  expect_content("${_app}/Second.dll" "second link AAAA" "a concurrent refresh left the second library stale")

  # A whole record names both files: neither is read again.
  write_with_fixed_time("${_lib}" "First.dll" "first link BBBB")
  write_with_fixed_time("${_lib}" "Second.dll" "second link BBBB")
  refresh("${_lib}/First.dll")
  refresh("${_lib}/Second.dll")
  expect_content("${_app}/First.dll" "first link AAAA" "after two concurrent refreshes the record lost the first library")
  expect_content("${_app}/Second.dll" "second link AAAA" "after two concurrent refreshes the record lost the second library")

elseif(CASE STREQUAL "LockedDestinationIsRenamedAside")
  # A running process maps its image: Windows refuses to overwrite the file but allows a rename.
  file(COPY_FILE "${CMAKE_COMMAND}" "${_app}/Held.exe")
  write_with_fixed_time("${_lib}" "Held.exe" "fresh link AAAA")
  execute_process(
      COMMAND "${_app}/Held.exe" -E sleep 3
      COMMAND "${CMAKE_COMMAND}" "-DGE_LIBRARY_FILE=${_lib}/Held.exe" "-DGE_STAGED_DIRECTORIES=${_app}"
          "-DGE_STAGED_STATE_DIR=${_state}" -P "${REFRESH}"
      RESULTS_VARIABLE _results OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  if(NOT _results STREQUAL "0;0")
    message(FATAL_ERROR "the refresh over a running image failed (${_results}): ${_out}${_err}")
  endif()
  file(GLOB _aside "${_app}/Held.exe.stale-*")
  if(NOT _aside)
    message(FATAL_ERROR "the running image was not renamed aside; output:\n${_out}${_err}")
  endif()
  expect_content("${_app}/Held.exe" "fresh link AAAA" "the refresh over a running image left it stale")

  # The record holds the copy made after the rename, so the next refresh reads nothing and removes the leftover.
  write_with_fixed_time("${_lib}" "Held.exe" "fresh link BBBB")
  refresh("${_lib}/Held.exe")
  expect_content("${_app}/Held.exe" "fresh link AAAA" "after a rename aside the record did not hold the new copy")
  file(GLOB _aside "${_app}/Held.exe.stale-*")
  if(_aside)
    message(FATAL_ERROR "the refresh did not remove the renamed-aside image: ${_aside}")
  endif()

else()
  message(FATAL_ERROR "GeStagedCopyTest.cmake: unknown CASE '${CASE}'")
endif()
