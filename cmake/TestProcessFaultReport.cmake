# TestProcessFaultReport.cmake
#
# On Windows, compiles the fault report into every test executable (ge_is_test_executable) and its test record's
# listener into those that link GoogleTest. Both compile empty without Logger: GE_LOGGER_LINKED (COMPATIBLE_INTERFACE_BOOL
# of Logger and Engine) is defined on these sources alone, so no other source of a test executable compiles again.
# Every test executable gets the dump writer that its fault report starts, beside it.

include(${CMAKE_CURRENT_LIST_DIR}/BuildsystemTargets.cmake)

set(GE_TEST_PROCESS_FAULT_REPORT_SOURCE "${CMAKE_SOURCE_DIR}/Tests/TestProcessFaultReport_Win32.cpp")
set(GE_TEST_PROCESS_CURRENT_TEST_SOURCE "${CMAKE_SOURCE_DIR}/Tests/TestProcessCurrentTestListener_Win32.cpp")
set(GE_TEST_PROCESS_FAULT_DUMP_WRITER_SOURCE "${CMAKE_SOURCE_DIR}/Tests/TestProcessFaultDumpWriter_Win32.cpp")

# The dump writer (TestProcessFaultDumpWriter_Win32.cpp), in the folder of the test executables. It is no test
# executable, so it gets no fault report of its own.
function(ge_add_fault_dump_writer)
    add_executable(TestProcessFaultDumpWriter ${GE_TEST_PROCESS_FAULT_DUMP_WRITER_SOURCE})
    target_link_libraries(TestProcessFaultDumpWriter PRIVATE Logger)
    target_include_directories(TestProcessFaultDumpWriter PRIVATE "${CMAKE_SOURCE_DIR}/Tests")
    ge_set_target_runtime_output_dir(TestProcessFaultDumpWriter "Tests")
endfunction()

# Builds the dump writer with `target`, and copies it beside `target` when `target` is not in the writer's folder.
function(ge_give_fault_dump_writer target)
    add_dependencies(${target} TestProcessFaultDumpWriter)
    get_target_property(_layout ${target} GE_RUNTIME_LAYOUT_DIR)
    if(NOT _layout STREQUAL "Tests")
        # A step target: a build step of `target` itself must be added in the folder that defines `target`.
        add_custom_target(${target}FaultDumpWriter
            COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:${target}>"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:TestProcessFaultDumpWriter>"
                    "$<TARGET_FILE_DIR:${target}>"
            VERBATIM)
        add_dependencies(${target}FaultDumpWriter TestProcessFaultDumpWriter)
        add_dependencies(${target} ${target}FaultDumpWriter)
    endif()
endfunction()

function(ge_add_fault_report_to_test_executables)
    ge_compile_into_test_executables("${GE_TEST_PROCESS_FAULT_REPORT_SOURCE}")
    ge_add_fault_dump_writer()
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    set(_listeners 0)
    foreach(_target IN LISTS _targets)
        ge_is_test_executable(${_target} _is_test)
        if(NOT _is_test)
            continue()
        endif()
        ge_give_fault_dump_writer(${_target})
        set(_sources ${GE_TEST_PROCESS_FAULT_REPORT_SOURCE})
        ge_links_googletest(${_target} _links_googletest)
        if(_links_googletest)
            target_sources(${_target} PRIVATE ${GE_TEST_PROCESS_CURRENT_TEST_SOURCE})
            list(APPEND _sources ${GE_TEST_PROCESS_CURRENT_TEST_SOURCE})
            math(EXPR _listeners "${_listeners} + 1")
        endif()
        # Types: PathUtils.h, header only.
        set_source_files_properties(${_sources} TARGET_DIRECTORY ${_target} PROPERTIES
            COMPILE_DEFINITIONS "$<$<BOOL:$<TARGET_PROPERTY:GE_LOGGER_LINKED>>:GE_LOGGER_LINKED>"
            INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include"
            SKIP_UNITY_BUILD_INCLUSION ON)
    endforeach()
    message(STATUS "TestProcessCurrentTestListener_Win32.cpp compiled into ${_listeners} test executables")
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL ge_add_fault_report_to_test_executables)
