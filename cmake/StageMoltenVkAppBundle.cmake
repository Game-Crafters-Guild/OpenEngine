# StageMoltenVkAppBundle.cmake
#
# Stages libMoltenVK.dylib and its matching MoltenVK_icd.json into a macOS .app bundle.
#
# Required (via -D on cmake -P):
# - GE_APP_EXE: full path to Contents/MacOS/<exe>
#
# Optional:
# - GE_REQUIRE_MOLTENVK: ON/OFF (default ON) - fail if MoltenVK cannot be found
# - GE_MOLTENVK_VERBOSE: ON/OFF (default OFF)
# - GE_MOLTENVK_SOURCE_LIB: explicit libMoltenVK.dylib path
# - GE_MOLTENVK_SOURCE_ICD: explicit MoltenVK_icd.json path (requires GE_MOLTENVK_SOURCE_LIB)
# - VCPKG_INSTALLED_DIR / VCPKG_TARGET_TRIPLET: passed through when available

if(NOT APPLE)
  return()
endif()

if(NOT DEFINED GE_APP_EXE OR GE_APP_EXE STREQUAL "")
  message(FATAL_ERROR "StageMoltenVkAppBundle: GE_APP_EXE must be set (path to Contents/MacOS/<exe>)")
endif()
if(NOT EXISTS "${GE_APP_EXE}")
  message(FATAL_ERROR "StageMoltenVkAppBundle: executable not found: ${GE_APP_EXE}")
endif()

set(_require ON)
if(DEFINED GE_REQUIRE_MOLTENVK)
  set(_require "${GE_REQUIRE_MOLTENVK}")
endif()
set(_verbose OFF)
if(DEFINED GE_MOLTENVK_VERBOSE)
  set(_verbose "${GE_MOLTENVK_VERBOSE}")
endif()

get_filename_component(_macos_dir "${GE_APP_EXE}" DIRECTORY)
get_filename_component(_contents_dir "${_macos_dir}" DIRECTORY)
get_filename_component(_app_dir "${_contents_dir}" DIRECTORY)

set(_icd_dir "${_contents_dir}/Resources/vulkan/icd.d")
set(_dst_lib "${_icd_dir}/libMoltenVK.dylib")
set(_dst_json "${_icd_dir}/MoltenVK_icd.json")

function(_ge_exists_first _out_var)
  set(_found "")
  foreach(_path IN LISTS ARGN)
    if(_found STREQUAL "" AND NOT _path STREQUAL "" AND EXISTS "${_path}")
      set(_found "${_path}")
    endif()
  endforeach()
  set(${_out_var} "${_found}" PARENT_SCOPE)
endfunction()

# Resolves MoltenVK_icd.json within the same installation prefix as _lib_path.
# Checks both the logical prefix and the symlink target prefix so Homebrew Cellar links match.
function(_ge_find_sibling_icd _lib_path _out_var)
  set(_paths "${_lib_path}")
  file(REAL_PATH "${_lib_path}" _real_path)
  if(NOT _real_path STREQUAL _lib_path)
    list(APPEND _paths "${_real_path}")
  endif()

  set(_cands "")
  foreach(_path IN LISTS _paths)
    get_filename_component(_lib_dir "${_path}" DIRECTORY)
    get_filename_component(_prefix_dir "${_lib_dir}" DIRECTORY)
    get_filename_component(_grandparent_dir "${_prefix_dir}" DIRECTORY)
    get_filename_component(_prefix_name "${_prefix_dir}" NAME)

    list(APPEND _cands
      "${_lib_dir}/MoltenVK_icd.json"
      "${_prefix_dir}/etc/vulkan/icd.d/MoltenVK_icd.json"
      "${_prefix_dir}/share/vulkan/icd.d/MoltenVK_icd.json"
      "${_prefix_dir}/icd/MoltenVK_icd.json"
      "${_grandparent_dir}/icd/MoltenVK_icd.json"
    )
    if(_prefix_name STREQUAL "debug")
      list(APPEND _cands
        "${_grandparent_dir}/share/vulkan/icd.d/MoltenVK_icd.json"
        "${_grandparent_dir}/etc/vulkan/icd.d/MoltenVK_icd.json"
      )
    endif()
    if(_prefix_dir STREQUAL "/usr/local" OR _prefix_dir STREQUAL "/usr")
      list(APPEND _cands "/etc/vulkan/icd.d/MoltenVK_icd.json")
    endif()
  endforeach()

  if(_cands)
    list(REMOVE_DUPLICATES _cands)
  endif()
  _ge_exists_first(_found ${_cands})
  set(${_out_var} "${_found}" PARENT_SCOPE)
