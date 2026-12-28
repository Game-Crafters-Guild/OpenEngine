# Scan contract test for cmake/StageRuntimeDependencies.cmake, run by ctest as
#   cmake -DSCRIPT=<staging script> -DCOMPILER=<MSVC compiler> -DWORK=<scratch dir> -DCASE=<case> -P <this file>
# A staging step reuses the last scan of its module only while the module, the library names in each folder
# that the scan resolves from, and each resolved dependency are as that scan saw them.
#
# The probe for "a scan ran": a step given a dependency tool that does not exist fails only when it scans.
# The fixtures are two-line DLLs linked without the C runtime, so the compile needs no SDK.
if(NOT DEFINED SCRIPT OR NOT DEFINED COMPILER OR NOT DEFINED WORK OR NOT DEFINED CASE)
  message(FATAL_ERROR "StageRuntimeDependenciesScanTest.cmake: SCRIPT, COMPILER, WORK and CASE are required")
endif()

set(_build "${WORK}/build")
set(_dest "${WORK}/dest")
# A scan record line holds the destination path, so this case puts a non-ASCII letter in that path.
if(CASE STREQUAL "NoOpUnderANonAsciiFolderStartsNoScan")
  set(_dest "${WORK}/dest-Ü")
endif()
set(_early "${WORK}/early")
set(_late "${WORK}/late")
set(_state "${WORK}/state")
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${_build}/a" "${_build}/b" "${_build}/x" "${_dest}" "${_early}" "${_late}")

