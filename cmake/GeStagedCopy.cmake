# GeStagedCopy.cmake
#
# Shared copy helper for the runtime-staging scripts, robust to a destination
# locked by a running process. On Windows a loaded PE image cannot be
# overwritten or deleted, but it CAN be renamed. `file(COPY_FILE ... ONLY_IF_DIFFERENT)`
# short-circuits to success when the destination is already identical, so a
# copy failure means the staged file is BOTH stale AND locked — exactly the
# case where letting the build exit 0 ships a stale runtime: the relaunched
# process silently runs old code while the developer debugs a phantom.
#
# Strategy: rename the locked stale file aside (the running process keeps its
# old image mapped) and copy the fresh one into place — the build stays green
# AND the staged output is current for the next launch. If even the rename
# fails, FAIL the build loudly; a silently stale staged runtime is never OK.

# _ge_staged_set_aside(<dest-file> <label> <reason>)
#
# Renames a locked staged file to '<name>.stale-<tag>' so that a fresh file can
# take its name; the running process keeps the old file open. If the rename
# fails, the build fails.
function(_ge_staged_set_aside _dest _label _reason)
  get_filename_component(_name "${_dest}" NAME)
  get_filename_component(_dest_dir "${_dest}" DIRECTORY)
  string(RANDOM LENGTH 8 _tag)
  file(RENAME "${_dest}" "${_dest}.stale-${_tag}" RESULT _rename_err)
  if(_rename_err)
    message(FATAL_ERROR
        "${_label}: staged '${_name}' in '${_dest_dir}' is STALE and cannot be "
        "replaced (${_reason}; rename-aside failed: ${_rename_err}). A "
        "running process (Editor/Player?) is holding it — close it and rebuild. "
        "Failing the build instead of leaving a stale runtime staged.")
  endif()
  message(STATUS
      "${_label}: '${_name}' was locked by a running process — renamed it aside "
      "to '${_name}.stale-${_tag}' (a later build cleans it up).")
endfunction()

# A record per destination, in the build folder, holds each staged file's source path and the size and
# write time of the source and the destination after the last good copy or compare. A file whose values
# all match is skipped unread. Any other state, or a missing or damaged record, takes the compare path.

# ge_staged_stat(<file> <out>)
#
# Sets <out> to "<size>|<last-write time>" of <file>, or to "" when it does not exist.
# It reads no content.
function(ge_staged_stat _file _out)
  if(NOT EXISTS "${_file}")
    set(${_out} "" PARENT_SCOPE)
    return()
  endif()
  file(SIZE "${_file}" _size)
  file(TIMESTAMP "${_file}" _time "%s.%f" UTC)
  set(${_out} "${_size}|${_time}" PARENT_SCOPE)
endfunction()

# Sets <out> to the record key of <dest-dir> when ge_staged_begin opened it, else to "".
function(_ge_staged_open_key _dest_dir _out)
  file(REAL_PATH "${_dest_dir}" _real)
  string(SHA1 _key "${_real}")
  get_property(_base GLOBAL PROPERTY "_GE_STAGED_${_key}_BASE")
  if(_base)
    set(${_out} "${_key}" PARENT_SCOPE)
  else()
    set(${_out} "" PARENT_SCOPE)
  endif()
endfunction()

# Loads the record into global properties. A record that is cut short or has a
# malformed line loads nothing, and the next ge_staged_end writes a new one.
function(_ge_staged_load_record _key _record)
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_NAMES" "")
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_CHANGED" TRUE)
  if(NOT EXISTS "${_record}")
    return()
  endif()
  file(STRINGS "${_record}" _lines ENCODING UTF-8)
  list(POP_BACK _lines _trailer)
  list(LENGTH _lines _count)
  if(NOT _trailer STREQUAL "end|${_count}")
    return()
  endif()
  set(_names "")
  set(_entries "")
  foreach(_line IN LISTS _lines)
    string(REPLACE "|" ";" _fields "${_line}")
    list(LENGTH _fields _field_count)
    if(NOT _field_count EQUAL 6)
      return()
    endif()
    list(POP_FRONT _fields _name)
    list(JOIN _fields "|" _entry)
    list(APPEND _names "${_name}")
    list(APPEND _entries "${_entry}")
  endforeach()
  foreach(_name _entry IN ZIP_LISTS _names _entries)
    set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_ENTRY_${_name}" "${_entry}")
  endforeach()
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_NAMES" "${_names}")
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_CHANGED" FALSE)
endfunction()