endfunction()

set(_explicit_lib "")
if(DEFINED GE_MOLTENVK_SOURCE_LIB AND NOT "${GE_MOLTENVK_SOURCE_LIB}" STREQUAL "")
  if(NOT EXISTS "${GE_MOLTENVK_SOURCE_LIB}")
    message(FATAL_ERROR "StageMoltenVkAppBundle: GE_MOLTENVK_SOURCE_LIB not found: ${GE_MOLTENVK_SOURCE_LIB}")
  endif()
  set(_explicit_lib "${GE_MOLTENVK_SOURCE_LIB}")
endif()

set(_explicit_icd "")
if(DEFINED GE_MOLTENVK_SOURCE_ICD AND NOT "${GE_MOLTENVK_SOURCE_ICD}" STREQUAL "")
  if(NOT EXISTS "${GE_MOLTENVK_SOURCE_ICD}")
    message(FATAL_ERROR "StageMoltenVkAppBundle: GE_MOLTENVK_SOURCE_ICD not found: ${GE_MOLTENVK_SOURCE_ICD}")
  endif()
  set(_explicit_icd "${GE_MOLTENVK_SOURCE_ICD}")
endif()

set(_src_lib "")
set(_src_icd "")
set(_first_existing_lib "")

if(NOT _explicit_lib STREQUAL "")
  set(_src_lib "${_explicit_lib}")
  if(NOT _explicit_icd STREQUAL "")
    set(_src_icd "${_explicit_icd}")
  else()
    _ge_find_sibling_icd("${_src_lib}" _src_icd)
  endif()
else()
  set(_lib_cands
    "/opt/homebrew/lib/libMoltenVK.dylib"
    "/usr/local/lib/libMoltenVK.dylib"
  )

  if(DEFINED ENV{VULKAN_SDK} AND NOT "$ENV{VULKAN_SDK}" STREQUAL "")
    list(APPEND _lib_cands
      "$ENV{VULKAN_SDK}/lib/libMoltenVK.dylib"
      "$ENV{VULKAN_SDK}/MoltenVK/dylib/macOS/libMoltenVK.dylib"
    )
  endif()

  if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    file(GLOB _home_vk_libs
      "$ENV{HOME}/VulkanSDK/*/macOS/lib/libMoltenVK.dylib"
      "$ENV{HOME}/VulkanSDK/*/macOS/MoltenVK/dylib/macOS/libMoltenVK.dylib"
    )
    if(_home_vk_libs)
      list(SORT _home_vk_libs COMPARE NATURAL ORDER DESCENDING)
      list(APPEND _lib_cands ${_home_vk_libs})
    endif()
  endif()

  if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
    list(APPEND _lib_cands
      "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib/libMoltenVK.dylib"
      "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/lib/libMoltenVK.dylib"
    )
  endif()

  list(REMOVE_DUPLICATES _lib_cands)

  if(NOT _explicit_icd STREQUAL "")
    message(FATAL_ERROR
      "StageMoltenVkAppBundle: GE_MOLTENVK_SOURCE_ICD needs GE_MOLTENVK_SOURCE_LIB: "
      "pass the library that this manifest describes")
  else()
    foreach(_cand_lib IN LISTS _lib_cands)
      if(EXISTS "${_cand_lib}")
        if(_first_existing_lib STREQUAL "")
          set(_first_existing_lib "${_cand_lib}")
        endif()
        _ge_find_sibling_icd("${_cand_lib}" _cand_icd)
        if(NOT _cand_icd STREQUAL "")
          set(_src_lib "${_cand_lib}")
          set(_src_icd "${_cand_icd}")
          break()
        endif()
      endif()
    endforeach()
  endif()
