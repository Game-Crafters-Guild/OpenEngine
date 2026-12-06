# Contract test for cmake/StageMoltenVkAppBundle.cmake, run by ctest on macOS as
#   cmake -DSCRIPT=<staging script> -DWORK=<scratch dir> -P <this file>
# Pairs the staged library with its own manifest across Homebrew, SDK and override layouts.
if(NOT DEFINED SCRIPT OR NOT DEFINED WORK)
    message(FATAL_ERROR "StageMoltenVkAppBundleTest.cmake: SCRIPT and WORK are required")
endif()

file(REMOVE_RECURSE "${WORK}")

# make_bundle(<bundle_dir> <out_exe>): minimal .app bundle executable stub.
function(make_bundle bundle_dir out_exe)
    set(_exe "${bundle_dir}/Contents/MacOS/App")
    file(MAKE_DIRECTORY "${bundle_dir}/Contents/MacOS")
    file(WRITE "${_exe}" "stub\n")
    set(${out_exe} "${_exe}" PARENT_SCOPE)
endfunction()

# assert_staged_manifest(<bundle_dir> <expected_api_version>): validates staged json fields.
function(assert_staged_manifest bundle_dir expected_api_version)
    set(_icd_json "${bundle_dir}/Contents/Resources/vulkan/icd.d/MoltenVK_icd.json")
    set(_icd_lib "${bundle_dir}/Contents/Resources/vulkan/icd.d/libMoltenVK.dylib")
    if(NOT EXISTS "${_icd_json}")
        message(FATAL_ERROR "expected staged manifest at ${_icd_json}")
    endif()
    if(NOT EXISTS "${_icd_lib}")
        message(FATAL_ERROR "expected staged dylib at ${_icd_lib}")
    endif()
    file(READ "${_icd_json}" _content)
    if(NOT _content MATCHES "\"library_path\"[ \t]*:[ \t]*\"\\./libMoltenVK\\.dylib\"")
        message(FATAL_ERROR "staged manifest does not set library_path to ./libMoltenVK.dylib:\n${_content}")
    endif()
    string(REGEX MATCH "\"api_version\"[ \t]*:[ \t]*\"([^\"]+)\"" _match "${_content}")
    set(_actual_api "${CMAKE_MATCH_1}")
    if(NOT _actual_api STREQUAL "${expected_api_version}")
        message(FATAL_ERROR "staged api_version is '${_actual_api}', expected '${expected_api_version}':\n${_content}")
    endif()
endfunction()

# Conflicting older SDK in VULKAN_SDK to catch cross-prefix manifest pairing.
set(_older_sdk "${WORK}/older_sdk")
file(WRITE "${_older_sdk}/lib/libMoltenVK.dylib" "older-sdk-dylib")
file(WRITE "${_older_sdk}/share/vulkan/icd.d/MoltenVK_icd.json"
"{
    \"file_format_version\": \"1.0.0\",
    \"ICD\": {
        \"library_path\": \"../../../lib/libMoltenVK.dylib\",
        \"api_version\": \"1.2.0\",
        \"is_portability_driver\": true
    }
}
")

# Case 1: Homebrew Cellar symlinks under <prefix>/etc/vulkan/icd.d/ with no VULKAN_SDK.
set(_hb "${WORK}/homebrew")
set(_hb_cellar "${_hb}/Cellar/molten-vk/1.4.2")
file(WRITE "${_hb_cellar}/lib/libMoltenVK.dylib" "homebrew-1.4.2-dylib")
file(WRITE "${_hb_cellar}/etc/vulkan/icd.d/MoltenVK_icd.json"
"{
    \"file_format_version\" : \"1.0.0\",
    \"ICD\": {
        \"library_path\": \"../../../lib/libMoltenVK.dylib\",
        \"api_version\" : \"1.4.0\",
        \"is_portability_driver\" : true
    }
}
")
file(MAKE_DIRECTORY "${_hb}/lib" "${_hb}/etc/vulkan/icd.d")
file(CREATE_LINK "../Cellar/molten-vk/1.4.2/lib/libMoltenVK.dylib" "${_hb}/lib/libMoltenVK.dylib" SYMBOLIC)
file(CREATE_LINK "../../../Cellar/molten-vk/1.4.2/etc/vulkan/icd.d/MoltenVK_icd.json"
     "${_hb}/etc/vulkan/icd.d/MoltenVK_icd.json" SYMBOLIC)

