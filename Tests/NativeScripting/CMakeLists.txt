# Cross-DLL registration smoke test — native-scripting (Phase 2) prerequisite.
#
# Proves the engine's component reflection registries (ComponentFieldRegistry,
# ComponentFactory) are a single process-wide instance shared across the host
# EXE, Engine.dll, and a separately-linked user DLL. This is the documented #1
# risk for the native C++ scripting DLL loader: if the function-local-static
# registries were cloned per linking unit, a user DLL's registrations would be
# invisible to the engine. See CrossDllRegistrationSmokeTest.cpp.

find_package(GTest REQUIRED)

add_executable(NativePostSimulationTests NativePostSimulationTests.cpp)
target_link_libraries(NativePostSimulationTests PRIVATE Engine Mathematics Types GTest::gtest GTest::gtest_main)
target_include_directories(NativePostSimulationTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include
    ${CMAKE_SOURCE_DIR}/Engine/Tests  # TestUserSystem.h
    ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include)
ge_set_output_tests(NativePostSimulationTests)
ge_stage_runtime_dependencies(NativePostSimulationTests)
add_test(NAME NativePostSimulationTests COMMAND $<TARGET_FILE:NativePostSimulationTests>)

add_executable(UserSystemOrderTests UserSystemOrderTests.cpp UserSystemCpuProfileTests.cpp UserSystemSetTests.cpp)
target_link_libraries(UserSystemOrderTests PRIVATE Engine Mathematics Types GTest::gtest GTest::gtest_main)
target_include_directories(UserSystemOrderTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include
    ${CMAKE_SOURCE_DIR}/Engine/Tests  # EngineLogCapture.h, TestUserSystem.h
    ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/Source)  # UserSystem/UserSystemTypes.h
ge_set_output_tests(UserSystemOrderTests)
ge_stage_runtime_dependencies(UserSystemOrderTests)
add_test(NAME UserSystemOrderTests COMMAND $<TARGET_FILE:UserSystemOrderTests>)

# The registration of right systems, which this build's scanner generates as in a user module: compiling it proves that no
# check refuses them. Nothing links it, so a system can declare a hook without a body.
if(TARGET ComponentScanner)
    set(_ge_right_systems
        ${CMAKE_SOURCE_DIR}/Tools/ComponentScanner/Tests/Fixtures/ValidModules/SystemForms
        ${CMAKE_SOURCE_DIR}/Tools/ComponentScanner/Tests/Fixtures/ValidModules/OwnBases
        ${CMAKE_SOURCE_DIR}/Engine/Tests/Fixtures/FixedStepSample/Assets/Scripts)
    list(TRANSFORM _ge_right_systems APPEND "/*.h" OUTPUT_VARIABLE _ge_right_system_globs)
    file(GLOB _ge_right_system_headers CONFIGURE_DEPENDS ${_ge_right_system_globs})
    ge_track_file_list(_ge_right_system_headers right-system-headers)
    list(TRANSFORM _ge_right_systems PREPEND "--in;" OUTPUT_VARIABLE _ge_right_system_roots)
    set(_ge_right_system_registration "${CMAKE_CURRENT_BINARY_DIR}/UserSystemForms/UserSystemRegistration.gen.cpp")
    add_custom_command(
        OUTPUT "${_ge_right_system_registration}"
        COMMAND ComponentScanner ${_ge_right_system_roots} --out "${_ge_right_system_registration}" --detect-system-base SystemBase
        DEPENDS ${_ge_right_system_headers} ComponentScanner
        COMMENT "Generating the registration of the right systems"
        VERBATIM)
    add_library(UserSystemForms OBJECT "${_ge_right_system_registration}")
    target_link_libraries(UserSystemForms PRIVATE Engine Mathematics Types)
    target_include_directories(UserSystemForms PRIVATE
        ${CMAKE_SOURCE_DIR}/Engine/Include
        ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include
        ${_ge_right_systems})
    if(MSVC)
        target_compile_options(UserSystemForms PRIVATE /wd4100) # the samples name parameters that they do not use
    endif()
    add_dependencies(UserSystemOrderTests UserSystemForms)
endif()

# ---------------------------------------------------------------------------
# Probe DLL — stand-in for a Phase-2 user module.
#
# Links PRIVATE the Engine IMPORT LIB (Engine.lib / Engine.dll), NOT the ECS
# object code. That is the invariant under test: registry statics stay
# single-instance only because the registry methods resolve to Engine.dll's
# exports rather than being recompiled (and re-instantiated) into this DLL.
#
# Mathematics + Types are header-only INTERFACE libs that Engine deliberately
# does NOT re-export through its INTERFACE. They supply the include dirs that
# Components/ComponentRegistration.h needs transitively
# (MathReflectionTraits.h -> Mathematics/*, Reflection.h -> Types/Color.h).
# Linking INTERFACE libs adds include dirs only — no object code, no clone.
# ---------------------------------------------------------------------------
add_library(NativeScriptingProbe SHARED ProbeComponent.cpp RefusedModuleEntry.cpp)
set_target_properties(NativeScriptingProbe PROPERTIES UNITY_BUILD OFF)
target_link_libraries(NativeScriptingProbe PRIVATE Engine Mathematics Types)
target_include_directories(NativeScriptingProbe PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Include)