endif()

if(_verbose)
  message(STATUS "StageMoltenVkAppBundle: app=${_app_dir}")
  message(STATUS "StageMoltenVkAppBundle: exe=${GE_APP_EXE}")
  message(STATUS "StageMoltenVkAppBundle: icd_dir=${_icd_dir}")
  if(NOT _src_lib STREQUAL "")
    message(STATUS "StageMoltenVkAppBundle: using libMoltenVK from: ${_src_lib}")
  else()
    message(STATUS "StageMoltenVkAppBundle: libMoltenVK not found in candidates")
  endif()
  if(NOT _src_icd STREQUAL "")
    message(STATUS "StageMoltenVkAppBundle: using MoltenVK_icd.json from: ${_src_icd}")
  else()
    message(STATUS "StageMoltenVkAppBundle: MoltenVK_icd.json not found for staged library")
  endif()
endif()

if(_src_lib STREQUAL "")
  if(NOT _first_existing_lib STREQUAL "")
    if(_require)
      message(FATAL_ERROR
        "StageMoltenVkAppBundle: found libMoltenVK.dylib at '${_first_existing_lib}' "
        "but no matching MoltenVK_icd.json beside it. "
        "Reinstall MoltenVK or pass -DGE_MOLTENVK_SOURCE_LIB=<path/to/libMoltenVK.dylib> "
        "-DGE_MOLTENVK_SOURCE_ICD=<path/to/MoltenVK_icd.json>.")
    else()
      message(STATUS "StageMoltenVkAppBundle: skipping (no matching MoltenVK_icd.json for ${_first_existing_lib})")
      return()
    endif()
  endif()
  if(_require)
    message(FATAL_ERROR
      "StageMoltenVkAppBundle: libMoltenVK.dylib not found. "
      "Install the Vulkan SDK or Homebrew MoltenVK, or add MoltenVK via vcpkg, then rebuild.")
  else()
    message(STATUS "StageMoltenVkAppBundle: skipping (libMoltenVK.dylib not found)")
    return()
  endif()
endif()

if(_src_icd STREQUAL "")
  if(_require)
    message(FATAL_ERROR
      "StageMoltenVkAppBundle: found libMoltenVK.dylib at '${_src_lib}' "
      "but no matching MoltenVK_icd.json beside it. "
      "Pass -DGE_MOLTENVK_SOURCE_ICD=<path/to/MoltenVK_icd.json>.")
  else()
    message(STATUS "StageMoltenVkAppBundle: skipping (no matching MoltenVK_icd.json for ${_src_lib})")
    return()
  endif()
endif()

# Rewrite library_path relative to the manifest directory so the bundle is relocatable.
set(_desired_library_path "./libMoltenVK.dylib")
file(READ "${_src_icd}" _content)
if(NOT _content MATCHES "\"library_path\"[ \t]*:[ \t]*\"[^\"]*\"")
  message(FATAL_ERROR "StageMoltenVkAppBundle: source manifest '${_src_icd}' has no library_path entry")
endif()
string(REGEX REPLACE "\"library_path\"[ \t]*:[ \t]*\"[^\"]*\"" "\"library_path\": \"${_desired_library_path}\"" _content "${_content}")
string(REGEX REPLACE "[\r\n]+$" "" _content "${_content}")

file(MAKE_DIRECTORY "${_icd_dir}")
execute_process(
  COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_src_lib}" "${_dst_lib}"
  RESULT_VARIABLE _rc_copy
)
if(NOT _rc_copy EQUAL 0)
  message(FATAL_ERROR "StageMoltenVkAppBundle: failed copying '${_src_lib}' -> '${_dst_lib}' (rc=${_rc_copy})")
endif()

file(WRITE "${_dst_json}" "${_content}\n")
if(NOT EXISTS "${_dst_json}")
  message(FATAL_ERROR "StageMoltenVkAppBundle: expected MoltenVK_icd.json to exist but it was not created: ${_dst_json}")
endif()

message(STATUS "StageMoltenVkAppBundle: OK (${_app_dir})")
