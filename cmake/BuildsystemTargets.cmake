# BuildsystemTargets.cmake
#
# ge_collect_buildsystem_targets(<directory> <out_var>)
#
# Every target defined in <directory> and its subdirectories, for configure-time passes over
# the whole tree. Call it from a function deferred to the end of the top-level directory
# (cmake_language(DEFER)), so every subdirectory has defined its targets.

include_guard(GLOBAL)

function(ge_collect_buildsystem_targets directory out_var)
    get_property(_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    get_property(_subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(_subdirectory IN LISTS _subdirectories)
        ge_collect_buildsystem_targets("${_subdirectory}" _nested)
        list(APPEND _targets ${_nested})
    endforeach()
    set(${out_var} ${_targets} PARENT_SCOPE)
endfunction()

# ge_is_test_executable(<target> <out_var>)
#
# TRUE for an executable that ge_set_output_tests marks or that links a GoogleTest target directly.
function(ge_is_test_executable target_name out_var)
    set(${out_var} FALSE PARENT_SCOPE)
    get_target_property(_type ${target_name} TYPE)
    if(NOT _type STREQUAL "EXECUTABLE")
        return()
    endif()
    get_target_property(_marked ${target_name} GE_TEST_EXECUTABLE)
    get_target_property(_libraries ${target_name} LINK_LIBRARIES)
    if(_marked OR "${_libraries}" MATCHES "(^|;)(GTest::|gtest|gmock)")
        set(${out_var} TRUE PARENT_SCOPE)
    endif()
endfunction()

# ge_compile_into_test_executables(<source> [FIRST])
#
# Compiles <source> alone, never in a unity batch, into every test executable, so a direct run and a ctest run behave
# the same. Defer the call to the end of the top-level directory, so every test target exists. FIRST puts <source>
# before the target's own sources: the Apple linker runs static initializers in the order of the objects.
function(ge_compile_into_test_executables source)
    cmake_parse_arguments(PARSE_ARGV 1 _arg "FIRST" "" "")
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    set(_count 0)
    foreach(_target IN LISTS _targets)
        ge_is_test_executable(${_target} _is_test)
        if(_is_test)
            if(_arg_FIRST)
                get_target_property(_sources ${_target} SOURCES)
                set_property(TARGET ${_target} PROPERTY SOURCES ${source} ${_sources})
            else()
                target_sources(${_target} PRIVATE ${source})
            endif()
            set_source_files_properties(${source} TARGET_DIRECTORY ${_target} PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
            math(EXPR _count "${_count} + 1")
        endif()
    endforeach()
    get_filename_component(_name "${source}" NAME)
    message(STATUS "${_name} compiled into ${_count} test executables")
endfunction()

# ge_links_googletest(<target> <out_var>)
#
# TRUE when GoogleTest is in the link closure of <target>: its own link libraries and, for each target among them,
# that target's link interface. Of the generator expressions, only $<LINK_ONLY:...> is followed.
function(ge_links_googletest target_name out_var)
    get_target_property(_pending ${target_name} LINK_LIBRARIES)
    if(NOT _pending)
        set(_pending "")
    endif()
    set(_seen "")
    while(NOT "${_pending}" STREQUAL "")
        list(POP_FRONT _pending _library)
        string(REGEX REPLACE "^\\$<LINK_ONLY:(.+)>$" "\\1" _library "${_library}")
        if(_library MATCHES "^(GTest::|gtest$|gtest_main$|gmock$|gmock_main$)")
            set(${out_var} TRUE PARENT_SCOPE)
            return()
        endif()
        if(NOT TARGET "${_library}" OR _library IN_LIST _seen)
            continue()
        endif()
        list(APPEND _seen "${_library}")
        get_target_property(_interface "${_library}" INTERFACE_LINK_LIBRARIES)
        if(_interface)
            list(APPEND _pending ${_interface})
        endif()
    endwhile()
    set(${out_var} FALSE PARENT_SCOPE)
endfunction()

# ge_write_googletest_programs(<source> <file>)
#
# Writes <file> at generation: "<target> 1" or "<target> 0" for each executable with GoogleTest in its link closure,
# 1 when <source> compiles into it. A test reads it to show each GoogleTest program holds <source>, by a rule other
# than ge_is_test_executable. Defer the call after the ge_compile_into_test_executables call for <source>.
function(ge_write_googletest_programs source file)
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    set(_lines "")
    foreach(_target IN LISTS _targets)
        get_target_property(_type ${_target} TYPE)
        if(NOT _type STREQUAL "EXECUTABLE")
            continue()
        endif()
        ge_links_googletest(${_target} _links)
        if(NOT _links)
            continue()
        endif()
        get_target_property(_sources ${_target} SOURCES)
        set(_compiled 0)
        if(source IN_LIST _sources)
            set(_compiled 1)
        endif()
        string(APPEND _lines "${_target} ${_compiled}\n")
    endforeach()
    file(GENERATE OUTPUT "${file}" CONTENT "${_lines}")
endfunction()

# ge_stage_compile_server_host_for_test_executables()
#
# Every test executable in the Tests output folder that links Engine can start an engine with scripts, and the
# compile client starts only the host beside the executable. Each one depends on StageTestCompileServerHost, so a
# reused build folder never starts a host older than its client. Defer the call to the end of the top-level directory.
function(ge_stage_compile_server_host_for_test_executables)
    if(NOT TARGET StageTestCompileServerHost)
        return()
    endif()
    ge_collect_buildsystem_targets("${CMAKE_SOURCE_DIR}" _targets)
    set(_count 0)
    foreach(_target IN LISTS _targets)
        get_target_property(_marked ${_target} GE_TEST_EXECUTABLE)
        if(NOT _marked)
            continue()
        endif()
        get_target_property(_libraries ${_target} LINK_LIBRARIES)
        if("${_libraries}" MATCHES "(^|;)Engine(;|$)")
            add_dependencies(${_target} StageTestCompileServerHost)
            math(EXPR _count "${_count} + 1")
        endif()
    endforeach()
    message(STATUS "StageTestCompileServerHost: ${_count} test executables depend on it")
endfunction()
