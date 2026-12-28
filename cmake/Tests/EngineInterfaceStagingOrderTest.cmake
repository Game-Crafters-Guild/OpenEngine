# The SDK has the number of the engine only while its headers are complete: the build takes an old number away before it
# stages a header, and brings the new one with the last headers. Reads the Ninja graph.
#   -DNINJA=<ninja> -DBUILD_DIR=<build tree> -DTARGET=<the host that stages the SDK>
foreach(_arg NINJA BUILD_DIR TARGET)
    if(NOT DEFINED ${_arg})
        message(FATAL_ERROR "EngineInterfaceStagingOrderTest.cmake: ${_arg} is required")
    endif()
endforeach()
execute_process(COMMAND "${NINJA}" -C "${BUILD_DIR}" -t commands -s "${TARGET}"
    OUTPUT_VARIABLE _commands COMMAND_ERROR_IS_FATAL ANY)

string(REGEX MATCHALL "[^ /]+[.]cmake|-D(DST|STEP)=[^ ]+" _steps "${_commands}")
set(_order "")
set(_destination "")
foreach(_step IN LISTS _steps)
    if(_step MATCHES "^-D(DST|STEP)=(.*)$")
        get_filename_component(_destination "${CMAKE_MATCH_2}" NAME)
    elseif(_step MATCHES "^StageEngineInterface[.]cmake$|^StageSdk(Library)?Headers[.]cmake$")
        list(APPEND _order "${_destination}")
    endif()
endforeach()
if(NOT _order STREQUAL "begin;include;include-editor;vcpkg-include;generated-include;end")
    message(FATAL_ERROR "the build of ${TARGET} stages the SDK in the order '${_order}'")
endif()
message(STATUS "EngineInterfaceStagingOrderTest: passed")