set(_hb_bundle "${WORK}/Homebrew.app")
make_bundle("${_hb_bundle}" _hb_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env --unset=VULKAN_SDK
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_hb_exe}
            -DGE_MOLTENVK_SOURCE_LIB=${_hb}/lib/libMoltenVK.dylib
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "Homebrew layout staging failed (rc=${_rc}):\n${_out}\n${_err}")
endif()
assert_staged_manifest("${_hb_bundle}" "1.4.0")
file(READ "${_hb_bundle}/Contents/Resources/vulkan/icd.d/libMoltenVK.dylib" _staged_hb_lib)
if(NOT _staged_hb_lib STREQUAL "homebrew-1.4.2-dylib")
    message(FATAL_ERROR "staged Homebrew dylib content mismatch: '${_staged_hb_lib}'")
endif()

# Detect whether the host has a Homebrew MoltenVK pair (first in StageMoltenVkAppBundle's search list).
set(_host_hb_icd "")
set(_host_hb_api "")
if(EXISTS "/opt/homebrew/lib/libMoltenVK.dylib" AND EXISTS "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json")
    set(_host_hb_icd "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json")
elseif(EXISTS "/usr/local/lib/libMoltenVK.dylib" AND EXISTS "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json")
    set(_host_hb_icd "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json")
endif()
if(NOT _host_hb_icd STREQUAL "")
    file(READ "${_host_hb_icd}" _host_hb_content)
    string(REGEX MATCH "\"api_version\"[ \t]*:[ \t]*\"([^\"]+)\"" _host_match "${_host_hb_content}")
    set(_host_hb_api "${CMAKE_MATCH_1}")
    if(_host_hb_api STREQUAL "" OR _host_hb_api STREQUAL "1.0.0")
        message(FATAL_ERROR "unexpected Homebrew api_version '${_host_hb_api}' in ${_host_hb_icd}")
    endif()
endif()

# Case 1b: Default search loop (no GE_MOLTENVK_SOURCE_LIB) with an orphan VULKAN_SDK library
# (no manifest) and a matched HOME/VulkanSDK pair picks Homebrew when installed on the host,
# or skips the orphan VULKAN_SDK library and stages the matched HOME/VulkanSDK pair otherwise.
set(_orphan_sdk "${WORK}/orphan_sdk")
file(WRITE "${_orphan_sdk}/lib/libMoltenVK.dylib" "orphan-sdk-dylib")
set(_fake_home "${WORK}/fake_home")
set(_home_sdk "${_fake_home}/VulkanSDK/1.4.304.0/macOS")
file(WRITE "${_home_sdk}/lib/libMoltenVK.dylib" "home-sdk-1.4.3-dylib")
file(WRITE "${_home_sdk}/share/vulkan/icd.d/MoltenVK_icd.json"
"{
    \"file_format_version\": \"1.0.0\",
    \"ICD\": {
        \"library_path\": \"../../../lib/libMoltenVK.dylib\",
        \"api_version\": \"1.4.3\",
        \"is_portability_driver\": true
    }
}
")
set(_search_bundle "${WORK}/SearchLoop.app")
make_bundle("${_search_bundle}" _search_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "VULKAN_SDK=${_orphan_sdk}" "HOME=${_fake_home}"
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_search_exe}
            -DGE_REQUIRE_MOLTENVK=ON
            -DGE_MOLTENVK_VERBOSE=OFF
            -DGE_MOLTENVK_SOURCE_LIB=
            -DGE_MOLTENVK_SOURCE_ICD=
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "search-loop staging with orphan VULKAN_SDK and matched HOME/VulkanSDK failed (rc=${_rc}):\n${_out}\n${_err}")
endif()
if(NOT _host_hb_icd STREQUAL "")
    assert_staged_manifest("${_search_bundle}" "${_host_hb_api}")