# ---------------------------------------------------------------------------
# gtest host — LoadLibrary's the probe at runtime and asserts shared-registry.
#
# Links PRIVATE Engine (the SAME import lib) like the other native smoke tests.
# Types supplies Reflection.h's Types/Color.h include (pulled by the registry
# headers); the host needs no Mathematics (it never includes the math traits).
# ---------------------------------------------------------------------------
add_executable(CrossDllRegistrationSmokeTest CrossDllRegistrationSmokeTest.cpp)
set_target_properties(CrossDllRegistrationSmokeTest PROPERTIES UNITY_BUILD OFF)
target_link_libraries(CrossDllRegistrationSmokeTest PRIVATE
    Engine Types GTest::gtest GTest::gtest_main)
target_include_directories(CrossDllRegistrationSmokeTest PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include)

ge_set_output_tests(CrossDllRegistrationSmokeTest)
ge_stage_runtime_dependencies(CrossDllRegistrationSmokeTest)

# The host resolves the probe by a path next to its OWN exe (not the cwd), so the
# probe must be staged there. It is loaded dynamically, not linked, so it is not
# picked up by ge_stage_runtime_dependencies — copy it explicitly.
add_dependencies(CrossDllRegistrationSmokeTest NativeScriptingProbe)
add_custom_command(TARGET CrossDllRegistrationSmokeTest POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        $<TARGET_FILE:NativeScriptingProbe>
        $<TARGET_FILE_DIR:CrossDllRegistrationSmokeTest>/$<TARGET_FILE_NAME:NativeScriptingProbe>
    COMMENT "Staging NativeScriptingProbe next to the cross-DLL smoke test")

add_test(NAME CrossDllRegistrationSmokeTest
    COMMAND $<TARGET_FILE:CrossDllRegistrationSmokeTest>)