# ge_staged_begin(<dest-dir> <state-dir> <label>)
#
# Opens <dest-dir> for ge_staged_copy: takes its lock and loads its record from
# <state-dir> (a build-folder directory). Only one step stages into a destination
# at a time: a copy removes the staged file before it writes the new one, so a
# parallel step can find it missing or half written, and the record is read and
# written whole. The lock is released by ge_staged_end or when its process exits.
function(ge_staged_begin _dest_dir _state_dir _label)
  file(REAL_PATH "${_dest_dir}" _real)
  string(SHA1 _key "${_real}")
  set(_base "${_state_dir}/ge_staged_${_key}")
  file(LOCK "${_base}.lock" GUARD PROCESS RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR
        "${_label}: cannot lock '${_base}.lock' to stage into '${_dest_dir}' (${_rc}).")
  endif()
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_BASE" "${_base}")
  _ge_staged_load_record("${_key}" "${_base}.record")
endfunction()

# ge_staged_replace_file(<file> <content> <consequence>)
#
# Writes <content> to a new file and renames it over <file>, so a reader never sees
# a partial file. When the rename fails, it warns with <consequence> and keeps <file>.
function(ge_staged_replace_file _file _content _consequence)
  string(RANDOM LENGTH 8 _tag)
  file(WRITE "${_file}.${_tag}" "${_content}")
  file(RENAME "${_file}.${_tag}" "${_file}" RESULT _rename_err)
  if(_rename_err)
    file(REMOVE "${_file}.${_tag}")
    message(WARNING "cannot replace '${_file}' (${_rename_err}). ${_consequence}")
  endif()
endfunction()

# ge_staged_end(<dest-dir>)
#
# Writes the record of <dest-dir> when a file was compared or copied, then
# releases the lock. The record is written to a new file and renamed over the old one.
function(ge_staged_end _dest_dir)
  _ge_staged_open_key("${_dest_dir}" _key)
  if(NOT _key)
    message(FATAL_ERROR "ge_staged_end: '${_dest_dir}' was not opened with ge_staged_begin.")
  endif()
  get_property(_base GLOBAL PROPERTY "_GE_STAGED_${_key}_BASE")
  get_property(_changed GLOBAL PROPERTY "_GE_STAGED_${_key}_CHANGED")
  if(_changed)
    get_property(_names GLOBAL PROPERTY "_GE_STAGED_${_key}_NAMES")
    list(REMOVE_DUPLICATES _names)
    set(_content "")
    set(_count 0)
    foreach(_name IN LISTS _names)
      get_property(_entry GLOBAL PROPERTY "_GE_STAGED_${_key}_ENTRY_${_name}")
      string(APPEND _content "${_name}|${_entry}\n")
      math(EXPR _count "${_count} + 1")
    endforeach()
    string(APPEND _content "end|${_count}\n")
    ge_staged_replace_file("${_base}.record" "${_content}"
        "The next staging into '${_dest_dir}' compares the files again.")
  endif()
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_BASE" "")
  file(LOCK "${_base}.lock" RELEASE)
endfunction()

# ge_staged_copy(<src-file> <dest-dir> <label> [KEEP_WHILE_SOURCE_IS_IN_USE])
#
# Copies <src-file> into <dest-dir> when its content differs. In a destination
# opened with ge_staged_begin, a file that its record names as unchanged is not read.
# The copy runs in-process: a cmake process per file costs more than the comparisons.
# When <src-file> cannot be read, as while the linker writes it, the staged file stays and
# the build fails. With KEEP_WHILE_SOURCE_IS_IN_USE the step goes on, and the next step copies.
function(ge_staged_copy _src _dest_dir _label)
  cmake_parse_arguments(PARSE_ARGV 3 _arg "KEEP_WHILE_SOURCE_IS_IN_USE" "" "")
  get_filename_component(_name "${_src}" NAME)
  set(_dest "${_dest_dir}/${_name}")
  _ge_staged_open_key("${_dest_dir}" _key)
  if(NOT _key)
    _ge_staged_copy_file("${_src}" "${_dest}" "${_label}" "${_arg_KEEP_WHILE_SOURCE_IS_IN_USE}" _copied)
    return()
  endif()

  # The source is measured before the copy: a source that changes during the copy
  # then fails the match in the next step. A missing destination never matches.
  ge_staged_stat("${_src}" _src_stat)
  ge_staged_stat("${_dest}" _dest_stat)
  get_property(_entry GLOBAL PROPERTY "_GE_STAGED_${_key}_ENTRY_${_name}")
  # Trap: a source rewritten with the same size and the same write time is not seen. A file
  # system with one-second times can hit this on a same-size relink inside that second.
  if(_entry STREQUAL "${_src}|${_src_stat}|${_dest_stat}")
    return()
  endif()

  _ge_staged_copy_file("${_src}" "${_dest}" "${_label}" "${_arg_KEEP_WHILE_SOURCE_IS_IN_USE}" _copied)
  if(NOT _copied)
    return()
  endif()
  ge_staged_stat("${_dest}" _dest_stat)
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_ENTRY_${_name}" "${_src}|${_src_stat}|${_dest_stat}")
  set_property(GLOBAL APPEND PROPERTY "_GE_STAGED_${_key}_NAMES" "${_name}")
  set_property(GLOBAL PROPERTY "_GE_STAGED_${_key}_CHANGED" TRUE)
