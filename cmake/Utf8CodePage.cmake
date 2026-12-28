# Utf8CodePage.cmake
#
# Makes UTF-8 the code page of each program on Windows, whatever the language of the system is. std::filesystem::path
# takes and gives its narrow text in the code page, and so do fopen, getenv and the A functions of Windows. In another
# code page path::string() throws for a name with a letter that the code page does not have.
#
# The linker joins the file with its own manifest, so a program has one manifest. Windows before 10 version 1903 passes
# over the setting.

include_guard(GLOBAL)
include(${CMAKE_CURRENT_LIST_DIR}/BuildsystemTargets.cmake)

set(GE_UTF8_CODE_PAGE_MANIFEST "${CMAKE_CURRENT_LIST_DIR}/Utf8CodePage.manifest")

function(ge_use_utf8_code_page target_name)
    target_sources(${target_name} PRIVATE "${GE_UTF8_CODE_PAGE_MANIFEST}")
    set_property(GLOBAL APPEND PROPERTY GE_UTF8_CODE_PAGE_PROGRAMS ${target_name})
endfunction()

# Every executable of the build but the tests, so no program has to ask. A test program keeps the code page of the
# system: the engine also runs inside programs that are not ours, such as dotnet, and a test of a name that the code
# page does not have fails only there. PlatformUtf8CodePageTests reads the list of the programs.
function(ge_use_utf8_code_page_in_each_program)
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    foreach(_target IN LISTS _targets)
        get_target_property(_type ${_target} TYPE)
        ge_is_test_executable(${_target} _is_test)
        if(_type STREQUAL "EXECUTABLE" AND NOT _is_test)
            ge_use_utf8_code_page(${_target})
        endif()
    endforeach()
    get_property(_programs GLOBAL PROPERTY GE_UTF8_CODE_PAGE_PROGRAMS)
    list(LENGTH _programs _count)
    message(STATUS "UTF-8 is the code page of ${_count} programs")
    if(BUILD_TESTING)
        list(TRANSFORM _programs REPLACE "(.+)" "$<TARGET_FILE:\\1>")
        list(JOIN _programs "\n" _files)
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/Tests/Utf8CodePagePrograms.txt" CONTENT "${_files}\n")
    endif()
endfunction()

cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL ge_use_utf8_code_page_in_each_program)