get_filename_component(_tools "${COMPILER}" DIRECTORY)
# Compiles <source text> in <dir> and links <name>.dll there against the import libraries <libs>.
function(build_dll _dir _name _source _libs)
  file(WRITE "${_dir}/${_name}.c" "${_source}")
  execute_process(COMMAND "${COMPILER}" -nologo -c -GS- -Zl -Od "${_name}.c"
      WORKING_DIRECTORY "${_dir}" RESULT_VARIABLE _rc_compile OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  execute_process(COMMAND "${_tools}/link.exe" -nologo -dll -noentry -nodefaultlib "-out:${_name}.dll" "${_name}.obj" ${_libs}
      WORKING_DIRECTORY "${_dir}" RESULT_VARIABLE _rc_link OUTPUT_VARIABLE _out2 ERROR_VARIABLE _err2)
  if(NOT _rc_compile EQUAL 0 OR NOT _rc_link EQUAL 0)
    message(FATAL_ERROR "the fixture ${_name}.dll did not build (${_rc_compile}, ${_rc_link}):\n${_out}${_err}${_out2}${_err2}")
  endif()
endfunction()

build_dll("${_build}/a" Dep "__declspec(dllexport) int DepValue(void) { return 1; }\n" "")
build_dll("${_build}/b" Dep "__declspec(dllexport) int DepValue(void) { return 2; }\n" "")
build_dll("${_build}/a" Extra "__declspec(dllexport) int ExtraValue(void) { return 3; }\n" "")
build_dll("${_build}/a" Module
    "__declspec(dllimport) int DepValue(void);\n__declspec(dllexport) int ModuleValue(void) { return DepValue(); }\n"
    "${_build}/a/Dep.lib")
string(CONCAT _module_x_source
    "__declspec(dllimport) int DepValue(void);\n__declspec(dllimport) int ExtraValue(void);\n"
    "__declspec(dllexport) int ModuleValue(void) { return DepValue() + ExtraValue(); }\n")
build_dll("${_build}/x" Module "${_module_x_source}" "${_build}/a/Dep.lib;${_build}/a/Extra.lib")

# Runs the staging step of dest/Module.dll with the search folders in SEARCH_ORDER. With NO_TOOL the
# dependency tool does not exist. With WHILE_IN_USE <file> a process holds <file> open as a linker does.
# Sets STAGE_RC and STAGE_OUTPUT.
function(stage)
  set(_tool "")
  set(_holder "")
  if(ARGV0 STREQUAL "NO_TOOL")
    set(_tool "-DCMAKE_GET_RUNTIME_DEPENDENCIES_COMMAND=${WORK}/no-such-tool.exe")
  elseif(ARGV0 STREQUAL "WHILE_IN_USE")
    set(_holder powershell -NoProfile -ExecutionPolicy Bypass
        -File "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/RunWhileFileIsInUse.ps1" "${ARGV1}")
  endif()
  execute_process(
      COMMAND ${_holder} "${CMAKE_COMMAND}"
          "-DGE_RUNTIME_DEPS_EXECUTABLE=${_dest}/Module.dll"
          "-DGE_RUNTIME_DEPS_DEST_DIR=${_dest}"
          "-DGE_RUNTIME_DEPS_SEARCH_DIRS=${SEARCH_ORDER}"
          "-DGE_STAGED_STATE_DIR=${_state}"
          ${_tool}
          -P "${SCRIPT}"
      RESULT_VARIABLE _rc OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
  set(STAGE_RC "${_rc}" PARENT_SCOPE)
  set(STAGE_OUTPUT "${_out}${_err}" PARENT_SCOPE)
endfunction()

function(expect_staged _why)
  stage(${ARGN})
  if(NOT STAGE_RC EQUAL 0)
    message(FATAL_ERROR "${_why}: the staging step failed (${STAGE_RC}):\n${STAGE_OUTPUT}")
  endif()
endfunction()

function(expect_scan _why)
  stage(NO_TOOL)
  if(STAGE_RC EQUAL 0 OR NOT STAGE_OUTPUT MATCHES "no-such-tool|dumpbin|objdump")
    message(FATAL_ERROR "${_why}: the staging step did not scan (${STAGE_RC}):\n${STAGE_OUTPUT}")
  endif()
endfunction()

function(expect_same _actual _expected _why)
  file(SHA256 "${_actual}" _actual_hash)
  file(SHA256 "${_expected}" _expected_hash)
  if(NOT _actual_hash STREQUAL _expected_hash)
    message(FATAL_ERROR "${_why}: '${_actual}' is not '${_expected}'")
  endif()
endfunction()

set(SEARCH_ORDER "${_early};${_late}")
file(COPY_FILE "${_build}/a/Module.dll" "${_dest}/Module.dll")
file(COPY_FILE "${_build}/a/Dep.dll" "${_late}/Dep.dll")

if(CASE STREQUAL "NoOpStartsNoScan" OR CASE STREQUAL "NoOpUnderANonAsciiFolderStartsNoScan")
  expect_staged("the first step")
  expect_same("${_dest}/Dep.dll" "${_late}/Dep.dll" "the first step did not stage the dependency")
  expect_staged("a step in which nothing changed scanned the module" NO_TOOL)
  expect_same("${_dest}/Dep.dll" "${_late}/Dep.dll" "a step without a scan lost the dependency")

elseif(CASE STREQUAL "NewDllInAnEarlierFolderIsStaged")
  # The module imports Extra.dll, which no folder holds yet.
  file(COPY_FILE "${_build}/x/Module.dll" "${_dest}/Module.dll")
  expect_staged("the first step")
  if(EXISTS "${_dest}/Extra.dll")
    message(FATAL_ERROR "the first step staged Extra.dll, which no folder holds")
  endif()
  file(COPY_FILE "${_build}/a/Extra.dll" "${_early}/Extra.dll")
  file(COPY_FILE "${_build}/b/Dep.dll" "${_early}/Dep.dll")
  expect_staged("the step after new libraries appeared in the earlier folder")
  if(NOT EXISTS "${_dest}/Extra.dll")
    message(FATAL_ERROR "a library that appeared in an earlier search folder was not staged:\n${STAGE_OUTPUT}")
  endif()
  expect_same("${_dest}/Extra.dll" "${_early}/Extra.dll" "Extra.dll is not the earlier folder's copy")
  expect_same("${_dest}/Dep.dll" "${_early}/Dep.dll" "Dep.dll did not change to the earlier folder's copy")

elseif(CASE STREQUAL "SearchFolderOrderChangeIsScanned")
  # Both folders hold a Dep.dll with other bytes: only the search order picks the copy that is staged.
  file(COPY_FILE "${_build}/b/Dep.dll" "${_early}/Dep.dll")
  expect_staged("the first step")
  expect_same("${_dest}/Dep.dll" "${_early}/Dep.dll" "the first step did not stage the earlier folder copy")
  set(SEARCH_ORDER "${_late};${_early}")
  expect_staged("the step after the search folders changed order")
  expect_same("${_dest}/Dep.dll" "${_late}/Dep.dll" "after the search order changed, Dep.dll is not the now-first folder copy")

elseif(CASE STREQUAL "RewrittenModuleIsScanned")
  expect_staged("the first step")
  file(COPY_FILE "${_build}/x/Module.dll" "${_dest}/Module.dll")
  expect_scan("a step after the module was relinked")

elseif(CASE STREQUAL "ChangedDependencyIsScanned")
  expect_staged("the first step")
  file(COPY_FILE "${_build}/b/Dep.dll" "${_late}/Dep.dll")
  expect_scan("a step after a resolved dependency was replaced")

  expect_staged("the step that scans the replaced dependency")
  file(REMOVE "${_late}/Dep.dll")
  file(REMOVE "${_dest}/Dep.dll")
  expect_scan("a step after a resolved dependency was deleted")

elseif(CASE STREQUAL "NeededLibraryInUseFails")
  # The module imports Dep.dll, so its step must not end with an older Dep.dll beside the module.
  expect_staged("the first step")
  file(COPY_FILE "${_build}/b/Dep.dll" "${_late}/Dep.dll")
  stage(WHILE_IN_USE "${_late}/Dep.dll")
  if(STAGE_RC EQUAL 0 OR NOT STAGE_OUTPUT MATCHES "cannot read")
    message(FATAL_ERROR "a step that could not read an imported library did not report it (${STAGE_RC}):\n${STAGE_OUTPUT}")
  endif()
  expect_same("${_dest}/Dep.dll" "${_build}/a/Dep.dll" "the failed step did not keep the staged library")
  expect_staged("the step after the library is free")
  expect_same("${_dest}/Dep.dll" "${_build}/b/Dep.dll" "the step after the library is free did not stage it")

elseif(CASE STREQUAL "DamagedScanEntryIsScanned")
  foreach(_damage IN ITEMS cut-short altered-line)
    file(REMOVE_RECURSE "${_state}")
    expect_staged("the first step")
    file(GLOB _records "${_state}/ge_staged_scan_*.record")
    list(LENGTH _records _record_count)
    if(NOT _record_count EQUAL 1)
      message(FATAL_ERROR "the step wrote ${_record_count} scan records into '${_state}', expected 1")
    endif()
    file(STRINGS "${_records}" _lines)
    if(_damage STREQUAL "cut-short")
      list(POP_BACK _lines)
    else()
      list(TRANSFORM _lines REPLACE "^exe\\|" "exe|x")
    endif()
    list(JOIN _lines "\n" _text)
    file(WRITE "${_records}" "${_text}\n")
    expect_scan("a step with a scan record that is ${_damage}")
  endforeach()

else()
  message(FATAL_ERROR "StageRuntimeDependenciesScanTest.cmake: unknown CASE '${CASE}'")
endif()