endfunction()

# Compares <src> with <dest> and copies when they differ; a locked stale <dest> is renamed aside.
# Sets <copied-out> to FALSE when <src> cannot be read and <keep> is true.
function(_ge_staged_copy_file _src _dest _label _keep _copied_out)
  set(${_copied_out} TRUE PARENT_SCOPE)
  get_filename_component(_dest_dir "${_dest}" DIRECTORY)
  file(COPY_FILE "${_src}" "${_dest}" ONLY_IF_DIFFERENT RESULT _rc)
  if(_rc EQUAL 0)
    return()
  endif()

  # CMake ends the result with "(input)" when it could not read <src>. It then did not touch <dest>.
  if(_rc MATCHES "\\(input\\)$")
    if(NOT _keep)
      message(FATAL_ERROR
          "${_label}: cannot read '${_src}' to stage it into '${_dest_dir}' (${_rc}). Another build "
          "step writes it now. Build again; if this repeats, add a build dependency on the target "
          "that writes it.")
    endif()
    message(STATUS
        "${_label}: '${_src}' is in use (${_rc}), so '${_dest_dir}' keeps its copy until the next "
        "staging step.")
    set(${_copied_out} FALSE PARENT_SCOPE)
    return()
  endif()

  _ge_staged_set_aside("${_dest}" "${_label}" "copy rc=${_rc}")
  file(COPY_FILE "${_src}" "${_dest}" ONLY_IF_DIFFERENT RESULT _rc2)
  if(NOT _rc2 EQUAL 0)
    message(FATAL_ERROR
        "${_label}: failed staging '${_src}' -> '${_dest_dir}' (rc=${_rc2}) even "
        "after renaming the locked destination aside. The staged runtime is "
        "STALE — failing the build instead of shipping it.")
  endif()
endfunction()

# Best-effort cleanup of rename-aside leftovers. Files still mapped by a live
# process survive REMOVE silently and get another chance next build.
function(ge_staged_copy_cleanup _dest_dir)
  file(GLOB _ge_stale_leftovers "${_dest_dir}/*.stale-*")
  if(_ge_stale_leftovers)
    file(REMOVE ${_ge_stale_leftovers})
  endif()
endfunction()

# ge_staged_link_debug_symbols(<module-file> <dest-dir> <label>)
#
# Stages the PDB beside a Windows module into <dest-dir> as a hard link, so a
# copy of the staged folder carries the PDB of each module it loads. A hard link
# has the timestamp of its file; a link to a PDB that the linker replaced is older.
function(ge_staged_link_debug_symbols _module _dest_dir _label)
  get_filename_component(_module_dir "${_module}" DIRECTORY)
  get_filename_component(_stem "${_module}" NAME_WLE)
  set(_src "${_module_dir}/${_stem}.pdb")
  set(_dest "${_dest_dir}/${_stem}.pdb")
  if(NOT EXISTS "${_src}")
    return()
  endif()
  if(EXISTS "${_dest}" AND "${_dest}" IS_NEWER_THAN "${_src}")
    return()
  endif()

  file(CREATE_LINK "${_src}" "${_dest}" RESULT _rc COPY_ON_ERROR)
  if(_rc EQUAL 0)
    return()
  endif()

  _ge_staged_set_aside("${_dest}" "${_label}" "link: ${_rc}")
  file(CREATE_LINK "${_src}" "${_dest}" RESULT _rc2 COPY_ON_ERROR)
  if(NOT _rc2 EQUAL 0)
    message(FATAL_ERROR "${_label}: failed staging '${_src}' -> '${_dest_dir}' (${_rc2}).")
  endif()
endfunction()