else()
    assert_staged_manifest("${_search_bundle}" "1.4.3")
    file(READ "${_search_bundle}/Contents/Resources/vulkan/icd.d/libMoltenVK.dylib" _staged_search_lib)
    if(NOT _staged_search_lib STREQUAL "home-sdk-1.4.3-dylib")
        message(FATAL_ERROR "search-loop staged unexpected dylib: '${_staged_search_lib}'")
    endif()
endif()

# Case 2: Vulkan SDK / vcpkg layout under <prefix>/share/vulkan/icd.d/.
set(_sdk_share "${WORK}/sdk_share")
file(WRITE "${_sdk_share}/lib/libMoltenVK.dylib" "sdk-1.3.0-dylib")
file(WRITE "${_sdk_share}/share/vulkan/icd.d/MoltenVK_icd.json"
"{
    \"file_format_version\": \"1.0.0\",
    \"ICD\": {
        \"library_path\": \"../../../lib/libMoltenVK.dylib\",
        \"api_version\": \"1.3.0\",
        \"is_portability_driver\": true
    }
}
")
set(_share_bundle "${WORK}/SdkShare.app")
make_bundle("${_share_bundle}" _share_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "VULKAN_SDK=${_older_sdk}"
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_share_exe}
            -DGE_MOLTENVK_SOURCE_LIB=${_sdk_share}/lib/libMoltenVK.dylib
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "SDK share layout staging failed (rc=${_rc}):\n${_out}\n${_err}")
endif()
assert_staged_manifest("${_share_bundle}" "1.3.0")

# Case 3: Nested Vulkan SDK MoltenVK/dylib/macOS + MoltenVK/icd layout.
set(_sdk_nested "${WORK}/sdk_nested")
file(WRITE "${_sdk_nested}/MoltenVK/dylib/macOS/libMoltenVK.dylib" "sdk-nested-dylib")
file(WRITE "${_sdk_nested}/MoltenVK/icd/MoltenVK_icd.json"
"{
    \"file_format_version\": \"1.0.0\",
    \"ICD\": {
        \"library_path\": \"../dylib/macOS/libMoltenVK.dylib\",
        \"api_version\": \"1.3.290\",
        \"is_portability_driver\": true
    }
}
")
set(_nested_bundle "${WORK}/SdkNested.app")
make_bundle("${_nested_bundle}" _nested_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "VULKAN_SDK=${_older_sdk}"
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_nested_exe}
            -DGE_MOLTENVK_SOURCE_LIB=${_sdk_nested}/MoltenVK/dylib/macOS/libMoltenVK.dylib
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "SDK nested layout staging failed (rc=${_rc}):\n${_out}\n${_err}")
endif()
assert_staged_manifest("${_nested_bundle}" "1.3.290")

# Case 4: Explicit GE_MOLTENVK_SOURCE_ICD override wins over sibling manifest.
set(_override_icd "${WORK}/override/MoltenVK_icd.json")
file(WRITE "${_override_icd}"
"{
    \"file_format_version\": \"1.0.0\",
    \"ICD\": {
        \"library_path\": \"./libMoltenVK.dylib\",
        \"api_version\": \"1.4.1\",
        \"is_portability_driver\": true
    }
}
")
set(_override_bundle "${WORK}/Override.app")
make_bundle("${_override_bundle}" _override_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "VULKAN_SDK=${_older_sdk}"
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_override_exe}
            -DGE_MOLTENVK_SOURCE_LIB=${_hb}/lib/libMoltenVK.dylib
            -DGE_MOLTENVK_SOURCE_ICD=${_override_icd}
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "Explicit ICD override staging failed (rc=${_rc}):\n${_out}\n${_err}")
endif()
assert_staged_manifest("${_override_bundle}" "1.4.1")

