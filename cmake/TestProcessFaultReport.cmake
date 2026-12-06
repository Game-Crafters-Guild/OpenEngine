# TestProcessFaultReport.cmake
#
# On Windows, compiles Tests/TestProcessFaultReport_Win32.cpp into every test executable (ge_is_test_executable): a
# fault that no handler takes writes its stack to stderr and a dump. The source needs Logger (the DbgHelp session, the
# walk and the dump writer) and compiles empty in a test executable whose link closure lacks it: Logger and Engine
# carry the GE_LOGGER_LINKED link-interface property (COMPATIBLE_INTERFACE_BOOL), which $<TARGET_PROPERTY:...>
# evaluates over the compiling target's dependencies. The definition is on this source alone, so the other sources of
# a test executable do not compile again.

include(${CMAKE_CURRENT_LIST_DIR}/BuildsystemTargets.cmake)

set(GE_TEST_PROCESS_FAULT_REPORT_SOURCE "${CMAKE_SOURCE_DIR}/Tests/TestProcessFaultReport_Win32.cpp")

function(ge_add_fault_report_to_test_executables)
    ge_compile_into_test_executables("${GE_TEST_PROCESS_FAULT_REPORT_SOURCE}")
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    foreach(_target IN LISTS _targets)
        ge_is_test_executable(${_target} _is_test)
        if(_is_test)
            # Types: PathUtils.h, header only.
            set_source_files_properties(${GE_TEST_PROCESS_FAULT_REPORT_SOURCE} TARGET_DIRECTORY ${_target} PROPERTIES
                COMPILE_DEFINITIONS "$<$<BOOL:$<TARGET_PROPERTY:GE_LOGGER_LINKED>>:GE_LOGGER_LINKED>"
                INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include")
        endif()
    endforeach()
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL ge_add_fault_report_to_test_executables)
