# ge_run_custom_commands_side_by_side()
#
# Call it in a folder before the custom commands of that folder. A Visual Studio build then runs the commands of one
# project side by side, up to the limit of CustomBuildLimit.props. CMake before 3.27 cannot ask for that, and the
# other generators do it on their own.
#
# The limit goes only to the projects of the calling folder. The editor reads each Directory.Build.props above a script
# project and restores its packages when there is one, so none may lie at the root of the build folder.
function(ge_run_custom_commands_side_by_side)
    if(NOT CMAKE_GENERATOR MATCHES "Visual Studio" OR NOT POLICY CMP0147)
        return()
    endif()
    # CMake passes a policy that a function sets on to the caller.
    cmake_policy(SET CMP0147 NEW)
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/CustomBuildLimit.props"
        "${CMAKE_CURRENT_BINARY_DIR}/Directory.Build.props" COPYONLY)
endfunction()