# Case 5: a library with no matching manifest stops the staging and writes no manifest.
set(_orphan "${WORK}/orphan")
file(WRITE "${_orphan}/lib/libMoltenVK.dylib" "orphan-dylib")
set(_orphan_bundle "${WORK}/Orphan.app")
make_bundle("${_orphan_bundle}" _orphan_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "VULKAN_SDK=${_older_sdk}"
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_orphan_exe}
            -DGE_MOLTENVK_SOURCE_LIB=${_orphan}/lib/libMoltenVK.dylib
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(_rc EQUAL 0)
    message(FATAL_ERROR "staging an orphan dylib without a manifest succeeded; expected failure")
endif()
if(NOT _err MATCHES "MoltenVK_icd\\.json" OR NOT _err MATCHES "GE_MOLTENVK_SOURCE_ICD")
    message(FATAL_ERROR "orphan dylib refusal does not name the missing manifest and override:\n${_err}")
endif()
if(EXISTS "${_orphan_bundle}/Contents/Resources/vulkan/icd.d/MoltenVK_icd.json")
    message(FATAL_ERROR "orphan dylib failure still wrote MoltenVK_icd.json")
endif()

# Case 5b: GE_MOLTENVK_SOURCE_ICD without GE_MOLTENVK_SOURCE_LIB stops the staging and writes no manifest.
set(_icd_only_bundle "${WORK}/IcdOnly.app")
make_bundle("${_icd_only_bundle}" _icd_only_exe)
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "VULKAN_SDK=${_older_sdk}"
            ${CMAKE_COMMAND}
            -DGE_APP_EXE=${_icd_only_exe}
            -DGE_MOLTENVK_SOURCE_LIB=
            -DGE_MOLTENVK_SOURCE_ICD=${_override_icd}
            -P ${SCRIPT}
    RESULT_VARIABLE _rc
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err)
if(_rc EQUAL 0)
    message(FATAL_ERROR "staging with GE_MOLTENVK_SOURCE_ICD alone succeeded; expected failure")
endif()
if(NOT _err MATCHES "GE_MOLTENVK_SOURCE_ICD" OR NOT _err MATCHES "GE_MOLTENVK_SOURCE_LIB")
    message(FATAL_ERROR "ICD-only refusal does not name both override variables:\n${_err}")
endif()
if(EXISTS "${_icd_only_bundle}/Contents/Resources/vulkan/icd.d/MoltenVK_icd.json")
    message(FATAL_ERROR "ICD-only failure still wrote MoltenVK_icd.json")
endif()

# Case 6: Default auto-discovery on hosts with Homebrew MoltenVK matches Homebrew's api_version.
if(NOT _host_hb_icd STREQUAL "")
    set(_auto_bundle "${WORK}/HostAuto.app")
    make_bundle("${_auto_bundle}" _auto_exe)
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env --unset=VULKAN_SDK
                ${CMAKE_COMMAND}
                -DGE_APP_EXE=${_auto_exe}
                -DGE_REQUIRE_MOLTENVK=ON
                -DGE_MOLTENVK_VERBOSE=OFF
                -DGE_MOLTENVK_SOURCE_LIB=
                -DGE_MOLTENVK_SOURCE_ICD=
                -P ${SCRIPT}
        RESULT_VARIABLE _rc
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err)
    if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "default Homebrew auto-discovery failed (rc=${_rc}):\n${_out}\n${_err}")
    endif()
    assert_staged_manifest("${_auto_bundle}" "${_host_hb_api}")
else()
    message(STATUS "StageMoltenVkAppBundleTest: Case 6 skipped (host has no Homebrew MoltenVK pair)")
endif()

message(STATUS "StageMoltenVkAppBundleTest: passed")
