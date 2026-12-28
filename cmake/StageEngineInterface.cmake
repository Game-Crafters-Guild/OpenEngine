# Gives the SDK the numbers of the headers that it holds. One step runs before the headers are staged, one after them.
#   cmake -DSTEP=<begin|end> -DINTERFACE_DIR=<build>/engine-interface -DSTAGED=<EngineInterface.h in the SDK>
#         -DWORK=<folder of this host> -P StageEngineInterface.cmake
#
# The headers are copied long after the build numbered them, so a header that was saved meanwhile goes into the SDK under
# a number of its own. The engine has the older number and refuses each module of this SDK until its next build.
foreach(_arg STEP INTERFACE_DIR STAGED WORK)
    if(NOT DEFINED ${_arg})
        message(FATAL_ERROR "StageEngineInterface.cmake: ${_arg} is required")
    endif()
endforeach()
set(_built "${INTERFACE_DIR}/EngineInterface.h")
set(_inputs "${INTERFACE_DIR}/build/inputs.cmake")
include("${_inputs}")

# True when a counted file was saved after the build began to number them.
set(_is_saved FALSE)
set(_files ${INTERFACE_FILES} ${SCANNER_FILES} "${SETTINGS_FILE}")
foreach(_root IN LISTS ENGINE_HEADER_ROOTS EDITOR_HEADER_ROOTS)
    file(GLOB_RECURSE _root_files LIST_DIRECTORIES false "${_root}/*")
    list(APPEND _files ${_root_files})
endforeach()
foreach(_file IN LISTS _files)
    if("${_file}" IS_NEWER_THAN "${INTERFACE_DIR}/build/started.stamp")
        set(_is_saved TRUE)
        break()
    endif()
endforeach()

set(_present "${WORK}/${STEP}.h")
file(MAKE_DIRECTORY "${WORK}")
if(_is_saved)
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DINPUTS=${_inputs}" "-DHEADER=${_present}"
        -P "${CMAKE_CURRENT_LIST_DIR}/WriteEngineInterface.cmake" COMMAND_ERROR_IS_FATAL ANY)
else()
    file(COPY_FILE "${_built}" "${_present}" ONLY_IF_DIFFERENT)
endif()
file(SHA256 "${_present}" _present_hash)

if(STEP STREQUAL "begin")
    set(_wanted_hash "${_present_hash}")
else()
    file(SHA256 "${WORK}/begin.h" _wanted_hash)
endif()
# A header that was saved between the two steps can be in the SDK or not, so the SDK gets no number.
if(NOT _present_hash STREQUAL _wanted_hash)
    file(REMOVE "${STAGED}")
    message(WARNING "A public header was saved while the SDK was staged. Build again before you compile game code.")
elseif(STEP STREQUAL "end")
    file(COPY_FILE "${_present}" "${STAGED}" ONLY_IF_DIFFERENT)
elseif(EXISTS "${STAGED}")
    file(SHA256 "${STAGED}" _staged_hash)
    if(NOT _staged_hash STREQUAL _present_hash)
        file(REMOVE "${STAGED}")
    endif()
endif()
