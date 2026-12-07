# TestWarnings.cmake
#
# GCC's -Wdangling-else is off in every test executable (ge_is_test_executable, BuildsystemTargets.cmake). A gtest
# assertion expands to an if with an else, so GCC 16 warns on each `if (c) EXPECT_EQ(a, b);` without braces, although
# gtest's else blocker makes the code unambiguous. Production code keeps the warning.

include(${CMAKE_CURRENT_LIST_DIR}/BuildsystemTargets.cmake)

function(ge_add_warning_options_to_test_executables)
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    foreach(_target IN LISTS _targets)
        ge_is_test_executable(${_target} _is_test)
        if(_is_test)
            target_compile_options(${_target} PRIVATE $<$<COMPILE_LANG_AND_ID:CXX,GNU>:-Wno-dangling-else>)
        endif()
    endforeach()
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL ge_add_warning_options_to_test_executables)