set_tests_properties(CrossDllRegistrationSmokeTest PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ---------------------------------------------------------------------------
# Cross-image ownership of UI event-handler callables.
#
# Reuses the probe DLL above as the stand-in for a native user module: the point
# is that it is a SEPARATELY LINKED image, so the header-inline
# RegisterEventHandler it calls is compiled into IT, and the std::function that
# produces is that image's code. Proves an engine-side resolver can tell a
# module-owned callable from an engine-owned one — the mechanism the unload-time
# handler revocation rests on.
#
# Windows-only: the proof is a PE one. It reads an image's span out of the
# mapped IMAGE_NT_HEADERS (SizeOfImage) and resolves Engine.dll by module name to
# dodge the import-thunk aliasing trap; a dylib exports real symbols rather than
# thunks. The fixture's SetUpTestSuite is a no-op off Windows, so building it
# elsewhere yields a binary whose every test passes against zeroed ranges.
# NativeModuleReloadTests proves the range and the revocation on every platform.
# ---------------------------------------------------------------------------
if(WIN32)
    # The refusal of a loaded DLL; the fixture has no engine registrations so this
    # suite isolates diagnostic and image-lifecycle ordering from rollback.
    add_library(RejectedModuleProbe SHARED RejectedModuleProbe.cpp)
    set_target_properties(RejectedModuleProbe PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(RejectedModuleProbe PRIVATE Engine)

    # Two modules with the entry of each module of a project: the second component of the one cannot be made, and the
    # DllMain of the other refuses the load.
    foreach(_probe IN ITEMS FailedStartModuleProbe RefusedStartModuleProbe)
        add_library(${_probe} SHARED ${_probe}.cpp
            ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Source/UserModuleEntry.cpp)
        set_target_properties(${_probe} PROPERTIES UNITY_BUILD OFF)
        target_link_libraries(${_probe} PRIVATE Engine Mathematics Types)
        target_include_directories(${_probe} PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Include)
    endforeach()

    add_executable(NativeModuleRejectionTests NativeModuleRejectionTests.cpp)
    set_target_properties(NativeModuleRejectionTests PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(NativeModuleRejectionTests PRIVATE Engine Types GTest::gtest GTest::gtest_main)
    target_include_directories(NativeModuleRejectionTests PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Include
        ${CMAKE_SOURCE_DIR}/Engine/Tests   # EngineLogCapture.h
        ${CMAKE_SOURCE_DIR}/Tests)         # TestTempDir.h
    ge_set_output_tests(NativeModuleRejectionTests)
    ge_stage_runtime_dependencies(NativeModuleRejectionTests)
    add_dependencies(NativeModuleRejectionTests RejectedModuleProbe FailedStartModuleProbe RefusedStartModuleProbe)
    add_custom_command(TARGET NativeModuleRejectionTests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:RejectedModuleProbe>
            $<TARGET_FILE:FailedStartModuleProbe> $<TARGET_FILE:RefusedStartModuleProbe>
            $<TARGET_FILE_DIR:NativeModuleRejectionTests>)
    add_test(NAME NativeModuleRejectionTests COMMAND $<TARGET_FILE:NativeModuleRejectionTests>)
    set_tests_properties(NativeModuleRejectionTests PROPERTIES WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

    add_executable(NativeModuleImageOwnershipTests NativeModuleImageOwnershipTests.cpp)
    set_target_properties(NativeModuleImageOwnershipTests PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(NativeModuleImageOwnershipTests PRIVATE
        Engine Types Mathematics GTest::gtest GTest::gtest_main)
    target_include_directories(NativeModuleImageOwnershipTests PRIVATE
        ${CMAKE_SOURCE_DIR}/Engine/Include)

    ge_set_output_tests(NativeModuleImageOwnershipTests)
    ge_stage_runtime_dependencies(NativeModuleImageOwnershipTests)

    # Loaded dynamically by path next to this exe, so staging is explicit (the same
    # reason CrossDllRegistrationSmokeTest copies it).
    add_dependencies(NativeModuleImageOwnershipTests NativeScriptingProbe)
    add_custom_command(TARGET NativeModuleImageOwnershipTests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:NativeScriptingProbe>
            $<TARGET_FILE_DIR:NativeModuleImageOwnershipTests>/$<TARGET_FILE_NAME:NativeScriptingProbe>
        COMMENT "Staging NativeScriptingProbe next to the image-ownership tests")

    add_test(NAME NativeModuleImageOwnershipTests
        COMMAND $<TARGET_FILE:NativeModuleImageOwnershipTests>)
    set_tests_properties(NativeModuleImageOwnershipTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

    # Queued log records outliving their producer image, through the real loader:
    # the probe DLL logs, NativeScriptManager rejects and unmaps it, the drain
    # then dispatches. The probe source is shared with the Logger module's own
    # fixture, which proves the same thing without an Engine dependency.
    add_library(NativeLoggerModuleProbe SHARED
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Logger/Tests/LoggerModuleProbe.cpp RefusedModuleEntry.cpp)
    set_target_properties(NativeLoggerModuleProbe PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(NativeLoggerModuleProbe PRIVATE Engine)

    add_executable(NativeModuleLoggerTests NativeModuleLoggerTests.cpp)
    set_target_properties(NativeModuleLoggerTests PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(NativeModuleLoggerTests PRIVATE Engine Types GTest::gtest_main)
    target_include_directories(NativeModuleLoggerTests PRIVATE
        ${CMAKE_SOURCE_DIR}/Engine/Include
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Logger/Tests
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Logger/Source)
    ge_set_output_tests(NativeModuleLoggerTests)
    ge_stage_runtime_dependencies(NativeModuleLoggerTests)
    add_dependencies(NativeModuleLoggerTests NativeLoggerModuleProbe)
    add_custom_command(TARGET NativeModuleLoggerTests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:NativeLoggerModuleProbe>
            $<TARGET_FILE_DIR:NativeModuleLoggerTests>/$<TARGET_FILE_NAME:NativeLoggerModuleProbe>)
    add_test(NAME NativeModuleLoggerTests COMMAND $<TARGET_FILE:NativeModuleLoggerTests>)
    set_tests_properties(NativeModuleLoggerTests PROPERTIES TIMEOUT 60 LABELS "Logger;NativeScripting;DLL")

    # Values built by a module, through the real loader: the probe DLL returns a
    # value from a job or cancels a job with continuations, NativeScriptManager
    # rejects and unmaps it, then the pool is destroyed; once through EngineCore.
    add_library(JobResultModuleProbe SHARED JobResultModuleProbe.cpp RefusedModuleEntry.cpp)
    set_target_properties(JobResultModuleProbe PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(JobResultModuleProbe PRIVATE Engine)

    add_executable(NativeModuleJobResultTests NativeModuleJobResultTests.cpp)
    set_target_properties(NativeModuleJobResultTests PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(NativeModuleJobResultTests PRIVATE Engine Types GTest::gtest_main)
    target_include_directories(NativeModuleJobResultTests PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Include
        ${CMAKE_SOURCE_DIR}/Engine/Tests)  # EngineLogCapture.h
    ge_set_output_tests(NativeModuleJobResultTests)
    ge_stage_runtime_dependencies(NativeModuleJobResultTests)
    add_dependencies(NativeModuleJobResultTests JobResultModuleProbe)
    add_custom_command(TARGET NativeModuleJobResultTests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:JobResultModuleProbe>
            $<TARGET_FILE_DIR:NativeModuleJobResultTests>/$<TARGET_FILE_NAME:JobResultModuleProbe>)
    add_test(NAME NativeModuleJobResultTests COMMAND $<TARGET_FILE:NativeModuleJobResultTests>)
    set_tests_properties(NativeModuleJobResultTests PROPERTIES TIMEOUT 60 LABELS "JobSystem;NativeScripting;DLL")
endif()

# ---------------------------------------------------------------------------
# NativeScriptManager unit tests (C9) — deterministic lifecycle / classification.
# Links PRIVATE Engine; NativeScriptManager lives in Engine.dll.
# ---------------------------------------------------------------------------
add_executable(NativeScriptManagerTests
    NativeScriptManagerTests.cpp
    # The module build and the toolchain detection run on their job channels: parked, they
    # hold no compute worker.
    NativeBuildChannelTests.cpp
    # A build that starts during the search for the toolchain.
    ToolchainSearchTests.cpp
    # Ship-safety C1: packaged-game staging of the native user module (BuildPipeline side).
    NativeScriptStagingTests.cpp
    # P2 package build staging: per-package native/managed staging, packages.index,
    # and the loud build-validation matrix — against fake staged dirs.
    PackageBuildStagingTests.cpp
    # BuildPipeline::Execute against an in-flight editor module build (InFlightModuleBuild.h):
    # the step-0 wait, a failed module build, and a cancel requested before Execute.
    BuildPipelineNativeModuleWaitTests.cpp
    # P2.2 packaged-mode detection (game.config + Assets/.assetmanifest) and the
    # Player ScriptsConfig it produces.
    PackagedGameLayoutTests.cpp
    # Ship-safety C5: curated runtime dependency staging (replaces the ship-everything glob).
    RuntimeDependencyStagingTests.cpp
    # Packaged-C# dotnet preflight: SDK-manifest-first discovery, never a bare PATH spawn.
    DotnetPreflightTests.cpp
    # The one cmake search: the recorded path, PATH, the install folders; it starts nothing.
    CMakeSearchTests.cpp
    # Persisted user-project CMakeLists shape (#370): SDK paths through GAMEENGINE_SDK_DIR,
    # refreshed last-known-good default, dead-SDK regeneration.
    UserProjectGeneratorTests.cpp
    # Reflection-driven scene serialization (user/native components round-trip via GE_REFLECT
    # with no hand-written schema) — thematically a native-scripting concern; lives here because
    # this target links the Engine import lib cleanly.
    ReflectionSceneSerializationTests.cpp
    # Package pilot: late-registered engine plugins (package/user DLLs loaded at
    # project open) get their missed startup hooks replayed via the registry's
    # late-registration handler.
    EnginePluginLateRegistrationTests.cpp
    # Player build-configuration contract: one table behind the settings UI, the
    # build request, the CRT-flavour check and the NativeAOT gate.
    PlayerBuildConfigTests.cpp
    # The generated NativeAOT project's language settings match the live compile's.
    NativeAotProjectTests.cpp
    # Which targets each editor host builds, and the refusal naming the fix per host.
    BuildHostTests.cpp
    # Linux runtime template checks: the x64 ELF Player and the one list of game files
    # a template export leaves behind.
    LinuxRuntimeTemplateTests.cpp
    # The desktop export's material cook: its command line, the packages it names and
    # their copy into the bundle's read-only shader cache.
    MaterialVariantCookToolTests.cpp
    # The tools an export needs on the build machine: their check and the warning without them.
    ExportRequirementsTests.cpp
    # The Web export's inputs: the WebPlayer files, the notices every game ships, and GE_PYTHON.
    WebExportRunnerTests.cpp
    # The Python interpreter that engine tools start: GE_PYTHON, then PATH, never a Store alias.
    FindPythonExecutableTests.cpp
    # The IDE presets beside a generated module project: the editor's tree, and the overwrite rule.
    IdeWorkspaceFilesTests.cpp
    # The scripts csproj's text edits and the reading and staging of a package restore, which start no compile
    # server and so run on every platform.
    ScriptsProjectFileTests.cpp
    # The build lock of a module: the NativeBuildLock make program and the editor's configure.
    NativeBuildLockTests.cpp
    # Which engine a module was built for, read from its file on each system.
    ModuleMarkTests.cpp
    # What an engine object keeps of a module that a reload replaces.
    NativeModuleReloadTests.cpp)
set_target_properties(NativeScriptManagerTests PROPERTIES UNITY_BUILD OFF)
# PlayerBuildConfigTests asserts per-configuration truths, so it needs the one
# source that can name this binary's configuration. Preprocessor state cannot:
# DebugFast defines neither _DEBUG nor NDEBUG. Same definition the Editor gets.
target_compile_definitions(NativeScriptManagerTests PRIVATE GE_BUILD_CONFIG="$<CONFIG>")
# EngineCore's module handlers and the terrain height functions of a user module: a probe that
# loads and one whose Register_v1 fails, both staged beside the test executable.
if(WIN32)
    target_sources(NativeScriptManagerTests PRIVATE TerrainHeightFunctionModuleTests.cpp)
    # The height function registry and instances, private to TerrainECS.
    target_include_directories(NativeScriptManagerTests PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source)
    foreach(probe IN ITEMS TerrainHeightFunctionProbe TerrainHeightFunctionRefusedProbe)
        add_library(${probe} SHARED TerrainHeightFunctionProbe.cpp)
        set_target_properties(${probe} PROPERTIES UNITY_BUILD OFF)
        target_link_libraries(${probe} PRIVATE Engine)
        target_include_directories(${probe} PRIVATE
            ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include)
        add_dependencies(NativeScriptManagerTests ${probe})
        add_custom_command(TARGET NativeScriptManagerTests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:${probe}>
                $<TARGET_FILE_DIR:NativeScriptManagerTests>/$<TARGET_FILE_NAME:${probe}>)
    endforeach()
    target_compile_definitions(TerrainHeightFunctionRefusedProbe PRIVATE GE_PROBE_REFUSED)
    # The AI names a user module registers with the GameSDK macros: a probe and a newer version that drops names.
    target_sources(NativeScriptManagerTests PRIVATE AiNamesModuleTests.cpp)
    # GameSDK/AiNames.h: the test that ties the macro names of the refusal text to the macros.
    target_include_directories(NativeScriptManagerTests PRIVATE
        ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include)
    foreach(probe IN ITEMS AiNamesProbe AiNamesDroppedProbe)
        add_library(${probe} SHARED AiNamesProbe.cpp)
        set_target_properties(${probe} PROPERTIES UNITY_BUILD OFF)
        target_link_libraries(${probe} PRIVATE Engine)
        target_include_directories(${probe} PRIVATE
            ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include)
        add_dependencies(NativeScriptManagerTests ${probe})
        add_custom_command(TARGET NativeScriptManagerTests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:${probe}>
                $<TARGET_FILE_DIR:NativeScriptManagerTests>/$<TARGET_FILE_NAME:${probe}>)
    endforeach()
    target_compile_definitions(AiNamesDroppedProbe PRIVATE GE_PROBE_DROPPED)
    # GE_REGISTER_AI_TASK_WITH_MEMORY stops the build for a count of 0 and for one above the largest cell class.
    # Counts 0 and 65 are object targets that must fail to compile; count 1, from the same source, must compile, so
    # the two cases can never pass because the source itself is broken.
    foreach(count IN ITEMS 0 1 65)
        add_library(AiTaskMemoryCountProbe_${count} OBJECT AiTaskMemoryCountProbe.cpp)
        set_target_properties(AiTaskMemoryCountProbe_${count} PROPERTIES
            EXCLUDE_FROM_ALL TRUE
            EXCLUDE_FROM_DEFAULT_BUILD TRUE
            UNITY_BUILD OFF)
        target_link_libraries(AiTaskMemoryCountProbe_${count} PRIVATE Engine)
        target_include_directories(AiTaskMemoryCountProbe_${count} PRIVATE
            ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include)
        target_compile_definitions(AiTaskMemoryCountProbe_${count} PRIVATE GE_PROBE_MEMORY_CELLS=${count})
        if(count EQUAL 1)
            set(countTest AiTaskMemoryCountRefused.PositiveControl)
        else()
            set(countTest AiTaskMemoryCountRefused.${count})
        endif()
        add_test(NAME ${countTest}
                 COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                         --target AiTaskMemoryCountProbe_${count} --config $<CONFIG>)
        set_tests_properties(${countTest} PROPERTIES
            LABELS "CompileFail"
            RUN_SERIAL TRUE)
        if(NOT count EQUAL 1)
            set_tests_properties(${countTest} PROPERTIES WILL_FAIL TRUE)
        endif()
    endforeach()
endif()
# The module that NativeModuleReloadTests loads again, without and with a thread_local.
foreach(probe IN ITEMS ReloadedModuleProbe ReloadedModuleThreadLocalProbe)
    add_library(${probe} SHARED ReloadedModuleProbe.cpp)
    set_target_properties(${probe} PROPERTIES UNITY_BUILD OFF)
    target_link_libraries(${probe} PRIVATE Engine)
    add_dependencies(NativeScriptManagerTests ${probe})
endforeach()
target_compile_definitions(ReloadedModuleThreadLocalProbe PRIVATE GE_PROBE_THREAD_LOCAL)
target_compile_definitions(NativeScriptManagerTests PRIVATE
    GE_RELOADED_MODULE_PROBE="$<TARGET_FILE:ReloadedModuleProbe>"
    GE_RELOADED_MODULE_THREAD_LOCAL_PROBE="$<TARGET_FILE:ReloadedModuleThreadLocalProbe>")
# The component scanner, whose summary line the scan-count test reads.
if(TARGET ComponentScanner)
    add_dependencies(NativeScriptManagerTests ComponentScanner)
    target_compile_definitions(NativeScriptManagerTests PRIVATE GE_COMPONENT_SCANNER_EXE="$<TARGET_FILE:ComponentScanner>")
else()
    target_compile_definitions(NativeScriptManagerTests PRIVATE GE_COMPONENT_SCANNER_EXE="${GE_COMPONENT_SCANNER_EXECUTABLE}")
endif()
# A test module that links no engine library: the folders of its mark (NativeScripting/UserModuleMark.inl).
function(ge_test_module_mark target)
    target_include_directories(${target} PRIVATE
        ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/Include
        ${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include
        ${CMAKE_BINARY_DIR}/engine-interface)
    add_dependencies(${target} EngineInterfaceHeader)
endfunction()

add_library(NativeScriptValidAbiProbe SHARED ValidAbiModuleProbe.cpp)
set_target_properties(NativeScriptValidAbiProbe PROPERTIES UNITY_BUILD OFF)
ge_test_module_mark(NativeScriptValidAbiProbe)
# A Windows link cannot leave a symbol open, so the probe with a missing symbol is for macOS and Linux.
if(NOT WIN32)
    add_library(NativeScriptMissingSymbolProbe SHARED MissingSymbolModuleProbe.cpp)
    set_target_properties(NativeScriptMissingSymbolProbe PROPERTIES UNITY_BUILD OFF)
    ge_test_module_mark(NativeScriptMissingSymbolProbe)
    if(APPLE)
        target_link_options(NativeScriptMissingSymbolProbe PRIVATE "LINKER:-undefined,dynamic_lookup")
    endif()
    add_dependencies(NativeScriptManagerTests NativeScriptMissingSymbolProbe)
    target_compile_definitions(NativeScriptManagerTests PRIVATE
        GE_NATIVE_MISSING_SYMBOL_PROBE="$<TARGET_FILE:NativeScriptMissingSymbolProbe>")
endif()
# A module with its mark in the file and not in its list of exports.
if(APPLE)
    add_library(NativeScriptHiddenMarkProbe SHARED RefusedModuleEntry.cpp)
    set_target_properties(NativeScriptHiddenMarkProbe PROPERTIES UNITY_BUILD OFF)
    ge_test_module_mark(NativeScriptHiddenMarkProbe)
    target_link_options(NativeScriptHiddenMarkProbe PRIVATE "LINKER:-unexported_symbol,_GE_UserModule_Mark")
    add_dependencies(NativeScriptManagerTests NativeScriptHiddenMarkProbe)
    target_compile_definitions(NativeScriptManagerTests PRIVATE
        GE_NATIVE_HIDDEN_MARK_PROBE="$<TARGET_FILE:NativeScriptHiddenMarkProbe>")
endif()

add_dependencies(NativeScriptManagerTests NativeScriptingProbe NativeScriptValidAbiProbe NativeBuildLock ProcessStreamProbe)
# ArgvEcho prints its arguments: it stands in for cmake in the project folder test on every platform.
if(TARGET ArgvEcho)
    add_dependencies(NativeScriptManagerTests ArgvEcho)
    target_compile_definitions(NativeScriptManagerTests PRIVATE GE_TEST_ARGV_ECHO="$<TARGET_FILE:ArgvEcho>")
endif()
# WebExportRunnerTests runs the Web export with this program as its Python on every platform. Its name is made up,
# so that no search for an interpreter finds it.
add_executable(WebExportScriptStandIn WebExportScriptStandIn.cpp)
set_target_properties(WebExportScriptStandIn PROPERTIES
    OUTPUT_NAME "ge-python-stand-in-4c7e"
    FOLDER "Tests"
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    VCPKG_APPLOCAL_DEPS OFF)
ge_set_output_tests(WebExportScriptStandIn)
add_dependencies(NativeScriptManagerTests WebExportScriptStandIn)
# NativeBuildLockTests runs the build lock tool with CMake standing in for Ninja. WebExportRunnerTests runs
# ProcessStreamProbe (Tests/Editor) as a native stand-in for a tool that the export starts.
target_compile_definitions(NativeScriptManagerTests PRIVATE
    GE_NATIVE_ABORT_PROBE="$<TARGET_FILE:NativeScriptingProbe>"
    GE_NATIVE_VALID_ABI_PROBE="$<TARGET_FILE:NativeScriptValidAbiProbe>"
    GE_TEST_NATIVE_BUILD_LOCK="$<TARGET_FILE:NativeBuildLock>"
    GE_TEST_CMAKE_COMMAND="${CMAKE_COMMAND}"
    GE_TEST_PROCESS_STREAM_PROBE="$<TARGET_FILE:ProcessStreamProbe>"
    GE_TEST_WEB_EXPORT_SCRIPT_STAND_IN="$<TARGET_FILE:WebExportScriptStandIn>")
# Mathematics + Types are header-only INTERFACE libs Engine does not re-export; the reflection
# test needs their headers (Vector3/Quaternion/ColorLinear field types via MathReflectionTraits).
find_package(nlohmann_json CONFIG REQUIRED)
target_link_libraries(NativeScriptManagerTests PRIVATE
    Engine Mathematics Types nlohmann_json::nlohmann_json GTest::gtest GTest::gtest_main)
target_include_directories(NativeScriptManagerTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include
    # GltfTestFiles.h: in-memory glTF clips for AnimatorEventsAbiTests.
    ${CMAKE_SOURCE_DIR}/Engine/Tests
    # TestTempDir.h.
    ${CMAKE_SOURCE_DIR}/Tests
    # ShippedScriptSources.h: the export's C# decision, private to the engine's build code.
    ${CMAKE_SOURCE_DIR}/Engine/Source/Engine/Build
    # NativeSourceTree.h: the sources of a module, private to NativeScripting.
    ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/Source)

# D1: blob (C#) components registered with a field schema through the scripting ABI —
# scene round-trip, hot-reload layout migration, snapshot round-trip. The ABI entry points
# are exported by GameEngine.Native (not Engine), so this piece needs the scripting shim;
# both DLLs link Engine SHARED, so they operate on the same process-wide registries.
# EnableStateAbiTests drives the component switch the managed EntityCommands.SetEnabled uses,
# through the same exports; AnimatorEventsAbiTests the event poll AnimatorApi.PollEvents uses;
# UiElementTypeThreadRuleAbiTests the UI element-type registry's thread rules, in a binary that
# starts no CLR, so the element-type callbacks it installs are the first and only ones;
# ScriptComponentWriteAbiTests the component write and the defaults a C# mirror's Set and new use;
# BoneSocketAbiTests the exports of HierarchyApi, BoneSocketApi and AnimatorApi.GetBoneWorldTransform.
if(TARGET GameEngine.Native)
    target_sources(NativeScriptManagerTests PRIVATE BlobComponentSchemaAbiTests.cpp EnableStateAbiTests.cpp
        AnimatorEventsAbiTests.cpp AnimatorInputAbiTests.cpp UiElementTypeThreadRuleAbiTests.cpp
        ScriptComponentWriteAbiTests.cpp BoneSocketAbiTests.cpp)
    target_link_libraries(NativeScriptManagerTests PRIVATE GameEngine.Native)
    # The animator ABI tests start an engine on the shipped content that StageTestAssets mirrors into the
    # build root. This directory is added after the central fixture list in Tests/CMakeLists.txt.
    if(TARGET StageTestAssets)
        add_dependencies(NativeScriptManagerTests StageTestAssets)
    endif()
endif()

# A dependency-free Mach-O dylib for MacExportNativeModuleIsWhereThePlayerLoadsIt and
# MacBundleAssemblerTests: the macOS exporter runs install_name_tool on every native module it
# ships, which needs a real image with header room (CMake links Apple shared libraries with
# -headerpad_max_install_names).
if(APPLE)
    add_library(MacBundleFixtureDylib SHARED RefusedModuleEntry.cpp)
    ge_test_module_mark(MacBundleFixtureDylib)
    add_dependencies(NativeScriptManagerTests MacBundleFixtureDylib)
    target_compile_definitions(NativeScriptManagerTests PRIVATE
        GE_MAC_BUNDLE_FIXTURE_DYLIB="$<TARGET_FILE:MacBundleFixtureDylib>")

    # The same image built universal (arm64 and x86_64) for MacBundleAssemblerTests: otool lists
    # the load commands of every slice, so a universal module repeats each rpath.
    add_library(MacBundleUniversalFixtureDylib SHARED RefusedModuleEntry.cpp)
    set_target_properties(MacBundleUniversalFixtureDylib PROPERTIES OSX_ARCHITECTURES "arm64;x86_64")
    ge_test_module_mark(MacBundleUniversalFixtureDylib)
endif()

# A game's script binaries for the export's search of effect names (MaterialVariantCookToolTests): a native module
# built as a game's is, and an IL assembly compiled against the engine's bindings, with the bindings beside it.
add_library(ReachNameFixtureModule SHARED ReachNameFixtureModule.cpp)
target_link_libraries(ReachNameFixtureModule PRIVATE Engine)
add_dependencies(NativeScriptManagerTests ReachNameFixtureModule)
target_compile_definitions(NativeScriptManagerTests PRIVATE
    GE_REACH_NAME_FIXTURE_MODULE="$<TARGET_FILE:ReachNameFixtureModule>")
if(TARGET ScriptingBindingsAssembly)
    ge_add_managed_assembly(ReachNameFixtureScriptsAssembly ALL
        CSPROJ ${CMAKE_CURRENT_SOURCE_DIR}/ReachNameFixtureScripts/ReachNameFixtureScripts.csproj
        COMMENT "Building the C# scripts fixture of the export's effect-name search"
        DEPENDS_ON ScriptingBindingsAssembly EcsAbiAssembly)
    add_dependencies(NativeScriptManagerTests ReachNameFixtureScriptsAssembly)
    target_compile_definitions(NativeScriptManagerTests PRIVATE
        GE_REACH_NAME_FIXTURE_SCRIPTS="${CMAKE_CURRENT_SOURCE_DIR}/ReachNameFixtureScripts/bin/$<CONFIG>/ReachNameFixtureScripts.dll"
        GE_SCRIPT_BINDINGS_ASSEMBLY="${CMAKE_SOURCE_DIR}/Managed/Scripting.Bindings/bin/$<CONFIG>/GameEngine.Scripting.Bindings.dll"
        GE_ECS_ABI_ASSEMBLY="${CMAKE_SOURCE_DIR}/Managed/ECS.ABI/bin/$<CONFIG>/GameEngine.ECS.ABI.dll")
endif()

ge_set_output_tests(NativeScriptManagerTests)
ge_stage_runtime_dependencies(NativeScriptManagerTests)

add_test(NAME NativeScriptManagerTests
    COMMAND $<TARGET_FILE:NativeScriptManagerTests>)
set_tests_properties(NativeScriptManagerTests PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ---------------------------------------------------------------------------
# The files outside a module's folders that its last build read: the dependency query, the list, the digest
# and the watcher. It configures, builds and compiles nothing, so it runs on a busy machine.
# ---------------------------------------------------------------------------
add_executable(NativeSourceTreeTests NativeSourceTreeTests.cpp)
set_target_properties(NativeSourceTreeTests PROPERTIES UNITY_BUILD OFF)
target_link_libraries(NativeSourceTreeTests PRIVATE Engine Types GTest::gtest GTest::gtest_main)
target_include_directories(NativeSourceTreeTests PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include
    # NativeSourceTree.h: the sources of a module, private to NativeScripting.
    ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/Source)
# The cancel test runs the build lock tool with CMake standing in for Ninja.
add_dependencies(NativeSourceTreeTests NativeBuildLock)
target_compile_definitions(NativeSourceTreeTests PRIVATE
    GE_TEST_NATIVE_BUILD_LOCK="$<TARGET_FILE:NativeBuildLock>"
    GE_TEST_CMAKE_COMMAND="${CMAKE_COMMAND}")
ge_set_output_tests(NativeSourceTreeTests)
ge_stage_runtime_dependencies(NativeSourceTreeTests)
add_test(NAME NativeSourceTreeTests COMMAND $<TARGET_FILE:NativeSourceTreeTests>)
set_tests_properties(NativeSourceTreeTests PROPERTIES WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

# ---------------------------------------------------------------------------
# C10 end-to-end: generate + cmake-compile + load a real user component DLL and
# assert it registers in the engine's shared registries. Heavyweight (shells out
# to cmake + MSVC), so a longer timeout. The user DLL builds in its OWN build dir
# (workdir below), never the engine build dir, so it doesn't contend with it.
# ---------------------------------------------------------------------------
add_executable(UserModuleBuildLoadTest UserModuleBuildLoadTest.cpp)
set_target_properties(UserModuleBuildLoadTest PROPERTIES UNITY_BUILD OFF)
target_link_libraries(UserModuleBuildLoadTest PRIVATE
    Engine Types GTest::gtest GTest::gtest_main)
target_include_directories(UserModuleBuildLoadTest PRIVATE
    ${CMAKE_SOURCE_DIR}/Engine/Include
    ${CMAKE_SOURCE_DIR}/Engine/Tests
    # NativeSourceTree.h: the list of included files, private to NativeScripting.
    ${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/Source)

ge_set_output_tests(UserModuleBuildLoadTest)
ge_stage_runtime_dependencies(UserModuleBuildLoadTest)
# A Ninja build of a module runs through the build lock tool.
add_dependencies(UserModuleBuildLoadTest NativeBuildLock)
# The harness fixture test builds the scripts of the Editor harness fixtures that StageTestAssets mirrors.
if(TARGET StageTestAssets)
    add_dependencies(UserModuleBuildLoadTest StageTestAssets)
endif()

# Hand the engine build interface to the test via a generated key=value file placed
# next to the test exe (a generated file avoids string-literal escaping of Windows
# paths, and per-config exe dirs keep each config's paths separate). The genex
# values capture EXACTLY the engine's include/link/define interface a consumer needs.
# globaldefs and options are the same lists that the SDK manifest writes.
ge_engine_interface_compile_options_text(_c10_options)
set(_c10_sdk_inc "${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Include")
set(_c10_sdk_entry "${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/Source/UserModuleEntry.cpp")
file(GENERATE
    OUTPUT "$<TARGET_FILE_DIR:UserModuleBuildLoadTest>/c10_config.txt"
    CONTENT
"cmake=${CMAKE_COMMAND}
importlib=$<TARGET_LINKER_FILE:Engine>
interface=${CMAKE_BINARY_DIR}/engine-interface/EngineInterface.h
config=$<CONFIG>
sdkinc=${_c10_sdk_inc}
sdkentry=${_c10_sdk_entry}
stampscript=${CMAKE_SOURCE_DIR}/Engine/Modules/NativeScripting/GameSDK/CMake/StampNativeModule.cmake
buildlock=$<TARGET_FILE:NativeBuildLock>
workdir=${CMAKE_BINARY_DIR}/Tests/NativeScripting/c10work
includes=$<TARGET_PROPERTY:Engine,INTERFACE_INCLUDE_DIRECTORIES>
defs=$<TARGET_PROPERTY:Engine,INTERFACE_COMPILE_DEFINITIONS>
globaldefs=${GE_SHARED_COMPILE_DEFINITIONS}
options=${_c10_options}
scanner=$<TARGET_FILE:ComponentScanner>
")

add_test(NAME UserModuleBuildLoadTest
    COMMAND $<TARGET_FILE:UserModuleBuildLoadTest>)
set_tests_properties(UserModuleBuildLoadTest PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    TIMEOUT 480)

# ---------------------------------------------------------------------------
# NativeAOT script publish: a real `dotnet publish /p:NativeLib=Shared` of a
# project named like BuildPipeline's generated one, checked for the library
# name the pipeline copies. Heavyweight (ILCompiler plus the platform linker; a
# cold run restores the ILCompiler packages), so a test of its own with a longer
# timeout. It publishes into a temp directory, never the build tree.
# ---------------------------------------------------------------------------
add_executable(NativeAotPublishTest NativeAotPublishTest.cpp)
set_target_properties(NativeAotPublishTest PROPERTIES UNITY_BUILD OFF)
target_link_libraries(NativeAotPublishTest PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(NativeAotPublishTest PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Include)
ge_set_output_tests(NativeAotPublishTest)
ge_stage_runtime_dependencies(NativeAotPublishTest)
add_test(NAME NativeAotPublishTest COMMAND $<TARGET_FILE:NativeAotPublishTest>)
set_tests_properties(NativeAotPublishTest PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    TIMEOUT 600)
