# Filter contract test for cmake/GenerateEngineExportsDef.cmake, run by ctest as
#   cmake -DSCRIPT=<generator script> -DFIXTURE=<fixture source> -DCOMPILER=<MSVC compiler>
#         -DWORK=<scratch dir> -P <this file>
# The fixture defines one symbol for each filter rule that a C++ name can reach.
# The test compiles it into one object, generates exports.def from that object and
# compares the exports with the exact set that Engine.dll must export. A rule that drops too much removes an
# engine export; a rule that drops too little keeps a symbol the link refuses.
if(NOT DEFINED SCRIPT OR NOT DEFINED FIXTURE OR NOT DEFINED COMPILER OR NOT DEFINED WORK)
    message(FATAL_ERROR "GenerateEngineExportsDefFilterTest.cmake: SCRIPT, FIXTURE, COMPILER and WORK are required")
endif()

set(_objects "${WORK}/objects")
set(_module_objects "${WORK}/module-objects.txt")
set(_def "${WORK}/exports.def")

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${_objects}")
file(WRITE "${_module_objects}" "")

execute_process(
    COMMAND "${COMPILER}" -nologo -c -Od "-Fo${_objects}/Fixture.obj" "${FIXTURE}"
    WORKING_DIRECTORY "${WORK}"
    OUTPUT_VARIABLE _compile_out
    ERROR_VARIABLE _compile_err
    RESULT_VARIABLE _compile_result)
if(NOT _compile_result EQUAL 0)
    message(FATAL_ERROR "the fixture did not compile (${_compile_result}):\n${_compile_out}${_compile_err}")
endif()

execute_process(
    COMMAND ${CMAKE_COMMAND}
            -DENGINE_OBJ_DIR=${_objects}
            -DMODULE_OBJECTS_FILE=${_module_objects}
            -DOUTPUT_DEF=${_def}
            -P ${SCRIPT}
    OUTPUT_VARIABLE _out
    ERROR_VARIABLE _err
    COMMAND_ERROR_IS_FATAL ANY)

file(STRINGS "${_def}" _lines)
set(_exports "")
foreach(_line IN LISTS _lines)
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "" OR _line STREQUAL "EXPORTS")
        continue()
    endif()
    list(APPEND _exports "${_line}")
endforeach()
list(SORT _exports)

set(_expected
    "?CallInlineLambda@GE@@YAHXZ"
    "?CallLambda@GE@@YAHXZ"
    "?KeptExport@GE@@YAHXZ"
    "?snprintf@GE@@YAHXZ")
if(NOT _exports STREQUAL _expected)
    list(JOIN _exports "\n" _exports_text)
    list(JOIN _expected "\n" _expected_text)
    message(FATAL_ERROR "exports.def does not hold exactly the engine exports.\nExpected:\n${_expected_text}\nGot:\n${_exports_text}\nGenerator output:\n${_out}${_err}")
endif()

file(REMOVE_RECURSE "${WORK}")
