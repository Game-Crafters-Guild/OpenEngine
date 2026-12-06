# After each link: copies the image (GE_MODULE_IMAGE) and its debug data (GE_MODULE_DEBUG_DATA, MSVC)
# into <GE_ACTIVE_DIR>/<hash>/ and names the copy in <GE_ACTIVE_DIR>/<GE_MODULE_NAME>.stamp. The editor
# loads that copy, and no later link writes it.
foreach(_ge_input GE_MODULE_IMAGE GE_ACTIVE_DIR GE_MODULE_NAME)
    if("${${_ge_input}}" STREQUAL "")
        message(FATAL_ERROR "StampNativeModule.cmake needs -D${_ge_input}=<value>. Configure the module "
                            "project with -DGE_NATIVE_ACTIVE_DIR=<folder>, as the editor does.")
    endif()
endforeach()

# The folder and the image name carry the first 8 hex digits of the image's hash: identical bytes
# share one copy, and the export strips the suffix to ship the module under its plain name.
file(SHA256 "${GE_MODULE_IMAGE}" _ge_hash)
string(SUBSTRING "${_ge_hash}" 0 8 _ge_hash)
get_filename_component(_ge_stem "${GE_MODULE_IMAGE}" NAME_WLE)
get_filename_component(_ge_extension "${GE_MODULE_IMAGE}" LAST_EXT)
set(_ge_folder "${GE_ACTIVE_DIR}/${_ge_hash}")
set(_ge_copy "${_ge_folder}/${_ge_stem}_${_ge_hash}${_ge_extension}")

function(_ge_copy_file source destination)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E copy "${source}" "${destination}" RESULT_VARIABLE _ge_result)
    if(NOT _ge_result EQUAL 0)
        message(FATAL_ERROR "Cannot copy '${source}' to '${destination}'. Close the program that holds the file and build again.")
    endif()
endfunction()

# The image makes the copy complete: the debug data is copied first, and the image arrives by a rename.
# The image's bytes name its debug data (the linker writes a new identity into each link), so a
# folder whose image exists already holds the matching debug data.
if(NOT EXISTS "${_ge_copy}")
    file(MAKE_DIRECTORY "${_ge_folder}")
    if(DEFINED GE_MODULE_DEBUG_DATA AND EXISTS "${GE_MODULE_DEBUG_DATA}")
        get_filename_component(_ge_debug_name "${GE_MODULE_DEBUG_DATA}" NAME)
        _ge_copy_file("${GE_MODULE_DEBUG_DATA}" "${_ge_folder}/${_ge_debug_name}")
    endif()
    _ge_copy_file("${GE_MODULE_IMAGE}" "${_ge_copy}.partial")
    file(RENAME "${_ge_copy}.partial" "${_ge_copy}")
endif()

# The stamp arrives by a rename too, so a reader sees the old name or the new one, never a part.
file(WRITE "${GE_ACTIVE_DIR}/${GE_MODULE_NAME}.stamp.partial" "${_ge_copy}\n")
file(RENAME "${GE_ACTIVE_DIR}/${GE_MODULE_NAME}.stamp.partial" "${GE_ACTIVE_DIR}/${GE_MODULE_NAME}.stamp")
