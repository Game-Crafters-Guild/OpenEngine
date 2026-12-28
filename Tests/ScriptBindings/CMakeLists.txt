set(testProject "${CMAKE_SOURCE_DIR}/Managed/BindingTests/BindingTests.csproj")
# MSBuild writes to the output folder that BindingTests.csproj sets. An --output path also goes to the
# referenced projects, and then the other builds of those projects compile them again.
set(buildOutput "${CMAKE_SOURCE_DIR}/Managed/BindingTests/bin/Tests/${GE_MANAGED_TEST_CFG}/net10.0")
# The tests run from the scene's folder in the build tree, beside the native libraries that they load.
set(testOutput "$<TARGET_FILE_DIR:BindingTestScene>")
file(REAL_PATH "${DOTNET_EXECUTABLE}" dotnetExecutable)
get_filename_component(dotnetDir "${dotnetExecutable}" DIRECTORY)

# The physics scene that the tests step and the schedule that ticks their C# systems, on the same Engine. The
# tests load it through DllImport("BindingTestScene"), so it keeps the shared-library suffix on every platform.
add_library(BindingTestScene MODULE BindingTestScene.cpp BindingTestScripts.cpp BindingTestTerrain.cpp)
target_link_libraries(BindingTestScene PRIVATE Engine)
target_include_directories(BindingTestScene PRIVATE ${CMAKE_SOURCE_DIR}/Tests/Audio)
set_target_properties(BindingTestScene PROPERTIES
    FOLDER "Tests"
    SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}")
ge_set_target_runtime_output_dir(BindingTestScene "Tests/ManagedBindings")
ge_stage_runtime_dependencies(BindingTestScene)

# VS developer shells export Platform and TargetName, and MSBuild reads them as properties.
# On Windows the scene's runtime staging copies nethost.dll and hostfxr.dll here. Engine loads
# nethost.dll from this folder when it starts the CLR. The test host must not find hostfxr.dll here.
add_custom_target(BuildManagedBindingTests ALL
    COMMAND ${CMAKE_COMMAND} -E env --unset=TargetName --unset=Platform
        "${DOTNET_EXECUTABLE}" build "${testProject}" -c "${GE_MANAGED_TEST_CFG}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different "${buildOutput}" "${testOutput}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:GameEngine.Native> "${testOutput}"
    COMMAND ${CMAKE_COMMAND} -E rm -f "${testOutput}/hostfxr.dll"
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Building the managed binding tests and staging them beside the engine's native libraries"
    VERBATIM)
add_dependencies(BuildManagedBindingTests GameEngine.Native BindingTestScene)

# ProjectReferences share these outputs with application builds. Finish their
# CMake producers before the test project's MSBuild graph visits them again.
add_dependencies(BuildManagedBindingTests ScriptingBindingsAssembly ScriptingAbiAssembly ScriptingRuntimeAssembly
    EntitySystemGeneratorAssembly)

# The interop test build compiles the same projects, and two MSBuild runs at the same
# time race on their obj/ outputs (CS2012).
add_dependencies(BuildManagedBindingTests BuildManagedInteropTests)

add_test(NAME ManagedBindingTests
    COMMAND "${DOTNET_EXECUTABLE}" test "${testProject}" -c "${GE_MANAGED_TEST_CFG}" --output "${testOutput}" --no-build
        --logger "trx;LogFileName=ManagedBindingTests.trx"
        --results-directory "${CMAKE_BINARY_DIR}/TestResults/$<CONFIG>/ManagedBindings")
set_tests_properties(ManagedBindingTests PROPERTIES
    TIMEOUT 120
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    ENVIRONMENT "DOTNET_ROLL_FORWARD=LatestPatch;DOTNET_ROOT=${dotnetDir};GE_NATIVE_DIR=${testOutput}"
    ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${dotnetDir};PATH=path_list_prepend:${testOutput}")
