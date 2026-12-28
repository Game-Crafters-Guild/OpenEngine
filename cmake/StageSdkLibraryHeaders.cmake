# Stage the headers of the vcpkg libraries into the SDK. The staged folder follows the vcpkg
# tree: a changed header is copied again, and a header that the tree no longer has is removed.
# Args: -DSRC=<vcpkg include folder> -DDST=<folder in the SDK> -DMANIFEST_DIR=<folder in the build tree>
#       -DSTATUS_FILE=<status file of the vcpkg tree>
foreach(_required SRC DST MANIFEST_DIR STATUS_FILE)
    if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
        message(FATAL_ERROR "StageSdkLibraryHeaders: SRC, DST, MANIFEST_DIR and STATUS_FILE are required")
    endif()
endforeach()

# The status file names each installed package and its build. Most links of the host change no
# package, and a comparison of all library headers would cost each of them up to a second.
file(SHA256 "${STATUS_FILE}" _installed)
set(_staged "")
set(_staged_record "${MANIFEST_DIR}/library-headers.sha256")
if(EXISTS "${_staged_record}" AND IS_DIRECTORY "${DST}")
    file(READ "${_staged_record}" _staged)
endif()
if(_staged STREQUAL _installed)
    return()
endif()

set(STAGE_EXCLUSIVE ON)
include("${CMAKE_CURRENT_LIST_DIR}/PruneStagedMirrorOrphans.cmake")

# These folders have subfolders with a version as their name (GLES/1.0), and `codesign --deep`
# refuses an app bundle that holds one. No public engine header includes them.
foreach(_unsignable GLES GLSC spirv)
    file(REMOVE_RECURSE "${DST}/${_unsignable}")
endforeach()

# A header that could not be removed needs another staging, so the record waits for it.
if(NOT _retained)
    file(WRITE "${_staged_record}" "${_installed}")
endif()
