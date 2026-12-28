# Top-level Tests harness: gathers all test subdirectories when BUILD_TESTING is ON.
# This file is included from the root CMakeLists via add_subdirectory(Tests).

# Benchmark / stress reference scenes (Tests/Scenes/*). Each subproject defines
# a Fetch* custom target that downloads its source assets from the Khronos
# sample repo on demand. The scene files themselves live in source control;
# the .gltf / .glb files do not (per each scene's .gitignore).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/Scenes/CMakeLists.txt)
    add_subdirectory(Scenes)
endif()


# Note: handle-system and resource-manager validation lives in the Rendering
# module's ResourceHandleManagerTests target (Engine/Modules/Rendering/Tests).

# Many native tests assume `ApplicationConfig.assetDirectory = "Assets"` and run
# with WORKING_DIRECTORY = ${CMAKE_BINARY_DIR}. Stage the engine content
# (Engine/Assets) into Assets/ under the per-preset build root so these tests
# remain hermetic (and we avoid global configure-time copies in the top-level
# CMakeLists).
#
# Test FIXTURES are staged the same way, mirroring their repo-relative paths
# under the build root; suites resolve them exe-anchored via
# Engine/Tests/StagedTestPaths.h (StagedRoot()) instead of climbing from the
# CWD or __FILE__ into the source tree. Fixture roots staged here:
#   Engine/Assets/ -> Assets/          asset-loading suites (also carries the
#                                      optional, gitignored Models/FBXTest .fbx
#                                      payload when a dev machine has it)
#   Engine/Tests/Fixtures/             authored-LOD glTF/FBX fixtures
#   Engine/Modules/Rendering/Shaders/  real-GLSL material compile tests
#   Tests/Projects/Biggles/Assets/Scenes/  SceneIO real-scene fixture
#   Tests/Projects/WASDDemo/Assets/, Tests/Projects/Biggles/Assets/Scripts/
#                                      committed C# the script-project gate compiles
#   Tests/EditorHarness/               the Editor harness fixtures: their C# and
#                                      native scripts the script suites build
#   Tools/Web/smoke-project/Assets/Scenes/ web seed-project scenes
#   Tools/Web/smoke-project/Assets/Particles/ the particle stack they reference
#   Tests/Assets/TestData/BigglesCaseShadow.assetdb  frozen pre-migration journal
#   Apps/Editor/ProjectTemplates/      shipped picker scenes and their assets
#   Ocean, Water, Includes, Adapters, Surfaces, Particles, GPUFogParticles, TerrainGrass, CBT shader folders
#                                      -> bin/<Config>/Tests/Assets/Shaders/, the
#                                      exe-anchored root every test executable shares
if(EXISTS ${CMAKE_SOURCE_DIR}/Engine/Assets)
  # Each mirror is copy + orphan prune: copy_directory_if_different never
  # deletes, so without the prune a staged mirror keeps files whose sources
  # were deleted from the repo and suites keep passing against assets a fresh
  # tree does not have. The prune removes only files the mirror itself staged
  # (cmake/PruneStagedMirrorOrphans.cmake), so runtime state tests write into
  # the staged root — script assemblies, derived cache, logs — is never touched.
  # The test shader root follows the layout rule in cmake/OutputLayout.cmake.
  if(CMAKE_CONFIGURATION_TYPES OR CMAKE_BUILD_TYPE)
    set(_ge_test_shaders_dir "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/Tests/Assets/Shaders")
  else()
    set(_ge_test_shaders_dir "${CMAKE_BINARY_DIR}/bin/Tests/Assets/Shaders")
  endif()
  add_custom_target(StageTestAssets
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Apps/Editor/ProjectTemplates
            ${CMAKE_BINARY_DIR}/Apps/Editor/ProjectTemplates
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Apps/Editor/ProjectTemplates
            -DDST=${CMAKE_BINARY_DIR}/Apps/Editor/ProjectTemplates
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Assets
            ${CMAKE_BINARY_DIR}/Assets
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Assets
            -DDST=${CMAKE_BINARY_DIR}/Assets
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Tests/Fixtures
            ${CMAKE_BINARY_DIR}/Engine/Tests/Fixtures
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Tests/Fixtures
            -DDST=${CMAKE_BINARY_DIR}/Engine/Tests/Fixtures
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders
            ${CMAKE_BINARY_DIR}/Engine/Modules/Rendering/Shaders
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders
            -DDST=${CMAKE_BINARY_DIR}/Engine/Modules/Rendering/Shaders
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    # Shaders that tests compile at runtime from the exe-anchored Assets/Shaders: the ocean
    # simulations (Ocean, Water, Includes), the grass-placement oracles (TerrainGrass, CBT) and the
    # material templates of a runtime host's 'editor' mount and of an export's cook (Adapters, Surfaces,
    # Includes, Particles, GPUFogParticles).
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Ocean
            ${_ge_test_shaders_dir}/Ocean
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Ocean
            -DDST=${_ge_test_shaders_dir}/Ocean
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Water
            ${_ge_test_shaders_dir}/Water
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Water
            -DDST=${_ge_test_shaders_dir}/Water
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes
            ${_ge_test_shaders_dir}/Includes
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes
            -DDST=${_ge_test_shaders_dir}/Includes
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Adapters
            ${_ge_test_shaders_dir}/Adapters
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Adapters
            -DDST=${_ge_test_shaders_dir}/Adapters
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Surfaces
            ${_ge_test_shaders_dir}/Surfaces
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Surfaces
            -DDST=${_ge_test_shaders_dir}/Surfaces
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Particles
            ${_ge_test_shaders_dir}/Particles
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Particles
            -DDST=${_ge_test_shaders_dir}/Particles
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/GPUFogParticles/Shaders/Surfaces
            ${_ge_test_shaders_dir}/GPUFogParticles/Surfaces
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/GPUFogParticles/Shaders/Surfaces
            -DDST=${_ge_test_shaders_dir}/GPUFogParticles/Surfaces
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainGrass/Shaders/TerrainGrass
            ${_ge_test_shaders_dir}/TerrainGrass
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainGrass/Shaders/TerrainGrass
            -DDST=${_ge_test_shaders_dir}/TerrainGrass
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT
            ${_ge_test_shaders_dir}/CBT
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT
            -DDST=${_ge_test_shaders_dir}/CBT
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Engine/Modules/GPUFogParticles/Shaders
            ${CMAKE_BINARY_DIR}/Engine/Modules/GPUFogParticles/Shaders
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Engine/Modules/GPUFogParticles/Shaders
            -DDST=${CMAKE_BINARY_DIR}/Engine/Modules/GPUFogParticles/Shaders
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Tests/Projects/Biggles/Assets/Scenes
            ${CMAKE_BINARY_DIR}/Tests/Projects/Biggles/Assets/Scenes
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Tests/Projects/Biggles/Assets/Scenes
            -DDST=${CMAKE_BINARY_DIR}/Tests/Projects/Biggles/Assets/Scenes
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    # The committed script projects' C# sources: ProjectScriptsOnOpenTests
    # compiles each one, so a sample that stops compiling fails a suite.
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Tests/Projects/WASDDemo/Assets
            ${CMAKE_BINARY_DIR}/Tests/Projects/WASDDemo/Assets
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Tests/Projects/WASDDemo/Assets
            -DDST=${CMAKE_BINARY_DIR}/Tests/Projects/WASDDemo/Assets
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Tests/Projects/Biggles/Assets/Scripts
            ${CMAKE_BINARY_DIR}/Tests/Projects/Biggles/Assets/Scripts
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Tests/Projects/Biggles/Assets/Scripts
            -DDST=${CMAKE_BINARY_DIR}/Tests/Projects/Biggles/Assets/Scripts
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    # The Editor harness fixtures, whole: ProjectScriptsOnOpenTests compiles the
    # C# of game-ui-hud-csharp, and UserModuleBuildLoadTest builds the native
    # scripts of every fixture that holds them.
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Tests/EditorHarness
            ${CMAKE_BINARY_DIR}/Tests/EditorHarness
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Tests/EditorHarness
            -DDST=${CMAKE_BINARY_DIR}/Tests/EditorHarness
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    # The web seed project's scenes: ShippedSceneExposureTests reads the
    # shipped bytes, and only the scenes — the rest of the seed project is
    # payload the suite never opens.
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Tools/Web/smoke-project/Assets/Scenes
            ${CMAKE_BINARY_DIR}/Tools/Web/smoke-project/Assets/Scenes
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Tools/Web/smoke-project/Assets/Scenes
            -DDST=${CMAKE_BINARY_DIR}/Tools/Web/smoke-project/Assets/Scenes
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    # ...and the particle stack those scenes reference, which SceneIOTests reads.
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
            ${CMAKE_SOURCE_DIR}/Tools/Web/smoke-project/Assets/Particles
            ${CMAKE_BINARY_DIR}/Tools/Web/smoke-project/Assets/Particles
    COMMAND ${CMAKE_COMMAND}
            -DSRC=${CMAKE_SOURCE_DIR}/Tools/Web/smoke-project/Assets/Particles
            -DDST=${CMAKE_BINARY_DIR}/Tools/Web/smoke-project/Assets/Particles
            -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
    # The Biggles journal as it stood BEFORE the case-shadow fix, frozen
    # byte-identically: the live journal is migrated, so the migration suite
    # needs this pre-migration copy to have anything to prove. One file, not
    # the project: the model payload is 5 MB the suite never opens.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/Tests/Assets/TestData/BigglesCaseShadow.assetdb
            ${CMAKE_BINARY_DIR}/Tests/Assets/TestData/BigglesCaseShadow.assetdb
    # One file, not the directory: the VideoTextureSystem lifetime suite needs a
    # real decodable source, and the .mov sibling is 8 MB of nothing it uses.
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${CMAKE_SOURCE_DIR}/Apps/Editor/Assets/Sample/logo.mp4
            ${CMAKE_BINARY_DIR}/Apps/Editor/Assets/Sample/logo.mp4
    COMMENT "Staging repo Assets + test fixtures into the test build root"
  )
  # Optional, gitignored dev fixtures (hand-extracted .blend samples). Guarded
  # at configure time: extract them, reconfigure, and the next build stages
  # them; the blend suites GTEST_SKIP when the staged copy is absent.
  if(EXISTS ${CMAKE_SOURCE_DIR}/Tests/BlendSamples)
    add_custom_command(TARGET StageTestAssets POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
              ${CMAKE_SOURCE_DIR}/Tests/BlendSamples
              ${CMAKE_BINARY_DIR}/Tests/BlendSamples
      COMMAND ${CMAKE_COMMAND}
              -DSRC=${CMAKE_SOURCE_DIR}/Tests/BlendSamples
              -DDST=${CMAKE_BINARY_DIR}/Tests/BlendSamples
              -P ${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
      COMMENT "Staging dev .blend samples (present on this machine)")
  endif()

  # Fixture-consuming suites defined in earlier subdirectories (Engine/Tests,
  # Engine/Modules/Graph/Tests, Engine/Modules/Rendering/Tests). Wired centrally
  # here: this file is processed after them and only under BUILD_TESTING, where
  # StageTestAssets exists. Suites in Tests/* subdirectories are added after this
  # point, so those wire the dependency in their own CMakeLists.
  foreach(_ge_fixture_test
      MeshLODGeneratorTests
      EngineSceneIOTests
      EngineMaterialTests
      EngineTextureTests
      EngineRenderServicesTests
      EngineWorldDrawTests
      EngineWorldPassTests
      RenderServicesRGPassTests
      FarRepresentationGpuTests
      RenderPipelineDeclareTests
      MaterialGraphCompilerTests
      BlendSmokeParseTests
      BlendModelLoadTests
      BlendActionExtractTests
      BlenderToFbxRetargetTest
      ModelAssetHumanoidPostLoadTests
      HumanoidRetargetCrossRigTests
      FbxAxisConversionTests
      GltfImportTests
      EditorSkinnedSpawnTests
      ShaderVariantKeyTests
      RuntimeHostTests
      ShipRulesExportTests
      PackagedTextureExportTests
      EZTreeNativeTests
      ParticleCompatibilityTests
      # These run whole exports, which copy the engine's shaders from the test's own Assets/ folder.
      PackagedAssetManifestTests
      PackagedTextureExportTests
      ShipRulesExportTests)
    if(TARGET ${_ge_fixture_test})
      add_dependencies(${_ge_fixture_test} StageTestAssets)
    endif()
  endforeach()
endif()

# The engine version is read from the root VERSION file; the configured string and the
# generated header must be what the file holds, and a malformed file is refused.
add_test(NAME EngineVersion.ConfiguredFromTheVersionFile
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/EngineVersion.cmake
          -DVERSION_FILE=${CMAKE_SOURCE_DIR}/VERSION
          -DCONFIGURED=${GE_ENGINE_VERSION}
          -DCONFIGURED_NUMERIC=${GE_ENGINE_VERSION_NUMERIC}
          -DHEADER=${CMAKE_BINARY_DIR}/generated/Core/EngineVersion.h
          -DWORK=${CMAKE_BINARY_DIR}/Tests/EngineVersionScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EngineVersionTest.cmake)

# The mirror prune is destructive build logic with an ownership contract; this
# exercises it against a scratch mirror, without a build.
add_test(NAME PruneStagedMirrorOrphans.MirrorOwnership
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/PruneStagedMirrorOrphans.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/PruneStagedMirrorOrphansScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/PruneStagedMirrorOrphansTest.cmake)

# Engine package staging is a mirror of Packages/: a package removed from
# the source leaves the staged tree, and what the staging did not take from the
# source survives. Exercised against scratch packages, without a build.
add_test(NAME StagePackages.RemovedPackageLeavesTheStagedTree
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StagePackages.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/StagePackagesScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StagePackagesTest.cmake)

# The runtime staging of a module keeps the module's fresh link when an output folder holds an older
# file of the same name. The fixture scans a copy of cmake.exe as the module, so it runs on Windows.
if(WIN32)
  add_test(NAME StageRuntimeDependencies.KeepsTheModuleItStages
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageRuntimeDependencies.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/StageRuntimeDependenciesScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageRuntimeDependenciesTest.cmake)
  # A staging step reuses its last scan only while what the scan read is unchanged. The fixtures are DLLs
  # that the test compiles, so these cases need the MSVC compiler.
  if(MSVC)
    foreach(_ge_scan_case IN ITEMS NoOpStartsNoScan NoOpUnderANonAsciiFolderStartsNoScan NewDllInAnEarlierFolderIsStaged
        SearchFolderOrderChangeIsScanned RewrittenModuleIsScanned ChangedDependencyIsScanned DamagedScanEntryIsScanned
        NeededLibraryInUseFails)
      add_test(NAME StageRuntimeDependencies.${_ge_scan_case}
        COMMAND ${CMAKE_COMMAND}
                -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageRuntimeDependencies.cmake
                -DCOMPILER=${CMAKE_CXX_COMPILER}
                -DWORK=${CMAKE_BINARY_DIR}/Tests/StageRuntimeDependenciesScanScratch/${_ge_scan_case}
                -DCASE=${_ge_scan_case}
                -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageRuntimeDependenciesScanTest.cmake)
    endforeach()
  endif()
  foreach(_ge_stage_case IN ITEMS UnchangedFileIsNotRead ForeignLibraryInUseIsKept)
    add_test(NAME StageRuntimeDependencies.${_ge_stage_case}
      COMMAND ${CMAKE_COMMAND}
              -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageRuntimeDependencies.cmake
              -DWORK=${CMAKE_BINARY_DIR}/Tests/StageRuntimeDependenciesScratch-${_ge_stage_case}
              -DCASE=${_ge_stage_case}
              -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageRuntimeDependenciesTest.cmake)
  endforeach()
endif()

# A staging step skips a file whose source and staged copy did not change, without a read, and copies
# again on any other state. The rename-aside case runs a copy of cmake.exe, so it runs on Windows.
set(_ge_staged_copy_cases
    UnchangedFileIsNotRead UnchangedFileUnderANonAsciiFolderIsNotRead ChangedFileIsCopiedAgain
    DamagedRecordTakesTheCompare ConcurrentStagersKeepAWholeRecord)
if(WIN32)
  list(APPEND _ge_staged_copy_cases LockedDestinationIsRenamedAside)
endif()
foreach(_ge_staged_copy_case IN LISTS _ge_staged_copy_cases)
  add_test(NAME GeStagedCopy.${_ge_staged_copy_case}
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/GeStagedCopy.cmake
            -DREFRESH=${CMAKE_SOURCE_DIR}/cmake/RefreshStagedCopies.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/GeStagedCopyScratch/${_ge_staged_copy_case}
            -DCASE=${_ge_staged_copy_case}
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/GeStagedCopyTest.cmake)
endforeach()

# A library link reaches every folder that holds a staged copy, also when no program links again.
if(WIN32)
  add_test(NAME RefreshStagedCopies.ALibraryLinkReachesEveryProgramFolder
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPTS=${CMAKE_SOURCE_DIR}/cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/RefreshStagedCopiesScratch
            "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/RefreshStagedCopiesTest.cmake)
endif()

# Test directory mirrors prune removed files on rebuild without relinking.
add_test(NAME StageTestDirectory.PrunesRemovedFilesOnRebuild
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/OutputLayout.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/StageTestDirectoryScratch
          "-DGENERATOR=${CMAKE_GENERATOR}"
          "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageTestDirectoryTest.cmake)

# A build does not start a test program to list its cases, and ctest gives a slow one more than 5 s.
add_test(NAME TestDiscovery.CtestListsTheCasesOfASlowProgram
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/TestDiscovery.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/TestDiscoveryScratch
          "-DGENERATOR=${CMAKE_GENERATOR}"
          "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/TestDiscoveryTest.cmake)

# Shader staging must recover a failed copy or fail the build, for both formats.
foreach(_ge_shader_extension IN ITEMS shaderpkg spv)
  add_test(NAME StageShaderPkgs.CopyFailures_${_ge_shader_extension}
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageShaderPkgs.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/StageShaderPkgsScratch_${_ge_shader_extension}
            -DEXTENSION=${_ge_shader_extension}
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageShaderPkgsTest.cmake)
endforeach()

# Emscripten configures compile no SPIR-V and have no spirv-reflect port; desktop
# cross-compiles with glslc and a host ShaderReflect keep packaging and all variants.
add_test(NAME WebRenderingConfigure.EmscriptenAndPackagingGuards
  COMMAND ${CMAKE_COMMAND}
          -DREPO_ROOT=${CMAKE_SOURCE_DIR}
          -DWORK=${CMAKE_BINARY_DIR}/Tests/WebRenderingConfigureScratch
          "-DGENERATOR=${CMAKE_GENERATOR}"
          "-DGENERATOR_PLATFORM=${CMAKE_GENERATOR_PLATFORM}"
          "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/WebRenderingConfigureTest.cmake)
# Deleted and renamed SDK headers leave all three mirrors on an ordinary rebuild.
add_test(NAME EngineSdk.HeaderMirrorsPruneRemovedFiles
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/GameEngineSDK.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/StageSdkHeadersScratch
          -DGENERATOR=${CMAKE_GENERATOR}
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageSdkHeadersTest.cmake)
# After a library update, the SDK has the new library headers and no old one.
add_test(NAME EngineSdk.LibraryHeadersFollowTheVcpkgTree
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/GameEngineSDK.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/StageSdkLibraryHeadersScratch
          -DGENERATOR=${CMAKE_GENERATOR}
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageSdkLibraryHeadersTest.cmake)

# The numbers that say which engine version a native module fits.
add_test(NAME WriteEngineInterface.EachPartOfTheInterfaceChangesItsNumber
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/WriteEngineInterface.cmake
          -DSTAGE_SCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageEngineInterface.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/WriteEngineInterfaceScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/WriteEngineInterfaceTest.cmake)

# A tree that names DebugFast before project(), as a single-config DebugFast tree does,
# has the Debug compiler and linker flags in DebugFast, and a DebugFast value from the
# user stays. Exercised in child configures.
add_test(NAME DebugFastFlags.DebugFastHasTheDebugFlags
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/DebugFastFlags.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/DebugFastFlagsScratch
          "-DGENERATOR=${CMAKE_GENERATOR}"
          "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/DebugFastFlagsTest.cmake)

# Engine's public interface: an interface definition or include directory of Engine or
# a module that cmake/EnginePublicInterface.cmake does not list fails configure.
# Exercised against scratch INTERFACE targets in child configures.
add_test(NAME EnginePublicInterface.RefusesUnreviewedEntries
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/EnginePublicInterface.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/EnginePublicInterfaceScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EnginePublicInterfaceTest.cmake)

# Complete notice texts survive staging for transitive ports and vendored components.
add_test(NAME StageThirdPartyNotices.CompleteTexts
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageThirdPartyNotices.cmake
          -DSOURCE=${CMAKE_SOURCE_DIR}
          -DWORK=${CMAKE_BINARY_DIR}/Tests/StageThirdPartyNoticesScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageThirdPartyNoticesTest.cmake)

# Managed notice files, including RTF and source records, retain their exact bytes.
add_test(NAME StageManagedNotices.CompleteTexts
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageThirdPartyNotices.cmake
          -DSOURCE=${CMAKE_SOURCE_DIR}
          -DWORK=${CMAKE_BINARY_DIR}/Tests/StageManagedNoticesScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageManagedNoticesTest.cmake)

# A tree that Visual Studio configures stages notices with the CMake it bundles, which can be
# a later release than this tree's (4.3 returns a REGEX MATCH result as a list). When that CMake
# is another executable, both notice tests also run under it; other generators register neither.
set(_ge_bundled_cmake "${CMAKE_GENERATOR_INSTANCE}/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe")
if(CMAKE_GENERATOR_INSTANCE AND EXISTS "${_ge_bundled_cmake}" AND NOT _ge_bundled_cmake STREQUAL CMAKE_COMMAND)
  foreach(_ge_notices_test IN ITEMS StageThirdPartyNotices StageManagedNotices)
    add_test(NAME ${_ge_notices_test}.CompleteTextsUnderBundledCMake
      COMMAND ${_ge_bundled_cmake}
              -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageThirdPartyNotices.cmake
              -DSOURCE=${CMAKE_SOURCE_DIR}
              -DWORK=${CMAKE_BINARY_DIR}/Tests/${_ge_notices_test}BundledCMakeScratch
              -P ${CMAKE_SOURCE_DIR}/cmake/Tests/${_ge_notices_test}Test.cmake)
  endforeach()
endif()

# The prebuilt overlay copies module binaries onto the staged packages; a file
# outside a fingerprint directory never replaces the package's authored file.
add_test(NAME OverlayEnginePackagePrebuilts.OnlyFingerprintDirectoriesOverlay
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/OverlayEnginePackagePrebuilts.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/OverlayEnginePackagePrebuiltsScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/OverlayEnginePackagePrebuiltsTest.cmake)

# The package modules beside the Editor load into it. Needs the Editor built.
get_property(_ge_prebuilt_modules GLOBAL PROPERTY GE_ENGINE_PACKAGE_PREBUILT_MODULES)
set(_ge_prebuilt_modules_file "${CMAKE_BINARY_DIR}/cmake/EnginePackagePrebuiltModules.txt")
if(TARGET Editor AND _ge_prebuilt_modules)
  list(JOIN _ge_prebuilt_modules "\n" _ge_prebuilt_modules_content)
  file(WRITE "${_ge_prebuilt_modules_file}" "${_ge_prebuilt_modules_content}\n")
  add_test(NAME EnginePackagePrebuilts.TheStagedModulesFitTheEditor
    COMMAND ${CMAKE_COMMAND}
            -DSTAMP_TOOL=$<TARGET_FILE:GePrebuiltStamp>
            -DPACKAGES_DIR=$<TARGET_FILE_DIR:Editor>/Packages
            -DMODULES_FILE=${_ge_prebuilt_modules_file}
            -DBUILT_INTERFACE=${CMAKE_BINARY_DIR}/engine-interface/EngineInterface.h
            -DSDK_INTERFACE=$<TARGET_FILE_DIR:Editor>/SDK/generated-include/EngineInterface.h
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EnginePackagePrebuiltsFitTest.cmake)
endif()

# A build of the Player or the Editor alone builds the package modules it stages
# and no others. Reads the Ninja build graph, so only a Ninja tree registers it.
if(CMAKE_GENERATOR MATCHES "Ninja" AND TARGET Player AND TARGET Editor AND _ge_prebuilt_modules)
  add_test(NAME EnginePackagePrebuilts.HostsBuildTheModulesTheyStage
    COMMAND ${CMAKE_COMMAND}
            -DNINJA=${CMAKE_MAKE_PROGRAM}
            -DBUILD_DIR=${CMAKE_BINARY_DIR}
            -DMODULES_FILE=${_ge_prebuilt_modules_file}
            -DEDITOR_SDK_FILE=$<TARGET_FILE_NAME:EditorSDK>
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StagingTargetsBuildPackagePrebuiltsTest.cmake)
endif()
if(CMAKE_GENERATOR MATCHES "Ninja" AND TARGET Editor)
  add_test(NAME EngineSdk.TheEngineVersionComesWithTheLastHeaders
    COMMAND ${CMAKE_COMMAND}
            -DNINJA=${CMAKE_MAKE_PROGRAM}
            -DBUILD_DIR=${CMAKE_BINARY_DIR}
            "-DTARGET=$<PATH:RELATIVE_PATH,$<TARGET_FILE:Editor>,${CMAKE_BINARY_DIR}>"
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EngineInterfaceStagingOrderTest.cmake)
endif()

# The prebuilt staging names the module file with the loader's rule, whatever
# name this platform's CMake gives a MODULE library. Exercised against a scratch
# module file and the built GePrebuiltStamp tool.
if(TARGET GePrebuiltStamp)
  add_test(NAME StageEnginePackagePrebuilt.StagesTheLoaderModuleFileName
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageEnginePackagePrebuilt.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/StageEnginePackagePrebuiltScratch
            -DSTAMP_TOOL=$<TARGET_FILE:GePrebuiltStamp>
            -DMODULE_PREFIX=${CMAKE_SHARED_MODULE_PREFIX}
            -DMODULE_SUFFIX=${CMAKE_SHARED_MODULE_SUFFIX}
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageEnginePackagePrebuiltTest.cmake)
endif()

# The final signing step of a macOS app refuses content staged in Contents/MacOS and
# signs the same content staged in Contents/Resources. Scratch bundles, no build.
if(APPLE)
  add_test(NAME CodesignMacAppBundle.RefusesContentInContentsMacOS
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/CodesignMacAppBundle.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/CodesignMacAppBundleScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/CodesignMacAppBundleLayoutTest.cmake)

  # MoltenVK bundle staging pairs the chosen dylib with its own driver manifest across
  # Homebrew, SDK and override layouts, and refuses an orphan library without a manifest.
  add_test(NAME StageMoltenVkAppBundle.PairsLibraryWithMatchingManifest
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/StageMoltenVkAppBundle.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/StageMoltenVkAppBundleScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/StageMoltenVkAppBundleTest.cmake)
endif()

# The vcpkg install guard is the only thing that ties a build directory to the
# dependency set its objects were compiled against; this exercises all three
# refusals against a scratch install root, without a build.
add_test(NAME VcpkgInstallGuard.RefusesSharedForeignAndChangedInstalls
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/VcpkgInstallGuard.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/VcpkgInstallGuardScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/VcpkgInstallGuardTest.cmake)

# The install stamp lets a configure skip vcpkg; this changes each input and each part of an
# installed set in a scratch tree and checks that vcpkg runs again.
add_test(NAME VcpkgInstallStamp.SkipsVcpkgOnlyWhenNothingChanged
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/VcpkgInstallStamp.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/VcpkgInstallStampScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/VcpkgInstallStampTest.cmake)

# One vcpkg install per configure, the toolchain's; this provisions a scratch checkout whose vcpkg
# fails on each call, and reads the options that the toolchain gets.
add_test(NAME VcpkgProvision.LeavesTheInstallToTheToolchain
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/Dependencies.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/VcpkgProvisionScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/VcpkgProvisionTest.cmake)

# The clone-path guard stops a configure from a path the dependency builds
# cannot take before vcpkg runs; this configures scratch projects from a path
# with a space and one without, and checks Program Files paths by string.
add_test(NAME ClonePathGuard.RefusesSpacesAndProgramFiles
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/ClonePathGuard.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/ClonePathGuardScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/ClonePathGuardTest.cmake)

# The overlay-port freshness guard reads the same status database and decides
# whether a build links a patched port or the library that preceded it; this
# exercises it against a scratch install root, without a build.
add_test(NAME OverlayPortGuard.RefusesStaleOverlayPorts
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/OverlayPortGuard.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/OverlayPortGuardScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/OverlayPortGuardTest.cmake)

# The level-of-detail caches carry the version of the simplifier library in their
# key; this installs stub packages beside a scratch vcpkg checkout and checks
# which version the build takes and which it refuses, without a build.
add_test(NAME MeshoptimizerPackage.NamesTheInstalledVersionAndRefusesAnOlderOne
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/MeshoptimizerPackage.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/MeshoptimizerPackageScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/MeshoptimizerPackageTest.cmake)

# The vcpkg pin decides which checkout a newly provisioned tree lands on, and so
# whether that tree reads the machine's binary cache at all; this exercises the
# checkout and the report against scratch git repositories, without a network.
add_test(NAME VcpkgPin.PinsAndReportsTheVcpkgCheckout
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/VcpkgPin.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/VcpkgPinScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/VcpkgPinTest.cmake)

add_test(NAME VcpkgMakeOptions.KeepsDefaultInstallPaths
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/ports/vcpkg-make/vcpkg_make_common.cmake
          -DVCPKG_DIR=${VCPKG_DIR}
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/VcpkgMakeOptionsTest.cmake)

# The nethost discovery helpers run only in a scripting build, so their script tests do too.
if(ENABLE_SCRIPTING)
# The nethost and hostfxr the build stages come from the newest installed .NET;
# this exercises the version ordering against scratch pack paths, without a build.
add_test(NAME DotnetHostVersions.NewestVersionFirst
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/DotnetHostVersions.cmake
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/DotnetHostVersionsTest.cmake)

# Distro-built .NET (Fedora, Ubuntu's source build) ships its host pack under the
# distro's RID instead of linux-x64; this lays out scratch pack trees and checks
# which RIDs the nethost search visits, without a build.
add_test(NAME DotnetLinuxHostRids.PortableThenDistroPacks
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/DotnetLinuxHostRids.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/DotnetLinuxHostRidsScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/DotnetLinuxHostRidsTest.cmake)
endif()

# The compiler vcpkg resolves is part of every package's ABI, and a configure
# the build system re-runs inherits the build system's PATH; this re-configures
# a scratch project with another compiler first on PATH and checks what a
# vcpkg-style compiler detection finds. vcpkg resolves MSVC without PATH, so
# there is nothing to hold on a Windows host.
if(NOT CMAKE_HOST_WIN32)
  add_test(NAME VcpkgHostCompiler.HoldsTheFirstConfiguresCompilers
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/VcpkgHostCompiler.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/VcpkgHostCompilerScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/VcpkgHostCompilerTest.cmake)
endif()

# The managed builds' source globs are re-checked before every build, and one
# that sees dotnet's obj/ or bin/ outputs re-runs CMake after every managed
# build; this builds a scratch project with this tree's generator against a
# scratch managed project.
add_test(NAME ManagedProjectSources.BuildOutputsDoNotRerunCMake
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/ManagedProjectSources.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/ManagedProjectSourcesScratch
          "-DGENERATOR=${CMAKE_GENERATOR}"
          "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/ManagedProjectSourcesTest.cmake)

# A rule that reads a folder must run again when a file of the folder is deleted;
# this builds a scratch project with this tree's generator through the helper that
# gives the rule that input.
add_test(NAME TrackFileList.ADeletedFileRunsTheRule
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/TrackFileList.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/TrackFileListScratch
          "-DGENERATOR=${CMAKE_GENERATOR}"
          "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/TrackFileListTest.cmake)

# The custom commands of one project run side by side, up to twice the jobs of the build. This builds a scratch project
# with this tree's generator.
if(CMAKE_GENERATOR MATCHES "Visual Studio" AND POLICY CMP0147)
  add_test(NAME ParallelCustomCommands.RunUpToTwiceTheJobs
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/ParallelCustomCommands.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/ParallelCustomCommandsScratch
            "-DGENERATOR=${CMAKE_GENERATOR}"
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/ParallelCustomCommandsTest.cmake)
endif()

# The engine-package define derivation decides what every shipped prebuilt native
# module is compiled with and stamped as; a list that differs from the one the
# editor derives makes all of them unusable. This exercises the rule and its
# dependency ordering against scratch manifests, without a build.
add_test(NAME EnginePackageDefines.DerivesTheResolverDefineList
  COMMAND ${CMAKE_COMMAND}
          -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/EnginePackageDefines.cmake
          -DWORK=${CMAKE_BINARY_DIR}/Tests/EnginePackageDefinesScratch
          -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EnginePackageDefinesTest.cmake)

# Engine.dll's export definition is regenerated before every MSVC link of it,
# and a rewritten definition relinks the 70 MB DLL; this exercises the rewrite
# rule against a scratch object set, without a build.
if(MSVC)
  add_test(NAME GenerateEngineExportsDef.RewritesOnlyAChangedDefinition
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/GenerateEngineExportsDef.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/GenerateEngineExportsDefScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/GenerateEngineExportsDefTest.cmake)

  # The symbol filters decide which exports Engine.dll keeps; this compiles a fixture
  # object with a symbol for each filter rule it can reach and checks the exact kept set,
  # without a build.
  add_test(NAME GenerateEngineExportsDef.KeepsOnlyEngineExports
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/GenerateEngineExportsDef.cmake
            -DFIXTURE=${CMAKE_SOURCE_DIR}/cmake/Tests/GenerateEngineExportsDefFixture.cpp
            -DCOMPILER=${CMAKE_CXX_COMPILER}
            -DWORK=${CMAKE_BINARY_DIR}/Tests/GenerateEngineExportsDefFilterScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/GenerateEngineExportsDefFilterTest.cmake)
endif()

# The export-all step of the shared libraries that export every symbol writes exports.def again
# after a source leaves the target; this exercises that rule against a scratch object list, without a build.
if(CMAKE_GENERATOR MATCHES "^Visual Studio")
  add_test(NAME WindowsExportAllSymbols.RewritesAStaleDefinition
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/WindowsExportAllSymbols.cmake
            -DWORK=${CMAKE_BINARY_DIR}/Tests/WindowsExportAllSymbolsScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/WindowsExportAllSymbolsTest.cmake)
endif()

# An export outside the build tree compiles the Player against the staged SDK with no vcpkg tree.
# Needs the Editor built (its SDK staged): a real configure and link, about a minute. A Mac export
# injects a prebuilt Player bundle and compiles none.
if(TARGET Editor AND (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
  add_test(NAME EngineSdk.PlayerLinksWithoutAVcpkgTree
    COMMAND ${CMAKE_COMMAND}
            -DSDK=$<TARGET_FILE_DIR:Editor>/SDK
            "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            -DCONFIG=$<CONFIG>
            -DWORK=${CMAKE_BINARY_DIR}/Tests/EngineSdkPlayerLinkScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EngineSdkPlayerLinkTest.cmake)
endif()

# Runs EngineSdkPlayerLinkTest.cmake against stub SDKs that hold a stale sibling configuration;
# needs no Editor build.
if(TARGET Editor)
  add_test(NAME EngineSdk.PlayerLinkSelectsRequestedConfig
    COMMAND ${CMAKE_COMMAND}
            -DSCRIPT=${CMAKE_SOURCE_DIR}/cmake/Tests/EngineSdkPlayerLinkTest.cmake
            -DSDK_CONFIG=${CMAKE_BINARY_DIR}/cmake/GameEngineConfig.cmake
            -DPLAYER_TEMPLATE=${CMAKE_SOURCE_DIR}/Apps/Player/GeneratedCMakeLists.txt.in
            "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DMAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            -DWORK=${CMAKE_BINARY_DIR}/Tests/EngineSdkPlayerLinkConfigScratch
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EngineSdkPlayerLinkConfigTest.cmake)
endif()

# The SDK ships to other machines, and a build depfile in it names the build tree's paths.
# Needs the Editor built (its SDK staged).
if(TARGET Editor)
  add_test(NAME EngineSdk.ShipsNoBuildDepfiles
    COMMAND ${CMAKE_COMMAND} -DSDK_DIR=$<TARGET_FILE_DIR:Editor>/SDK
            -P ${CMAKE_SOURCE_DIR}/cmake/Tests/EngineSdkDepfilesTest.cmake)
endif()

# Opt into a shader parity review against a pinned Git baseline. This is not a
# permanent no-change rule: main must remain free to improve native rendering,
# and an explicit baseline keeps squash merges from invalidating the control.
# Reports SKIPPED when the toolchain or the revision is absent.
find_package(Python3 COMPONENTS Interpreter QUIET)
set(GE_DESKTOP_SHADER_PARITY_BASELINE "" CACHE STRING
    "Git revision for optional desktop shader compatibility validation")
if(GE_DESKTOP_SHADER_PARITY_BASELINE AND Python3_Interpreter_FOUND AND GLSLC_EXECUTABLE)
  add_test(NAME DesktopSpirvParity.MatchesMain
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/desktop_spirv_parity.py
            --repo ${CMAKE_SOURCE_DIR}
            --glslc ${GLSLC_EXECUTABLE}
            --baseline ${GE_DESKTOP_SHADER_PARITY_BASELINE})
  set_tests_properties(DesktopSpirvParity.MatchesMain PROPERTIES SKIP_RETURN_CODE 125)
endif()

# Style checks of the source tree, in a checkout that has them.
include("${CMAKE_SOURCE_DIR}/Tools/CleanupGate/CleanupGateTests.cmake" OPTIONAL)

# The guides for AI agents name only components, calls, tools and files that exist, and their generated tables are
# what Tools/Docs/engine_systems.json gives.
if(Python3_Interpreter_FOUND)
  add_test(NAME AgentGuideNames
    COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/Tools/Docs/test_agent_guides.py)
  set_tests_properties(AgentGuideNames PROPERTIES TIMEOUT 60)
endif()

# The Linux container build packages the build that it configured.
if(Python3_Interpreter_FOUND)
  add_test(NAME LinuxContainerBuildScriptTests
    COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/Tools/Docker/linux-x64/test_build_in_container.py)
  set_tests_properties(LinuxContainerBuildScriptTests PROPERTIES TIMEOUT 60)
endif()

# The host cook reads and writes packages only through ShaderReflect.
if(Python3_Interpreter_FOUND AND TARGET ShaderReflect AND NOT EMSCRIPTEN)
  add_test(NAME WebShaderPackageBounds
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_shader_package_bounds.py
            --shaderpkg-dir ${CMAKE_BINARY_DIR}/Shaders
            --shader-reflect $<TARGET_FILE:ShaderReflect>)
  set_tests_properties(WebShaderPackageBounds PROPERTIES TIMEOUT 60)
endif()

# The host cook must pair WGSL with reflection from the same source profile.
if(Python3_Interpreter_FOUND AND TARGET ShaderReflect AND NOT EMSCRIPTEN)
  add_test(NAME WebBuiltinShaderMetadata
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_builtin_shader_metadata.py
            --shaderpkg-dir ${CMAKE_BINARY_DIR}/Shaders
            --shader-reflect $<TARGET_FILE:ShaderReflect>)
  set_tests_properties(WebBuiltinShaderMetadata PROPERTIES SKIP_RETURN_CODE 125 TIMEOUT 300)
endif()

# Every built-in stage a web build ships cooks to WGSL.
# Fails with exit 1 when any tool is missing on a manifest-supported host (or when only
# glslc is missing); exits 125 (SKIPPED) only when manifest.json has no hosted translators
# for this host and naga or tint is missing. PROCESSORS is the test's worker count (kMaxWorkers).
if(Python3_Interpreter_FOUND AND NOT EMSCRIPTEN)
  add_test(NAME WebBuiltinShaderWgsl
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_builtin_shader_wgsl.py)
  set_tests_properties(WebBuiltinShaderWgsl PROPERTIES SKIP_RETURN_CODE 125 TIMEOUT 300 PROCESSORS 12)
  add_test(NAME WebBuiltinShaderWgslPolicy
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_builtin_shader_wgsl_policy.py)
  set_tests_properties(WebBuiltinShaderWgslPolicy PROPERTIES TIMEOUT 30)
endif()

# Every package a web pass loads ships in the web build or has a stated reason not to.
if(Python3_Interpreter_FOUND AND NOT EMSCRIPTEN)
  add_test(NAME WebBuiltinShaderCoverage
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_builtin_shader_coverage.py)
  set_tests_properties(WebBuiltinShaderCoverage PROPERTIES TIMEOUT 60)
endif()

# A package a browser gets carries no SPIR-V for a stage it has WGSL for.
if(Python3_Interpreter_FOUND AND TARGET ShaderReflect AND NOT EMSCRIPTEN)
  add_test(NAME WebShaderPackageStrip
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/Tools/Web/test_shaderpkg_strip.py
            --shaderpkg-dir ${CMAKE_BINARY_DIR}/Shaders
            --shader-reflect $<TARGET_FILE:ShaderReflect>)
  set_tests_properties(WebShaderPackageStrip PROPERTIES SKIP_RETURN_CODE 125 TIMEOUT 120)
endif()

# On-demand fixture downloads for the skip-gated animation/import suites.
# Opt-in custom targets mirroring the Tests/Scenes Fetch* shape: hash-pinned
# archives, idempotent re-runs, extracted into the exact layout the suites
# resolve through the StageTestAssets sweep (and mirrored straight into the
# build root so no reconfigure is needed after fetching).
#
# Blender bundles (public, canonical blender.org / studio.blender.org URLs;
# CC0 / CC-BY / CC-BY-SA — attribution staged as blend-samples/LICENSES.md):
#   cmake --build --preset <preset> --target FetchBlendTestSamples
# unlocks BlendSmokeParseTests, BlendModelLoadTests, BlendActionExtractTests
# and the .blend half of BlenderToFbxRetargetTest.
#
# Two optional creatures placed by hand in Engine/Assets/Models/FBXTest/,
# Sheep.fbx and Wolf.fbx, unlock the four-legged cases of
# FbxAxisConversionTests and ModelAssetHumanoidPostLoadTests.
add_custom_target(FetchBlendTestSamples
  COMMAND ${CMAKE_COMMAND}
          -DBLEND_SAMPLES_ROOT=${CMAKE_SOURCE_DIR}/Tests/BlendSamples
          -DSTAGED_ROOT=${CMAKE_BINARY_DIR}/Tests/BlendSamples
          -DDOWNLOAD_DIR=${CMAKE_BINARY_DIR}/_fixture_downloads
          -DLICENSES_FILE=${CMAKE_CURRENT_SOURCE_DIR}/cmake/BlendSamplesLicenses.md
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchBlendSamples.cmake
  COMMENT "Fetching Blender-sample test fixtures (~94 MB on first run)"
  VERBATIM)
set_target_properties(FetchBlendTestSamples PROPERTIES FOLDER "Tests/Fixtures")

# Gate scripting-related tests behind ENABLE_SCRIPTING
if(ENABLE_SCRIPTING)

# The managed TEST FIXTURES (DomainRoutingTest, GameEngine.Scripts) are plain
# managed assemblies with no native ABI coupling, so they are built once, in one
# configuration, whatever configuration the engine is built in. This is the
# single source of truth for that choice: every fixture build, every staging
# path and — via GE_MANAGED_FIXTURE_CONFIG below — every test-side path derives
# from it, so the suites resolve their fixtures in DebugFast and Release too.
#
# The engine's own managed assemblies (CoreBridge, HotReload, Scripting.Runtime)
# are NOT fixtures: ge_add_managed_assembly builds them with
# `--configuration $<CONFIG>`, so paths into their output must use $<CONFIG> to
# name the configuration that actually produced the file.
set(GE_MANAGED_FIXTURE_CONFIG Debug)

# Stages the EntitySystemGenerator beside a test executable. CompileServerHost probes
# <EngineBinDir>/SourceGenerators for source generators, and a test that points EngineBinDir at its
# own directory compiles without the generator otherwise: components never register and generator
# diagnostics never fire. The generator is built in the native configuration ($<CONFIG>).
function(ge_stage_entity_system_generator target_name)
  add_dependencies(${target_name} EntitySystemGeneratorAssembly)
  add_custom_command(TARGET ${target_name} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
      $<TARGET_FILE_DIR:${target_name}>/SourceGenerators
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_SOURCE_DIR}/Managed/SourceGenerators/EntitySystemGenerator/bin/$<CONFIG>/netstandard2.0/EntitySystemGenerator.dll
      $<TARGET_FILE_DIR:${target_name}>/SourceGenerators/EntitySystemGenerator.dll
    COMMENT "Staging EntitySystemGenerator to ${target_name} output")
endfunction()

# Hand a suite the two configuration names, plus the header that turns them into
# fixture paths (Tests/ManagedFixturePaths.h). Every scripting-ABI suite resolves
# its managed fixtures through this and never spells a configuration itself.
function(ge_managed_fixture_paths target_name)
  # Engine/Tests carries StagedTestPaths.h, the exe-anchored StagedRoot() the
  # fixture paths resolve against.
  target_include_directories(${target_name} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/Engine/Tests)
  target_compile_definitions(${target_name} PRIVATE
    GE_BUILD_CONFIG="$<CONFIG>"
    GE_MANAGED_FIXTURE_CONFIG="${GE_MANAGED_FIXTURE_CONFIG}")
endfunction()

# Add a minimal native ABI smoke test
add_executable(AbiNativeSmokeTest
    Integration/AbiNativeSmokeTest.cpp
    Integration/ScriptManagerMainThreadTaskTests.cpp
    Integration/ScriptingAbiDomainTests.cpp
    Integration/ScriptingAbiLoggerBridgeTests.cpp
    # MainThread.Post's native half at the exports; each arm initializes and shuts down its
    # own engine.
    Integration/MainThreadPostTests.cpp
    ${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
)
find_package(GTest REQUIRED)
target_link_libraries(AbiNativeSmokeTest PRIVATE Engine GameEngine.Native FileSystemTestSupport GTest::gtest GTest::gtest_main)
# EngineLogCapture.h and TestTempDir.h.
target_include_directories(AbiNativeSmokeTest PRIVATE ${CMAKE_SOURCE_DIR}/Engine/Tests ${CMAKE_SOURCE_DIR}/Tests)
ge_managed_fixture_paths(AbiNativeSmokeTest)
ge_set_output_tests(AbiNativeSmokeTest)
ge_stage_runtime_dependencies(AbiNativeSmokeTest)
add_test(NAME AbiNativeSmokeTest COMMAND $<TARGET_FILE:AbiNativeSmokeTest>)
set_tests_properties(AbiNativeSmokeTest PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)
if(TARGET StageTestAssets)
  add_dependencies(AbiNativeSmokeTest StageTestAssets)
endif()

# The generated native binding of the binding generators' fixture script API
# (Tools/ComponentScanner/Tests/Fixtures/Bindings), generated by this build's scanner and called
# through its table: the argument checks, the thread rules, the hash refusal, the last error.
if(TARGET EngineScriptBindings)
  set(_ge_probe_binding_dir "${CMAKE_CURRENT_BINARY_DIR}/ScriptBindings/generated")
  set(_ge_probe_fixture "${CMAKE_SOURCE_DIR}/Tools/ComponentScanner/Tests/Fixtures/Bindings/Good")
  add_custom_command(
    OUTPUT "${_ge_probe_binding_dir}/Probe.script.gen.cpp" "${_ge_probe_binding_dir}/Probe.script.gen.h"
    COMMAND ComponentScanner --api-modules "${_ge_probe_fixture}" --emit-api "${_ge_probe_binding_dir}/api"
            --emit-native "${_ge_probe_binding_dir}"
    DEPENDS "${_ge_probe_fixture}/Probe/Include/Probe/ProbeScriptApi.h" ComponentScanner
    COMMENT "Generating the native binding of the binding fixture"
    VERBATIM)
  # The layout pins of the component mirror fixture (Tools/ComponentScanner/Tests/Fixtures/Components):
  # compiling them proves every size, offset and enum value its C# mirrors take, which
  # Managed/BindingTests compiles and reads.
  set(_ge_mirror_fixture "${CMAKE_SOURCE_DIR}/Tools/ComponentScanner/Tests/Fixtures/Components/Good")
  set(_ge_mirror_pins "${_ge_probe_binding_dir}/mirrors/Components.layout.gen.cpp")
  file(GLOB_RECURSE _ge_mirror_fixture_headers CONFIGURE_DEPENDS "${_ge_mirror_fixture}/*.h")
  ge_track_file_list(_ge_mirror_fixture_headers component-mirror-fixture)
  add_custom_command(
    OUTPUT "${_ge_mirror_pins}"
    COMMAND ComponentScanner --api-modules "${_ge_mirror_fixture}/Modules" --api-components "${_ge_mirror_fixture}/Components"
            --emit-api "${_ge_probe_binding_dir}/mirrors/api" --emit-native "${_ge_probe_binding_dir}/mirrors"
    DEPENDS ${_ge_mirror_fixture_headers} ComponentScanner
    COMMENT "Generating the layout pins of the component mirror fixture"
    VERBATIM)
  add_executable(ScriptBindingTests
    ScriptBindings/ScriptBindingTests.cpp
    ScriptBindings/ProbeScriptApi.cpp
    ScriptBindings/ProbeBinding.cpp
    "${_ge_probe_binding_dir}/Probe.script.gen.h"
    "${_ge_mirror_pins}"
    ${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp)
  set_source_files_properties("${_ge_probe_binding_dir}/Probe.script.gen.h" PROPERTIES GENERATED TRUE)
  # ProbeBinding.cpp includes the generated unit, which is compiled there and nowhere else.
  set_source_files_properties(ScriptBindings/ProbeBinding.cpp PROPERTIES
    OBJECT_DEPENDS "${_ge_probe_binding_dir}/Probe.script.gen.cpp")
  target_include_directories(ScriptBindingTests PRIVATE
    "${_ge_probe_fixture}/Probe/Include"
    "${_ge_mirror_fixture}"
    "${_ge_mirror_fixture}/Modules/FixtureShapes/Include"
    "${_ge_probe_binding_dir}"
    "${CMAKE_SOURCE_DIR}/Engine/Source")
  # The probe's GE_Probe_GetInterface is defined here, as the generated units of the engine are in
  # GameEngine.Native.
  target_compile_definitions(ScriptBindingTests PRIVATE GE_SCRIPTING_BUILD)
  target_link_libraries(ScriptBindingTests PRIVATE Engine EngineScriptBindings GTest::gtest GTest::gtest_main)
  ge_set_output_tests(ScriptBindingTests)
  ge_stage_runtime_dependencies(ScriptBindingTests)
  add_test(NAME ScriptBindingTests COMMAND $<TARGET_FILE:ScriptBindingTests>)
  set_tests_properties(ScriptBindingTests PROPERTIES WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
  if(TARGET StageTestAssets)
    add_dependencies(ScriptBindingTests StageTestAssets)
  endif()
endif()

# Scripting ABI Integration Tests (GTest)
add_executable(ScriptingAbiIntegrationTests
    Integration/ScriptingAbiPackageTest.cpp
    Integration/ScriptingAbiDomainTests.cpp
    Integration/ScriptingAbiAdditionalTests.cpp
    Integration/ScriptingAbiCapabilityTests.cpp
    Integration/ScriptingAbiPerfTests.cpp
    Integration/ScriptingAbiPerfCountersTests.cpp
    Integration/ScriptingAbiInvokeByNamePerfTests.cpp
    Integration/ScriptingAbiMultiDomainIsolationTests.cpp
    Integration/ScriptingAbiTokenPathTests.cpp
    Integration/ScriptingAbiEditorDomainTests.cpp
    ScriptingAbi/HotReloadRobustnessTests.cpp
    ScriptingAbi/ReloadPipelineStressTests.cpp
    ScriptingAbi/NegativeCallbackTests.cpp
    ScriptingAbi/ScriptingAbiCapabilitiesMaskTests.cpp
    Integration/ScriptingAbiNativeHotReloadFlowTests.cpp
    Integration/ScriptingAbiHotReloadMetricsTests.cpp
    Integration/ScriptingAbiAbiHandshakeTests.cpp
    Integration/ScriptingAbiTokenEnforcementTests.cpp
    Integration/ScriptingAbiNegativeQueryExportTests.cpp
    Integration/ScriptingAbiTokenCachePurgeTests.cpp
    Integration/ScriptingAbiDiagnosticsSubscriptionTests.cpp
    Integration/ScriptingAbiGuardrailTests.cpp
    Integration/ScriptingAbiDomainUnloadCallbackTests.cpp
    Integration/ScriptingAbiUiTypeOwnerTests.cpp
    Integration/ScriptingAbiInputActionTests.cpp
    Integration/ScriptingAbiPathMaskTests.cpp
    Integration/ScriptingAbiPrefabSpawnTests.cpp
    Integration/ScriptingAbiResultParityTests.cpp
    Integration/ScriptingAbiAnimatorTimeTests.cpp
    # Opening a project loads its C# scripts and applies the kept components (#4050).
    Integration/ProjectScriptsOnOpenTests.cpp
    # The unity-import package's converter assembly on the engine's CoreCLR,
    # through the hosting seam the import modal calls (an EditorSDK TU, which
    # needs only Engine).
    Integration/UnityImportHostedConverterTests.cpp
    ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Editor/Assets/UnityImportHostedConverter.cpp
    ${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
)

find_package(GTest REQUIRED)

target_link_libraries(ScriptingAbiIntegrationTests PRIVATE Engine GameEngine.Native GTest::gtest GTest::gtest_main)
# Several test TUs define identical file-scope helpers (ReadAllFile, FindDomainRouting,
# etc.); unity-glue collides them. Disable unity for this target. With unity off,
# pre-existing warnings (C4100 unused-param, C4505 unused-static) surface; suppress
# them for this build-only test target (not engine code).
set_target_properties(ScriptingAbiIntegrationTests PROPERTIES UNITY_BUILD OFF)
if(MSVC)
    target_compile_options(ScriptingAbiIntegrationTests PRIVATE /wd4100 /wd4505)
endif()
target_include_directories(ScriptingAbiIntegrationTests PRIVATE ${CMAKE_SOURCE_DIR}/Apps/Editor/Include)
target_compile_definitions(ScriptingAbiIntegrationTests PRIVATE GE_REPO_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# ProjectScriptsOnOpenTests compile C# components through the compile server.
ge_stage_entity_system_generator(ScriptingAbiIntegrationTests)
ge_managed_fixture_paths(ScriptingAbiIntegrationTests)
ge_set_output_tests(ScriptingAbiIntegrationTests)
# The converter assembly the unity-import package vendors lives in the shared
# pruned TestData/Packages mirror.
ge_stage_test_directory(ScriptingAbiIntegrationTests
  "${CMAKE_SOURCE_DIR}/Packages"
  "TestData/Packages")
# ProjectScriptsOnOpenTests compile through the compile server staged beside this suite.
if(TARGET StageTestCompileServerHost)
  add_dependencies(ScriptingAbiIntegrationTests StageTestCompileServerHost)
endif()
ge_stage_runtime_dependencies(ScriptingAbiIntegrationTests)
if(TARGET StageTestAssets)
  add_dependencies(ScriptingAbiIntegrationTests StageTestAssets)
endif()

# GameEngine.Native.dll is an import of every executable here, so ge_stage_runtime_dependencies
# stages it; the managed set comes from StageCoreBridgeAndHotReload below.
find_program(DOTNET_EXECUTABLE dotnet REQUIRED)


# Option to disable managed HotReload/CoreBridge during test builds
option(BUILD_MANAGED_HOTRELOAD "Build managed HotReload/CoreBridge before tests" OFF)

if(BUILD_MANAGED_HOTRELOAD)

# Build managed HotReload/CoreBridge (and CompileServerHost) via central managed targets
find_program(DOTNET_EXECUTABLE dotnet REQUIRED)
add_custom_target(BuildManagedHotReload ALL
	COMMENT "Ensuring HotReload/CoreBridge/CompileServerHost managed projects are built")

# Reuse the top-level managed build targets instead of invoking dotnet build again
if(TARGET HotReloadAssembly)
	add_dependencies(BuildManagedHotReload HotReloadAssembly)
endif()
if(TARGET CoreBridgeAssembly)
	add_dependencies(BuildManagedHotReload CoreBridgeAssembly)
endif()
if(TARGET CompileServerHost)
	add_dependencies(BuildManagedHotReload CompileServerHost)
endif()
# Make Roslyn generator outputs visible in build tree (Debug)
if(WIN32)
  add_custom_command(TARGET BuildManagedHotReload POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      ${CMAKE_SOURCE_DIR}/Managed/CoreBridge/obj/Generated/GameEngine.InteropGenerator/GameEngine.InteropGenerator.Generator
      ${CMAKE_BINARY_DIR}/ManagedGenerated/CoreBridge
    COMMENT "Copying CoreBridge generated sources to build folder for inspection (Debug)")
endif()

add_dependencies(ScriptingAbiIntegrationTests BuildManagedHotReload)

# Copy managed artifacts next to the test exe (Debug/Release)
  # Copy entire HotReload output dir so all dependent assemblies are available next to the test exe
  add_custom_command(TARGET ScriptingAbiIntegrationTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
      ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0
      $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>)
if(WIN32)
  add_custom_command(TARGET ScriptingAbiIntegrationTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.dll
      $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.HotReload.dll)
  add_custom_command(TARGET ScriptingAbiIntegrationTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.runtimeconfig.json
      $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.HotReload.runtimeconfig.json)
  add_custom_command(TARGET ScriptingAbiIntegrationTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.deps.json
      $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.HotReload.deps.json)


  add_custom_command(TARGET ScriptingAbiIntegrationTests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_SOURCE_DIR}/Managed/CoreBridge/bin/$<CONFIG>/net10.0/GameEngine.CoreBridge.dll
      $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.CoreBridge.dll)
endif()

# Build DomainRoutingTest managed assembly and copy next to test exe
endif()

# Ensure dotnet is available for DomainRoutingTest even when HotReload build is disabled
if(NOT DOTNET_EXECUTABLE)
  find_program(DOTNET_EXECUTABLE dotnet REQUIRED)
endif()

add_custom_target(BuildDomainRoutingTest ALL
  COMMAND ${DOTNET_EXECUTABLE} build ${CMAKE_SOURCE_DIR}/Tests/ManagedTestAssemblies/DomainRoutingTest/DomainRoutingTest.csproj -c ${GE_MANAGED_FIXTURE_CONFIG}
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  COMMENT "Building DomainRoutingTest managed test assembly")
add_dependencies(ScriptingAbiIntegrationTests BuildDomainRoutingTest)
# Copy DomainRoutingTest outputs into the build tree in locations expected by tests.
# The fixture's own bin/<config> segment is the fixture configuration; the
# bin/<config> that names the staged native tree is $<CONFIG>. The tests build
# the same two-token path from GE_MANAGED_FIXTURE_CONFIG and GE_BUILD_CONFIG.
set(_ge_domain_routing_dll
  ${CMAKE_SOURCE_DIR}/Tests/ManagedTestAssemblies/DomainRoutingTest/bin/${GE_MANAGED_FIXTURE_CONFIG}/net10.0/DomainRoutingTest.dll)
set(_ge_domain_routing_reldir
  Tests/ManagedTestAssemblies/DomainRoutingTest/bin/${GE_MANAGED_FIXTURE_CONFIG}/net10.0)
add_custom_target(CopyDomainRoutingTest ALL
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${_ge_domain_routing_dll}
    ${CMAKE_BINARY_DIR}/DomainRoutingTest.dll
  COMMAND ${CMAKE_COMMAND} -E make_directory
    ${CMAKE_BINARY_DIR}/${_ge_domain_routing_reldir}
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${_ge_domain_routing_dll}
    ${CMAKE_BINARY_DIR}/${_ge_domain_routing_reldir}/DomainRoutingTest.dll
  # Also stage under bin/<config> so tests that run with CWD=bin/<config> can find it via current_path()
  COMMAND ${CMAKE_COMMAND} -E make_directory
    ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/${_ge_domain_routing_reldir}
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${_ge_domain_routing_dll}
    ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/${_ge_domain_routing_reldir}/DomainRoutingTest.dll
  COMMENT "Copying DomainRoutingTest.dll to expected test path, build root, and bin/<config> path")
add_dependencies(CopyDomainRoutingTest BuildDomainRoutingTest)
add_dependencies(ScriptingAbiIntegrationTests CopyDomainRoutingTest)

# Build the default Scripts assembly via the ScriptManager auto-generated project and
# stage it where tests expect it when CWD=bin/<config>. The project is EMITTED by the
# engine at first run, so the helper script skips cleanly in fresh worktrees where it
# does not exist yet instead of failing the whole test build.
add_custom_target(BuildScriptsAssembly ALL
  COMMAND ${CMAKE_COMMAND}
    -DDOTNET_EXE=${DOTNET_EXECUTABLE}
    -DSCRIPTS_DIR=${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ScriptAssemblies
    -DCONFIG=${GE_MANAGED_FIXTURE_CONFIG}
    -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/BuildAndStageScriptsAssembly.cmake
  COMMENT "Building + staging GameEngine.Scripts (skips when the emitted project is absent)")
add_dependencies(ScriptingAbiIntegrationTests BuildScriptsAssembly)

include(${CMAKE_SOURCE_DIR}/cmake/ScriptSurfaceAssemblies.cmake)
set(_ge_script_surface_copies)
foreach(_ge_surface_dir IN LISTS GE_SCRIPT_SURFACE_MANAGED_DIRS)
  list(APPEND _ge_script_surface_copies
    COMMAND ${CMAKE_COMMAND} -E copy_directory_if_different
      ${CMAKE_SOURCE_DIR}/Managed/${_ge_surface_dir}/bin/$<CONFIG>
      $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>)
endforeach()

# Stage CoreBridge and HotReload near the test exe and ScriptAssemblies for robust resolution
add_custom_target(StageCoreBridgeAndHotReload ALL
  # Next to test exe (Editor/CoreBridge resolution)
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/CoreBridge/bin/$<CONFIG>/net10.0/GameEngine.CoreBridge.dll
    ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/GameEngine.CoreBridge.dll

  # Under ScriptAssemblies/<config>/net10.0 for ScriptAssemblies-based probing
  COMMAND ${CMAKE_COMMAND} -E make_directory
    ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ScriptAssemblies/${GE_MANAGED_FIXTURE_CONFIG}/net10.0
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/CoreBridge/bin/$<CONFIG>/net10.0/GameEngine.CoreBridge.dll
    ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/ScriptAssemblies/${GE_MANAGED_FIXTURE_CONFIG}/net10.0/GameEngine.CoreBridge.dll
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.dll
    ${CMAKE_BINARY_DIR}/bin/$<CONFIG>/GameEngine.HotReload.dll

  # Into the test exe directory itself (bin/<config>/Tests): PathResolver anchors
  # CoreBridge/HotReload/runtimeconfig resolution to the EXECUTABLE directory, and
  # EnsureSharedAssembliesInDefault + the CoreBridge Default-ALC resolver probe the
  # same directory for the shared managed set. Without these copies, CLR hosting in
  # ScriptingAbiIntegrationTests fails in fresh worktrees.
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/CoreBridge/bin/$<CONFIG>/net10.0/GameEngine.CoreBridge.dll
    $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.CoreBridge.dll
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.dll
    $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.HotReload.dll
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.runtimeconfig.json
    $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.HotReload.runtimeconfig.json
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    ${CMAKE_SOURCE_DIR}/Managed/HotReload/bin/$<CONFIG>/net10.0/GameEngine.HotReload.deps.json
    $<TARGET_FILE_DIR:ScriptingAbiIntegrationTests>/GameEngine.HotReload.deps.json
  # The assemblies a game's scripts compile against, the editor's set
  # (cmake/ScriptSurfaceAssemblies.cmake): ProjectScriptsOnOpenTests compiles
  # committed samples here.
  ${_ge_script_surface_copies}
  COMMENT "Staging CoreBridge and HotReload near test exe, test exe dir, and under ScriptAssemblies")
# This target only copies; the assemblies it copies are produced by the managed
# targets below. Without these edges a fresh worktree fails the copy outright
# (MSB8066) because nothing has run `dotnet build` yet.
foreach(_ge_staged_assembly CoreBridgeAssembly HotReloadAssembly ${GE_SCRIPT_SURFACE_ASSEMBLY_TARGETS})
  if(TARGET ${_ge_staged_assembly})
    add_dependencies(StageCoreBridgeAndHotReload ${_ge_staged_assembly})
  endif()
endforeach()
# If we built managed hotreload/corebridge, stage after that; otherwise just stage from existing outputs
if (TARGET BuildManagedHotReload)
  add_dependencies(StageCoreBridgeAndHotReload BuildManagedHotReload)
endif()
add_dependencies(ScriptingAbiIntegrationTests StageCoreBridgeAndHotReload)
# Its tests of a project open start the bridge.
if(TARGET EngineScriptManagerSyncHotReloadTests)
  add_dependencies(EngineScriptManagerSyncHotReloadTests StageCoreBridgeAndHotReload)
endif()

# AbiNativeSmokeTest compiles ScriptingAbiDomainTests.cpp too, so it needs
# the same managed fixtures and the same staged CLR-hosting set as the larger
# suite. Both executables share bin/<config>/Tests, so the staging above already
# lands next to this one; only the ordering edges were missing.
add_dependencies(AbiNativeSmokeTest
  BuildDomainRoutingTest
  CopyDomainRoutingTest
  BuildScriptsAssembly
  StageCoreBridgeAndHotReload)


# Register tests with CTest, run from build root so relative paths are consistent
add_test(NAME ScriptingAbiIntegrationTests COMMAND $<TARGET_FILE:ScriptingAbiIntegrationTests>)
set_tests_properties(ScriptingAbiIntegrationTests PROPERTIES
  TIMEOUT 300
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

endif() # ENABLE_SCRIPTING


if(WIN32 AND ENABLE_SCRIPTING)

  # Editor IoL + HotReload tests:
  # - WindowsEditorHotReload: runs Editor.exe directly and verifies that
  #   InitializeOnLoad Boot() is called on initial load and after hot reload.
  # - LinuxEditorIoL_Docker: optional Docker-backed Linux Editor IoL harness;
  #   skipped cleanly when Docker is not available or not running.
  add_executable(EditorIoLHotReloadTests
    Integration/EditorIoLHotReloadTests.cpp
  )

  target_link_libraries(EditorIoLHotReloadTests PRIVATE Engine GameEngine.Native GTest::gtest GTest::gtest_main)

  # Output layout: bin/<Config>/Tests
  ge_set_output_tests(EditorIoLHotReloadTests)
  ge_stage_runtime_dependencies(EditorIoLHotReloadTests)
	
	  # Register separate CTest entries for the Windows and Linux (Docker) IoL
	  # scenarios, while keeping a shared executable and gtest suite. Both test
	  # names share the common "EditorIoLHotReloadTests" prefix so existing
	  # workflows like `ctest -R EditorIoLHotReloadTests` continue to run both.
	  add_test(NAME EditorIoLHotReloadTests.Windows
	    COMMAND $<TARGET_FILE:EditorIoLHotReloadTests>
	            --gtest_filter=EditorIoL.WindowsEditorHotReload)
	  set_tests_properties(EditorIoLHotReloadTests.Windows PROPERTIES
	    TIMEOUT 600
	    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
	  )
	
	  add_test(NAME EditorIoLHotReloadTests.LinuxDocker
	    COMMAND $<TARGET_FILE:EditorIoLHotReloadTests>
	            --gtest_filter=EditorIoL.LinuxEditorIoL_Docker)
	  set_tests_properties(EditorIoLHotReloadTests.LinuxDocker PROPERTIES
	    TIMEOUT 600
	    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
	  )

endif()

# Hot Reload Demonstration executable
add_executable(HotReloadDemo HotReloadDemonstration.cpp)

# Find Google Test
find_package(GTest REQUIRED)

# Paths + Settings API smoke tests (gtest)
add_executable(PathsAndSettingsTests
  PathsAndSettingsTests.cpp
  ${CMAKE_SOURCE_DIR}/Engine/Source/HotReloadNativeStubs.cpp
)
# Stubs provide local no-op defs for Engine's GE_* ScriptingABI references
# (see HotReloadNativeStubs.cpp). /wd4273 silences the dllimport-vs-definition warning.
set_source_files_properties(${CMAKE_SOURCE_DIR}/Engine/Source/HotReloadNativeStubs.cpp
  TARGET_DIRECTORY PathsAndSettingsTests
  PROPERTIES COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/wd4273>")
target_link_libraries(PathsAndSettingsTests PRIVATE Engine FileSystemTestSupport GTest::gtest GTest::gtest_main)
target_include_directories(PathsAndSettingsTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Ocean/Source # OceanShader/OceanShaderDirectory.h
  # Rendering/Sky/SkyRenderer.h supplies the sky art's install-relative path constant,
  # which the moon-texture anchoring test pins. Headers only — no extra link edge.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Include
)
ge_set_output_tests(PathsAndSettingsTests)
ge_stage_runtime_dependencies(PathsAndSettingsTests)
# Stage the sky art next to this test exe exactly as the Editor and Player stage it, so the
# moon-texture test asserts a file that a staging rule actually produced. Without a staged
# copy the test could only check string composition, and deleting a staging rule would leave
# it green.
ge_stage_test_asset(PathsAndSettingsTests
  "${CMAKE_SOURCE_DIR}/Engine/Assets/Textures/Sky/MoonPhases/moon_full.png"
  "Assets/Textures/Sky/MoonPhases/moon_full.png")
add_test(NAME PathsAndSettingsTests COMMAND $<TARGET_FILE:PathsAndSettingsTests>)
set_tests_properties(PathsAndSettingsTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# Editor startup asset seeding/refresh helpers (pure std::filesystem, no Engine
# dependency — Types is header-only) — compiled directly from the editor source tree.
add_executable(BuiltinAssetSyncTests
  BuiltinAssetSyncTests.cpp
  ${CMAKE_SOURCE_DIR}/Apps/Editor/Source/Startup/BuiltinAssetSync.cpp
)
target_link_libraries(BuiltinAssetSyncTests PRIVATE GTest::gtest GTest::gtest_main)
target_include_directories(BuiltinAssetSyncTests PRIVATE
  ${CMAKE_SOURCE_DIR}/Apps/Editor/Source
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include
)
ge_set_output_tests(BuiltinAssetSyncTests)
add_test(NAME BuiltinAssetSyncTests COMMAND $<TARGET_FILE:BuiltinAssetSyncTests>)
set_tests_properties(BuiltinAssetSyncTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# Game release packaging and filesystem output promotion contracts.
find_package(Python3 3.10 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME GamePublishingTests
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/Tests/GamePublishingTests.py")
  # The conversion of the scenes and prefabs of an older project.
  add_test(NAME ProjectConversionTests
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/Tests/ProjectConversionTests.py")
  # Files that link on macOS and not on Windows, on a small build folder.
  add_test(NAME MissingTemplateIncludesTests
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/Tests/MissingTemplateIncludesTests.py")
endif()
add_executable(BuildOutputPromotionTests
  BuildOutputPromotionTests.cpp
  BuildDirectoryCopyTests.cpp
  ExportOutputFolderTests.cpp
  ${CMAKE_SOURCE_DIR}/Engine/Source/Engine/Build/OutputPromotion.cpp
  ${CMAKE_SOURCE_DIR}/Engine/Source/Engine/Build/DirectoryCopy.cpp
)
target_include_directories(BuildOutputPromotionTests PRIVATE "${CMAKE_SOURCE_DIR}/Engine/Include")
target_compile_features(BuildOutputPromotionTests PRIVATE cxx_std_20)
find_package(nlohmann_json CONFIG REQUIRED)
target_link_libraries(BuildOutputPromotionTests PRIVATE
  GTest::gtest GTest::gtest_main FileSystemObjects Logger nlohmann_json::nlohmann_json)
ge_set_output_tests(BuildOutputPromotionTests)
ge_stage_runtime_dependencies(BuildOutputPromotionTests)
add_test(NAME BuildOutputPromotionTests COMMAND $<TARGET_FILE:BuildOutputPromotionTests>)
set_tests_properties(BuildOutputPromotionTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

if(WIN32)
  # The fault report of a test process (TestProcessFaultReport_Win32.cpp, cmake/TestProcessFaultReport.cmake).
  add_executable(TestProcessFaultReportTests TestProcessFaultReportTests.cpp)
  # dbghelp: the tests read the exception stream of a dump.
  target_link_libraries(TestProcessFaultReportTests PRIVATE Engine GTest::gtest GTest::gtest_main dbghelp)
  ge_set_output_tests(TestProcessFaultReportTests)
  ge_stage_runtime_dependencies(TestProcessFaultReportTests)
  add_test(NAME TestProcessFaultReportTests COMMAND $<TARGET_FILE:TestProcessFaultReportTests>)

  # The child that TestProcessFaultReportTests starts: each of its tests ends the process on a fault, so it is never
  # registered as a test. It links Logger and no engine library, the smallest closure that gets the report.
  add_executable(FaultReportProbe FaultReportProbe.cpp)
  target_link_libraries(FaultReportProbe PRIVATE Logger GTest::gtest GTest::gtest_main)
  ge_set_output_tests(FaultReportProbe)
  add_dependencies(TestProcessFaultReportTests FaultReportProbe)
endif()

# Physics smoke tests (Jolt backend): validates basic gravity + collisions.
add_executable(PhysicsSmokeTests
  PhysicsSmokeTests.cpp
  PhysicsContactEventTests.cpp
  PhysicsOnEnginePoolTests.cpp
  ProcessThreadCount.cpp
  PhysicsBodyGoneTests.cpp
  PhysicsChildSizeTests.cpp
)
# Modules are OBJECT libs aggregated into Engine.dll; link Engine to resolve
# module symbols via the import lib. See GenerationalVector/Tests for the same
# fix pattern after Phase 1's STATIC→OBJECT module conversion.
target_link_libraries(PhysicsSmokeTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(PhysicsSmokeTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Tests
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/PhysicsECS/Source # ProceduralMeshCollidersInternal.h
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source # Ground/GroundPoints.h
)
# The removal hooks must never resolve a sibling component off the dying entity
# (self-deadlock on worldMutex); that shape is asserted against the sources.
target_compile_definitions(PhysicsSmokeTests PRIVATE
  GE_REPO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
ge_set_output_tests(PhysicsSmokeTests)
ge_stage_runtime_dependencies(PhysicsSmokeTests)
add_test(NAME PhysicsSmokeTests COMMAND $<TARGET_FILE:PhysicsSmokeTests>)
set_tests_properties(PhysicsSmokeTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

if(GE_PHYSICS_BACKEND_JOLT)
  add_executable(PhysicsBoxOverlapTests PhysicsBoxOverlapTests.cpp)
  target_link_libraries(PhysicsBoxOverlapTests PRIVATE Engine GTest::gtest)
  ge_set_output_tests(PhysicsBoxOverlapTests)
  ge_stage_runtime_dependencies(PhysicsBoxOverlapTests)
  add_test(NAME PhysicsBoxOverlapTests COMMAND $<TARGET_FILE:PhysicsBoxOverlapTests>)
  set_tests_properties(PhysicsBoxOverlapTests PROPERTIES WORKING_DIRECTORY ${CMAKE_BINARY_DIR})

  add_executable(PhysicsRayCastTests PhysicsRayCastTests.cpp)
  target_link_libraries(PhysicsRayCastTests PRIVATE Engine GTest::gtest)
  ge_set_output_tests(PhysicsRayCastTests)
  ge_stage_runtime_dependencies(PhysicsRayCastTests)
  add_test(NAME PhysicsRayCastTests COMMAND $<TARGET_FILE:PhysicsRayCastTests>)
  set_tests_properties(PhysicsRayCastTests PROPERTIES WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
endif()

add_executable(CharacterControllerTests
  CharacterControllerTests.cpp
  CharacterOnMovingGroundTests.cpp
  CharacterStairsTests.cpp
  CharacterStandStillTests.cpp
  PendingGroundTests.cpp
  PoseInAStepTests.cpp
  PressedCharacterTests.cpp
)
target_link_libraries(CharacterControllerTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(CharacterControllerTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Tests
  ${CMAKE_SOURCE_DIR}/Engine/Modules/PhysicsECS/Source # PendingGroundList.h
)
ge_set_output_tests(CharacterControllerTests)
ge_stage_runtime_dependencies(CharacterControllerTests)
add_test(NAME CharacterControllerTests COMMAND $<TARGET_FILE:CharacterControllerTests>)
set_tests_properties(CharacterControllerTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# The GPU surface-rule evaluator, lifted VERBATIM out of the shipped shader at build time and
# compiled into TerrainRegionBakeTests as C++ (through CBTTerrain's GlslShim.h), so the CPU/GPU
# parity gate executes the shader's own source rather than a copy that can drift. Three blocks,
# because what sits between the second and third is GLSL-only — the row/condition SSBO
# declarations — and the host supplies its own stand-ins there. A missing or reordered marker is a
# hard error in the extraction step: extracting nothing would leave the gate passing with no
# shader in it.
set(_GE_SURFACE_RULES_GLSL
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT/terrain_surface_rules.glsl)
set(_GE_EXTRACT_SHADER_BLOCK
  ${CMAKE_SOURCE_DIR}/cmake/ExtractShaderBlock.cmake)
set(_GE_SURFACE_RULE_MARKERS TYPES MATH ROWS)
set(_GE_SURFACE_RULE_NAMES   Types Math Rows)
set(_GE_SURFACE_RULE_HEADERS "")
list(LENGTH _GE_SURFACE_RULE_MARKERS _GE_SURFACE_RULE_COUNT)
math(EXPR _GE_SURFACE_RULE_LAST "${_GE_SURFACE_RULE_COUNT} - 1")
foreach(_i RANGE ${_GE_SURFACE_RULE_LAST})
  list(GET _GE_SURFACE_RULE_MARKERS ${_i} _marker)
  list(GET _GE_SURFACE_RULE_NAMES ${_i} _name)
  set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/TerrainSurfaceRule${_name}Extracted.h)
  add_custom_command(
    OUTPUT ${_out}
    COMMAND ${CMAKE_COMMAND} -DSRC=${_GE_SURFACE_RULES_GLSL}
                             -DOUT=${_out}
                             "-DBEGIN_MARKER=// GE_SURFACE_RULE_${_marker}_BEGIN"
                             "-DEND_MARKER=// GE_SURFACE_RULE_${_marker}_END"
                             -P ${_GE_EXTRACT_SHADER_BLOCK}
    DEPENDS ${_GE_SURFACE_RULES_GLSL} ${_GE_EXTRACT_SHADER_BLOCK}
    COMMENT "Extracting the ${_marker} block from terrain_surface_rules.glsl"
    VERBATIM)
  list(APPEND _GE_SURFACE_RULE_HEADERS ${_out})
endforeach()

# Terrain region-bake parity: region-scoped modifier re-bakes must match a
# fresh full bake bit-exactly (heightfield, splatmap, normalmap).
# DirtyRegionLogTests: per-consumer dirty-region journal semantics (cursors,
# overflow coalescing, CreateTerrain seeding).
add_executable(TerrainRegionBakeTests
  ${_GE_SURFACE_RULE_HEADERS}
  TerrainRegionBakeTests.cpp
  # A build check: the bake inputs' header keeps the modifier system's header out.
  ModifierBakeInputsHeaderTests.cpp
  # Helpers the target's terrain test files share: the planet layer oracle and the profiler frame read.
  TerrainTestHelpers.h
  TerrainTestHelpers.cpp
  # The modifier bake output pins: an output change bumps the bake version.
  TerrainBakeOutputPinTests.cpp
  # Terrain modifiers and the colour map far from the origin: a scene moved by whole sectors bakes the same bytes.
  TerrainModifierFarFromOriginTests.cpp
  # A large plane centered on the origin: a modifier near its far edge bakes within 1 mm of its entity.
  TerrainLargePlaneBakeTests.cpp
  # A terrain modifier on a planet: its frame from the exact position and center, a move under one 32-bit step.
  TerrainModifierPlanetFrameTests.cpp
  # The terrain colour map: the compose of its writers, the grass's ground write, the colour zones.
  TerrainColorMapTests.cpp
  # Raw .r16/.r32 heightmaps: the grid their import settings declare, and the refusal that
  # names the fix when the file cannot be read on any grid.
  RawHeightmapTests.cpp
  TerrainGrassRegionTests.cpp
  # Spline-driven modifiers: Shape::Spline resolution + bounds, the spline
  # extraction -> modifier gather schedule edge, and the spline-scene change gate.
  TerrainSplineModifierTests.cpp
  # The ground an edit of a modifier bakes: only what changed, and equal to a full bake.
  TerrainGroundEditScene.h
  TerrainGroundEditScene.cpp
  TerrainGroundEditTests.cpp
  # Flatten walls: the steepest wall a flatten volume makes on the ground before it, and the fix the Editor shows.
  TerrainFlattenWallTests.cpp
  # Modifier volumes (design §2a): effect stack ordering, spline path-vs-area, the
  # inward feather / master weight, and the sphere guards.
  TerrainModifierVolumeTests.cpp
  # A terrain's modifier stack (CollectTerrainModifierStack) against the bake's own order and reach.
  TerrainModifierStackTests.cpp
  # A Displace noise's Feature Size in meters: one wavelength at any Samples Per Meter, size and tile size.
  TerrainNoiseFeatureSizeTests.cpp
  # A flatten on a closed spline area: the harmonic fill of its rim, each road's grade at its opening.
  TerrainAreaFlattenSurfaceTests.cpp
  # Pooled flattens: the per-station route heights a SplinePath volume feeds a
  # pooled flatten, the Average blend's pool, the ground claim masked PER MEMBER
  # in every blend mode, and the contracts around them (a claim writes no
  # height; claims combine by max). Emits the offline twin's parity fixture.
  TerrainFlattenPoolTests.cpp
  # The route's segment grid against the station scan, bit for bit, and the streamed-tile
  # height bake's bytes pinned for a route, a polygon area and noise across a tile border.
  TerrainStreamedBakeParityTests.cpp
  # The GPU height bake's refusal report: the reason and the volume that keep a bake on the CPU.
  TerrainGpuBakeRefusalTests.cpp
  # Surface rules (F10 S2): condition evaluation, the AND product, the band and
  # curve shapes, the caps, the GPU splat gate, and the rules arm of the splat
  # claim end to end.
  TerrainSurfaceRulesTests.cpp
  # Surface rules on a planet: the planet sample, the Latitude kind, the default planet
  # rows against the slope-and-altitude blend, and the rule-set presets.
  TerrainPlanetSurfaceRulesTests.cpp
  # The planet's generated surface pages: the rule oracle on six faces and the apron across a face edge.
  TerrainPlanetSurfacePageTests.cpp
  # The planet's rule weights over a row of texels against the scalar weight, bit for bit.
  TerrainPlanetSurfaceRuleRowTests.cpp
  # The atmosphere height of a planet: Auto from the radius and the relief, and the two authored modes.
  PlanetAtmosphereHeightTests.cpp
  # Default surface rules (F10 S5): the measured slope/height distribution the
  # default rows are placed against, the pin that every authored band stays
  # REACHABLE on real ground, and what the rows actually place for the look review.
  TerrainDefaultSurfaceRulesTests.cpp
  # Surface rules on the GPU (F10 S3): the shipped GLSL evaluator, executed as C++,
  # swept against the C++ evaluator it mirrors — plus the row packer's ordering.
  TerrainSurfaceRuleGpuParityTests.cpp
  DirtyRegionLogTests.cpp
  # CBTUpdateSystem::ConsumeDirtyRegion coverage (C5 live-edit): the ECS ->
  # TerrainService -> classify path, incl. the C1 slot-0 guard + m3 cursor confirm.
  CBTRegionConsumeTests.cpp
  # CBTTreeSeed: when the CBT tree restarts from its roots (a retired terrain, a lowered depth
  # cap, a domain switch).
  CBTTreeSeedTests.cpp
)
# The header check compiles alone: in a unity batch, TerrainRegionBakeTests.cpp completes ModifierStack before it.
set_source_files_properties(ModifierBakeInputsHeaderTests.cpp PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
target_link_libraries(TerrainRegionBakeTests PRIVATE Engine Noise GTest::gtest GTest::gtest_main)
target_include_directories(TerrainRegionBakeTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrainECS/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
  # EngineLogCapture.h: the warnings the engine library logs.
  ${CMAKE_SOURCE_DIR}/Engine/Tests
  # GlslShim.h, and the generated headers the extraction above writes.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Tests
  ${CMAKE_CURRENT_BINARY_DIR}/generated
  # TerrainColorMapCompose.h: the colour map's texel arithmetic the colour map tests hold texels to.
  # TerrainRowBands.h: the row bands and the parallel threshold the bake and grass tests check;
  # TerrainSurface/TerrainSurfaceSessionStore.h: the session folders the session tests read.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source
)
ge_set_output_tests(TerrainRegionBakeTests)
ge_stage_runtime_dependencies(TerrainRegionBakeTests)
add_test(NAME TerrainRegionBakeTests COMMAND $<TARGET_FILE:TerrainRegionBakeTests>)
set_tests_properties(TerrainRegionBakeTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# PlanetColliderTests: pure-function oracles for the planet page body fill (FillPlanetPageBody):
# its samples lie on the drawn surface. No device / physics world.
add_executable(PlanetColliderTests
  PlanetColliderTests.cpp
)
target_link_libraries(PlanetColliderTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(PlanetColliderTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/PageStreaming/Include
)
ge_set_output_tests(PlanetColliderTests)
ge_stage_runtime_dependencies(PlanetColliderTests)
add_test(NAME PlanetColliderTests COMMAND $<TARGET_FILE:PlanetColliderTests>)
set_tests_properties(PlanetColliderTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# TerrainAtlasTests: the resident-window atlas slice — slot-pool churn/leak/
# generation + frames-in-flight quarantine (Risk 2), atlas sampling parity +
# shared-edge continuity across disjoint slots, mixed-LOD edge ownership (Risk 1),
# and out-of-window fallback + horizon-seam continuity (Risk 3). Pure-function
# oracles, but for the paged resolve's device parity test; each risk mitigation has a
# disable-and-fail discriminator.
# The shared page-table entry block (page_table_entry.glsl), extracted so TerrainAtlasTests holds
# its decode to PageStreaming/PageTableEntry.h bit for bit.
set(_GE_PAGE_TABLE_ENTRY_GLSL
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders/Includes/page_table_entry.glsl)
set(_GE_PAGE_TABLE_ENTRY_HEADER
  ${CMAKE_CURRENT_BINARY_DIR}/generated/PageTableEntryExtracted.h)
add_custom_command(
  OUTPUT ${_GE_PAGE_TABLE_ENTRY_HEADER}
  COMMAND ${CMAKE_COMMAND} -DSRC=${_GE_PAGE_TABLE_ENTRY_GLSL}
                           -DOUT=${_GE_PAGE_TABLE_ENTRY_HEADER}
                           "-DBEGIN_MARKER=// GE_SHARED_PAGE_TABLE_ENTRY_BEGIN"
                           "-DEND_MARKER=// GE_SHARED_PAGE_TABLE_ENTRY_END"
                           -P ${_GE_EXTRACT_SHADER_BLOCK}
  DEPENDS ${_GE_PAGE_TABLE_ENTRY_GLSL} ${_GE_EXTRACT_SHADER_BLOCK}
  COMMENT "Extracting the shared page-table entry block from page_table_entry.glsl"
  VERBATIM)
# The paged height resolve's GLSL (cbt_page.glsl), extracted so TerrainAtlasTests compiles the
# shipped shader code as C++ and holds it to the CPU mirror bit for bit. Two blocks: the consumer's
# taps sit between them, and the host defines its own.
set(_GE_PAGE_RESOLVE_GLSL
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT/cbt_page.glsl)
set(_GE_PAGE_RESOLVE_HEADERS ${_GE_PAGE_TABLE_ENTRY_HEADER})
foreach(_block TYPES RESOLVE)
  if(_block STREQUAL "TYPES")
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/PageResolveTypesExtracted.h)
  else()
    set(_out ${CMAKE_CURRENT_BINARY_DIR}/generated/PageResolveExtracted.h)
  endif()
  add_custom_command(
    OUTPUT ${_out}
    COMMAND ${CMAKE_COMMAND} -DSRC=${_GE_PAGE_RESOLVE_GLSL}
                             -DOUT=${_out}
                             "-DBEGIN_MARKER=// GE_SHARED_PAGE_${_block}_BEGIN"
                             "-DEND_MARKER=// GE_SHARED_PAGE_${_block}_END"
                             -P ${_GE_EXTRACT_SHADER_BLOCK}
    DEPENDS ${_GE_PAGE_RESOLVE_GLSL} ${_GE_EXTRACT_SHADER_BLOCK}
    COMMENT "Extracting the ${_block} block from cbt_page.glsl"
    VERBATIM)
  list(APPEND _GE_PAGE_RESOLVE_HEADERS ${_out})
endforeach()
# The df64 arithmetic and the page store's equal-angle map the sphere's vertices sample by.
set(_GE_EQUAL_ANGLE_GLSL ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT/cbt_deep_decode.glsl)
set(_GE_EQUAL_ANGLE_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/EqualAngleExtracted.h)
add_custom_command(
  OUTPUT ${_GE_EQUAL_ANGLE_HEADER}
  COMMAND ${CMAKE_COMMAND} -DSRC=${_GE_EQUAL_ANGLE_GLSL}
                           -DOUT=${_GE_EQUAL_ANGLE_HEADER}
                           "-DBEGIN_MARKER=// GE_SHARED_EQUAL_ANGLE_BEGIN"
                           "-DEND_MARKER=// GE_SHARED_EQUAL_ANGLE_END"
                           -P ${_GE_EXTRACT_SHADER_BLOCK}
  DEPENDS ${_GE_EQUAL_ANGLE_GLSL} ${_GE_EXTRACT_SHADER_BLOCK}
  COMMENT "Extracting the equal-angle map from cbt_deep_decode.glsl"
  VERBATIM)
list(APPEND _GE_PAGE_RESOLVE_HEADERS ${_GE_EQUAL_ANGLE_HEADER})
# The planet fragment's page point and height gradient.
set(_GE_PLANET_PAGE_GLSL ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT/cbt_planet_page.glsl)
set(_GE_PLANET_PAGE_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/PlanetPageExtracted.h)
add_custom_command(
  OUTPUT ${_GE_PLANET_PAGE_HEADER}
  COMMAND ${CMAKE_COMMAND} -DSRC=${_GE_PLANET_PAGE_GLSL}
                           -DOUT=${_GE_PLANET_PAGE_HEADER}
                           "-DBEGIN_MARKER=// GE_SHARED_PLANET_PAGE_BEGIN"
                           "-DEND_MARKER=// GE_SHARED_PLANET_PAGE_END"
                           -P ${_GE_EXTRACT_SHADER_BLOCK}
  DEPENDS ${_GE_PLANET_PAGE_GLSL} ${_GE_EXTRACT_SHADER_BLOCK}
  COMMENT "Extracting the planet page block from cbt_planet_page.glsl"
  VERBATIM)
list(APPEND _GE_PAGE_RESOLVE_HEADERS ${_GE_PLANET_PAGE_HEADER})

# The resolve's device probe: cbt_page.glsl in a compute kernel, so the device parity test runs the
# shipped resolve with the hardware's bilinear tap.
set(_GE_PAGE_RESOLVE_PROBE_SPV ${CMAKE_BINARY_DIR}/Shaders/terrain_page_resolve_probe.comp.spv)
add_custom_command(
  OUTPUT ${_GE_PAGE_RESOLVE_PROBE_SPV}
  COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3
          -I ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT
          -I ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders
          ${CMAKE_CURRENT_SOURCE_DIR}/TerrainPageResolveProbe.comp -o ${_GE_PAGE_RESOLVE_PROBE_SPV}
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/TerrainPageResolveProbe.comp ${_GE_PAGE_RESOLVE_GLSL} ${_GE_PAGE_TABLE_ENTRY_GLSL}
  COMMENT "Compiling the paged height resolve probe: TerrainPageResolveProbe.comp"
  VERBATIM)

# The page read cost passes (PageReadCost.glsl): a full-screen triangle, and one fragment per form of the read
# (PAGE_READ_FORM 0 to 4, in this order).
set(_GE_PAGE_READ_COST_SRC ${CMAKE_CURRENT_SOURCE_DIR}/PageReadCost.glsl)
set(_GE_PAGE_READ_COST_SPVS "")
set(_ge_page_read_form 0)
foreach(_variant floor direct table_buffer table_texture table_texture_header_buffer)
  set(_spv ${CMAKE_BINARY_DIR}/Shaders/page_read_cost_${_variant}.spv)
  add_custom_command(
    OUTPUT ${_spv}
    COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 -fshader-stage=frag -DPAGE_READ_FORM=${_ge_page_read_form}
            -I ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Shaders/CBT
            -I ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Shaders
            ${_GE_PAGE_READ_COST_SRC} -o ${_spv}
    DEPENDS ${_GE_PAGE_READ_COST_SRC} ${_GE_PAGE_RESOLVE_GLSL} ${_GE_PAGE_TABLE_ENTRY_GLSL}
    COMMENT "Compiling the page read cost pass: ${_variant}"
    VERBATIM)
  list(APPEND _GE_PAGE_READ_COST_SPVS ${_spv})
  math(EXPR _ge_page_read_form "${_ge_page_read_form} + 1")
endforeach()
set(_spv ${CMAKE_BINARY_DIR}/Shaders/page_read_cost_vertex.spv)
add_custom_command(
  OUTPUT ${_spv}
  COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 -fshader-stage=vert -DPAGE_READ_VERTEX ${_GE_PAGE_READ_COST_SRC}
          -o ${_spv}
  DEPENDS ${_GE_PAGE_READ_COST_SRC}
  COMMENT "Compiling the page read cost pass: vertex"
  VERBATIM)
list(APPEND _GE_PAGE_READ_COST_SPVS ${_spv})

# The fragment store cost passes (FragmentStoreCost.glsl): layers in one instanced draw, and one fragment per shader
# (FRAGMENT_STORE_SHADER 0 to 2, in this order).
set(_GE_FRAGMENT_STORE_COST_SRC ${CMAKE_CURRENT_SOURCE_DIR}/FragmentStoreCost.glsl)
set(_GE_FRAGMENT_STORE_COST_SPVS "")
set(_ge_fragment_store_shader 0)
foreach(_variant base store store_early_tests)
  set(_spv ${CMAKE_BINARY_DIR}/Shaders/fragment_store_cost_${_variant}.spv)
  add_custom_command(
    OUTPUT ${_spv}
    COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 -fshader-stage=frag
            -DFRAGMENT_STORE_SHADER=${_ge_fragment_store_shader} ${_GE_FRAGMENT_STORE_COST_SRC} -o ${_spv}
    DEPENDS ${_GE_FRAGMENT_STORE_COST_SRC}
    COMMENT "Compiling the fragment store cost pass: ${_variant}"
    VERBATIM)
  list(APPEND _GE_FRAGMENT_STORE_COST_SPVS ${_spv})
  math(EXPR _ge_fragment_store_shader "${_ge_fragment_store_shader} + 1")
endforeach()
set(_spv ${CMAKE_BINARY_DIR}/Shaders/fragment_store_cost_vertex.spv)
add_custom_command(
  OUTPUT ${_spv}
  COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.3 -fshader-stage=vert -DFRAGMENT_STORE_VERTEX
          ${_GE_FRAGMENT_STORE_COST_SRC} -o ${_spv}
  DEPENDS ${_GE_FRAGMENT_STORE_COST_SRC}
  COMMENT "Compiling the fragment store cost pass: vertex"
  VERBATIM)
list(APPEND _GE_FRAGMENT_STORE_COST_SPVS ${_spv})

add_executable(TerrainAtlasTests
  TerrainAtlasTests.cpp
  # The atlas tile resample of the color map and the grass control field, byte for byte.
  TerrainFieldResampleTests.cpp
  # The paged height source: the level rule, the page cache, the residency, the resolve mirror and
  # the shipped GLSL resolve against it, on the host and on the device.
  TerrainPageResidencyTests.cpp
  TerrainPlanetPageRequesterTests.cpp
  # The collider charts of a planet: the page-to-chart map, the cap, the frame and the plane cover.
  TerrainPlanetChartTests.cpp
  TerrainPageResolveGpuTests.cpp
  # What one page read costs a fragment against a direct read, per form and pattern, on Metal and on Vulkan.
  PageReadCostGpuTests.cpp
  # What a fragment that can store to a buffer costs against one that only reads, on Metal and on Vulkan.
  FragmentStoreCostGpuTests.cpp
  # The GLSL equal-angle map against the page store's CPU map.
  TerrainEqualAngleMapTests.cpp
  # The planet fragment's height gradient from its pages against the provider's central difference.
  TerrainPlanetPageNormalTests.cpp
  # The height source of a tiled terrain and the main-thread half of its height pages.
  TerrainHeightPagesTests.cpp
  # The CPU height pages and the query the CPU readers sample them through.
  TerrainCpuHeightPagesTests.cpp
  # The height of the ground for scripts: which pages a question loads, and how each wait ends.
  GroundScriptApiTests.cpp
  # The per-frame counts of the atlas patch, from the extraction on a device of each graphics interface.
  TerrainAtlasPatchCountsTests.cpp
  TerrainTestHelpers.h
  TerrainTestHelpers.cpp
  ${_GE_PAGE_RESOLVE_HEADERS}
  ${_GE_PAGE_RESOLVE_PROBE_SPV}
  ${_GE_PAGE_READ_COST_SPVS}
  ${_GE_FRAGMENT_STORE_COST_SPVS}
)
target_compile_definitions(TerrainAtlasTests PRIVATE
  TERRAIN_PAGE_PROBE_SPV="${_GE_PAGE_RESOLVE_PROBE_SPV}"
  PAGE_READ_COST_SPV_DIR="${CMAKE_BINARY_DIR}/Shaders"
  FRAGMENT_STORE_COST_SPV_DIR="${CMAKE_BINARY_DIR}/Shaders"
  GE_BUILD_CONFIG="$<CONFIG>")
if(MSVC)
  # Silence C6326 (/analyze) "constant compared with constant" noise from GTest
  # EXPECT_EQ/EXPECT_FLOAT_EQ on literal expectations (as CBTTerrainTests does).
  target_compile_options(TerrainAtlasTests PRIVATE /wd6326)
endif()
target_link_libraries(TerrainAtlasTests PRIVATE Engine SharedHeadlessDeviceTestSupport GTest::gtest GTest::gtest_main)
target_include_directories(TerrainAtlasTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  # EngineLogCapture.h: the lines the engine library logs.
  ${CMAKE_SOURCE_DIR}/Engine/Tests
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
  # TerrainSkyline.h, private to TerrainECS.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source
  ${CMAKE_SOURCE_DIR}/Engine/Modules/PageStreaming/Include
  # The grass surface params builder (GrassSurfaceParams.h, private to TerrainGrass).
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainGrass/Source
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Terrain/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Include
  # The SPIR-V reader (Source/Materials/Shader/SpirvInstructions.h, private to Rendering) by module path.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Mathematics/Include
  # TileStreamingManager.h (TileStreamingPriority ordering oracle) pulls JobSystem/TaskHandle.h.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/JobSystem/Include
  # GlslShim.h, and the extracted cbt_page.glsl blocks.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Tests
  ${CMAKE_CURRENT_BINARY_DIR}/generated
  # The planet page params, private to CBTTerrainECS.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrainECS/Source
)
ge_set_output_tests(TerrainAtlasTests)
ge_stage_runtime_dependencies(TerrainAtlasTests)
add_test(NAME TerrainAtlasTests COMMAND $<TARGET_FILE:TerrainAtlasTests>)
set_tests_properties(TerrainAtlasTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# PageStoreTests: the terrain page store (Engine/Modules/PageStreaming) against oracles: the .gepage
# format, the height cook and its re-cook, the terrain container, the page loader, and the surface codecs.
# Links Engine for the terrain's tile fill (FillTiledBaseRegion).
add_executable(PageStoreTests
  PageStoreTests.cpp
  ScopedFileRangeHold.cpp
)
if(MSVC)
  target_compile_options(PageStoreTests PRIVATE /wd6326)
endif()
target_link_libraries(PageStoreTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(PageStoreTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  # EngineLogCapture.h: the capture of a warning that the store writer logs.
  ${CMAKE_SOURCE_DIR}/Engine/Tests
  ${CMAKE_SOURCE_DIR}/Engine/Modules/PageStreaming/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Terrain/Include
  # The sculpt page table's entry constants (CBTLayout.h), which the page-table entry mirrors.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Types/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Mathematics/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/JobSystem/Include
  # HeightPageCodec.h: the height encoding and the 16-bit step the format tests check;
  # HeightStepPlanner.h: the step rule's constants; PagePyramidBuilder.h: the builder the
  # surface-kind tests make their stores with.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/PageStreaming/Source
)
ge_set_output_tests(PageStoreTests)
ge_stage_runtime_dependencies(PageStoreTests)
add_test(NAME PageStoreTests COMMAND $<TARGET_FILE:PageStoreTests>)
set_tests_properties(PageStoreTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# WorldHookOwnershipTests: "register, don't accrete" for component teardown —
# a source scan asserting every production RegisterOnRemove lives in its owning
# module's registrar and that Core registers none itself. Pure filesystem, no Engine.
add_executable(WorldHookOwnershipTests
  WorldHookOwnershipTests.cpp
)
target_link_libraries(WorldHookOwnershipTests PRIVATE GTest::gtest GTest::gtest_main)
target_compile_definitions(WorldHookOwnershipTests PRIVATE
  GE_REPO_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)
target_compile_features(WorldHookOwnershipTests PRIVATE cxx_std_20)
ge_set_output_tests(WorldHookOwnershipTests)
add_test(NAME WorldHookOwnershipTests COMMAND $<TARGET_FILE:WorldHookOwnershipTests>)
set_tests_properties(WorldHookOwnershipTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# TerrainWorldHookTests: scene close has an owner — the Components::Terrain
# OnRemove hook releases the TerrainService slot and its GPU set from World::Clear,
# World::DestroyEntity and a component remove, and slot indices are recycled so
# reopening a scene does not ratchet.
add_executable(TerrainWorldHookTests
  TerrainWorldHookTests.cpp
  TerrainHeightFunctionRegistryTests.cpp
)
target_link_libraries(TerrainWorldHookTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(TerrainWorldHookTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  # The height function registry and instances, private to TerrainECS.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source
)
ge_set_output_tests(TerrainWorldHookTests)
ge_stage_runtime_dependencies(TerrainWorldHookTests)
add_test(NAME TerrainWorldHookTests COMMAND $<TARGET_FILE:TerrainWorldHookTests>)
set_tests_properties(TerrainWorldHookTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# TerrainUsabilityTests: the one-control-component slice — auto-derived MaxDepth
# (incl. the fp32 ceiling clamp), the internal MaxDepthOverride, and the creation
# presets yielding a rendering-ready configuration.
add_executable(TerrainUsabilityTests
  TerrainProvisioningTests.cpp
)
target_link_libraries(TerrainUsabilityTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(TerrainUsabilityTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrainECS/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
  # The planet page anchor, private to CBTTerrainECS.
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrainECS/Source
)
ge_set_output_tests(TerrainUsabilityTests)
ge_stage_runtime_dependencies(TerrainUsabilityTests)
add_test(NAME TerrainUsabilityTests COMMAND $<TARGET_FILE:TerrainUsabilityTests>)
set_tests_properties(TerrainUsabilityTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# GITraceSceneDeclareTests: Form 1 GI terrain clipmap declaration via consumer pull,
# water-plane upload (Ocean + CBTWaterPlane fallback), and rebuild/teardown safety.
if(GTest_FOUND OR TARGET GTest::gtest)
  add_executable(GITraceSceneDeclareTests
    GITraceSceneDeclareTests.cpp
    ${CMAKE_SOURCE_DIR}/Engine/Tests/EngineTestShaderSetup.cpp
    ${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
  )
  target_link_libraries(GITraceSceneDeclareTests PRIVATE Engine RenderGraphTestSupport GTest::gtest GTest::gtest_main)
  target_include_directories(GITraceSceneDeclareTests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/Engine/Include
    ${CMAKE_SOURCE_DIR}/Engine/Tests
    ${CMAKE_SOURCE_DIR}/Engine/Modules/Rendering/Tests
    ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrainECS/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
  )
  target_compile_definitions(GITraceSceneDeclareTests PRIVATE
    ENGINE_TEST_BUILD_DIR="${CMAKE_BINARY_DIR}"
  )
  ge_set_output_tests(GITraceSceneDeclareTests)
  ge_stage_runtime_dependencies(GITraceSceneDeclareTests)
  if(TARGET CBTCompileShaders)
    add_dependencies(GITraceSceneDeclareTests CBTCompileShaders)
    add_custom_command(TARGET GITraceSceneDeclareTests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:GITraceSceneDeclareTests>/Assets/Shaders/CBT"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_BINARY_DIR}/Shaders/cbt_kernels.comp.spv"
        "${CMAKE_BINARY_DIR}/Shaders/cbt_kernels_heap32.comp.spv"
        "$<TARGET_FILE_DIR:GITraceSceneDeclareTests>/Assets/Shaders/CBT"
      COMMENT "Staging the CBT kernels for GITraceSceneDeclareTests"
    )
  endif()
  if(TARGET CompileShaderPkgs)
    add_dependencies(GITraceSceneDeclareTests CompileShaderPkgs)
  endif()
  if(TARGET StageTestAssets)
    add_dependencies(GITraceSceneDeclareTests StageTestAssets)
  endif()
  add_test(NAME GITraceSceneDeclareTests COMMAND $<TARGET_FILE:GITraceSceneDeclareTests>)
  set_tests_properties(GITraceSceneDeclareTests PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  )
endif()

# TerrainMaterialTableTests: how a channel role finds its library material and
# what the GPU record carries once it has — the slot-ID identity rule, the legacy
# per-layer fallback, and the migration equivalence between the two.
add_executable(TerrainMaterialTableTests
  TerrainMaterialTableTests.cpp
)
target_link_libraries(TerrainMaterialTableTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(TerrainMaterialTableTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/Terrain/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
)
ge_set_output_tests(TerrainMaterialTableTests)
ge_stage_runtime_dependencies(TerrainMaterialTableTests)
add_test(NAME TerrainMaterialTableTests COMMAND $<TARGET_FILE:TerrainMaterialTableTests>)
set_tests_properties(TerrainMaterialTableTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# TerrainZoneTests: E4 zone modifiers — payload codec, zone-local UV sampling
# under rotation/scale, payload-dirty-rect region parity, paint zones, and the
# auto-grow authoring math.
add_executable(TerrainZoneTests
  TerrainZoneTests.cpp
  # A payload replaced whole after the last bake read it: the repair covers the whole footprint.
  TerrainZonePayloadRepairTests.cpp
  # Zone texels in shared tables of 16-row chunks: the view, the holder rule, the .tzone bytes, the surface key.
  TerrainZoneChunkTableTests.cpp
  # The sampler gate's timed bake under the largest zones: disabled, run in a timing window.
  TerrainZoneSamplerGateTests.cpp
  TerrainZoneTiledFixture.h
)
target_link_libraries(TerrainZoneTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(TerrainZoneTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Source
  ${CMAKE_SOURCE_DIR}/Engine/Include
)
ge_set_output_tests(TerrainZoneTests)
ge_stage_runtime_dependencies(TerrainZoneTests)
add_test(NAME TerrainZoneTests COMMAND $<TARGET_FILE:TerrainZoneTests>)
set_tests_properties(TerrainZoneTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# TerrainModifierGizmoTests: editor terrain-modifier volume gizmo geometry —
# planar footprint outlines + spherical (planet) projection. The geometry
# (Apps/Editor/Include/Terrain/TerrainModifier/TerrainModifierGizmoGeometry.h) is header-only
# and pure, so the test compiles it directly; Engine is linked only to satisfy
# the CBTTerrain header include path the same way the other terrain tests do.
add_executable(TerrainModifierGizmoTests
  TerrainModifierGizmoTests.cpp
)
target_link_libraries(TerrainModifierGizmoTests PRIVATE Engine GTest::gtest GTest::gtest_main)
target_include_directories(TerrainModifierGizmoTests PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/Apps/Editor/Include
  ${CMAKE_SOURCE_DIR}/Engine/Include
  ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
)
ge_set_output_tests(TerrainModifierGizmoTests)
ge_stage_runtime_dependencies(TerrainModifierGizmoTests)
add_test(NAME TerrainModifierGizmoTests COMMAND $<TARGET_FILE:TerrainModifierGizmoTests>)
set_tests_properties(TerrainModifierGizmoTests PROPERTIES
  WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
)

# UIReplay (Editor-driven UI automation)
# Notes:
# - Runs the Editor with scripted UI input scenarios (PowerShell).
# - Intended as a smoke/regression test for retained-mode invalidation + virtualization.
# - Uses the safety-first runner (timeouts, stdout/stderr capture, never throws).
if (WIN32 AND TARGET Editor)
  find_program(POWERSHELL_EXECUTABLE powershell)
  if (POWERSHELL_EXECUTABLE)
    # Passed as one comma-joined argument: through -File, a second value after -Scenarios binds
    # to the runner's next positional parameter. The runner prints "[UIReplay] N scenarios", and
    # PASS_REGULAR_EXPRESSION requires N to be this list's length. While that property is set, CTest
    # ignores the exit code: the test asserts the scenario count only, not that the scenarios passed.
    set(_GE_UI_REPLAY_SMOKE_SCENARIOS
      smoke_idle.json
      repro_project_picker_recent_project_sceneview_primitives_visible.json
      repro_assets_listview_horizontal_scrollbar_drag.json
    )
    list(LENGTH _GE_UI_REPLAY_SMOKE_SCENARIOS _GE_UI_REPLAY_SMOKE_COUNT)
    list(TRANSFORM _GE_UI_REPLAY_SMOKE_SCENARIOS PREPEND "${CMAKE_SOURCE_DIR}/Tests/UIReplay/")
    list(JOIN _GE_UI_REPLAY_SMOKE_SCENARIOS "," _GE_UI_REPLAY_SMOKE_ARG)
    add_test(NAME UIReplay.Smoke
      COMMAND ${POWERSHELL_EXECUTABLE} -ExecutionPolicy Bypass -File "${CMAKE_SOURCE_DIR}/Tests/run_ui_replay_tests_safe.ps1"
        -EditorExe $<TARGET_FILE:Editor>
        -Config $<CONFIG>
        -ProjectRoot ${CMAKE_SOURCE_DIR}
        -OutDir ${CMAKE_BINARY_DIR}/Tests/UIReplay/out
        -ExitAfterFrames 700
        -TimeoutSeconds 120
        -Scenarios "${_GE_UI_REPLAY_SMOKE_ARG}"
    )
    set_tests_properties(UIReplay.Smoke PROPERTIES
      PASS_REGULAR_EXPRESSION "\\[UIReplay\\] ${_GE_UI_REPLAY_SMOKE_COUNT} scenarios"
      TIMEOUT 900
      WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    )
  endif()
endif()

# Link hot reload demo with engine library
target_link_libraries(HotReloadDemo PRIVATE
    Engine
    GameEngine.Native
)

# Include directories for hot reload demo
target_include_directories(HotReloadDemo PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/Engine/Include
)

# Output layout: bin/<Config>/Tests
ge_set_output_tests(HotReloadDemo)
ge_stage_runtime_dependencies(HotReloadDemo)

if(ENABLE_SCRIPTING)
  # One managed configuration for every managed test build, staging copy and run.
  # DebugFast maps to Debug because the suites call Debug-only managed test hooks.
  set(GE_MANAGED_TEST_CFG "$<IF:$<OR:$<CONFIG:Debug>,$<CONFIG:DebugFast>>,Debug,Release>")
  add_subdirectory(NativeShim)
  add_subdirectory(ManagedInterop)
  add_subdirectory(ScriptBindings)
endif()

# Add async hot-reload job system tests
add_subdirectory(Jobs)

# Host checks for the Wasm support scripts. Wasm smoke binaries are registered
# only by Emscripten builds, which also add this directory from the root.
add_subdirectory(Wasm)

# Add AssetCore architecture tests
add_subdirectory(AssetCore)

# Add Asset System Performance Optimization tests
add_subdirectory(Assets)

# UI tests (docking model unit tests in new UI module)
add_subdirectory(UI)

# Add ECS standalone tests
add_subdirectory(ECS)


# Add Text tests
add_subdirectory(Text)

# Add Rendering tests (includes AnimationSystemTests)
add_subdirectory(Rendering)

# Audio ECS tests (AudioEmitterSystem lifecycle consumer)
add_subdirectory(Audio)

# Add Editor tests
add_subdirectory(Editor)

# Standalone Player startup resolution (HDR output options).
add_subdirectory(Player)

# The web library's page reflection, compiled for the desktop.
add_subdirectory(WebLibrary)

# EditorSDK ABI tests (registries + Editor-kind module build/load); no-op
# when the Editor (and its EditorSDK target) is not built.
add_subdirectory(EditorSDK)

# Native scripting (Phase 2) — cross-DLL registration smoke test
add_subdirectory(NativeScripting)

# TerrainSkyVisibilityDeclareTests: planar terrain sky-visibility consumer-pull lifecycle, no-consumer default-path
# gate, deterministic anchor selection, zero steady-state allocations, dropped-frame recovery, and rebuild teardown.
if(GTest_FOUND OR TARGET GTest::gtest)
  add_executable(TerrainSkyVisibilityDeclareTests
    TerrainSkyVisibilityDeclareTests.cpp
    ${CMAKE_SOURCE_DIR}/Engine/Tests/EngineTestShaderSetup.cpp
    ${CMAKE_SOURCE_DIR}/Tests/EngineShutdownTestEnvironment.cpp
  )
  target_link_libraries(TerrainSkyVisibilityDeclareTests PRIVATE Engine RenderGraphTestSupport GTest::gtest GTest::gtest_main)
  target_include_directories(TerrainSkyVisibilityDeclareTests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/Engine/Include
    ${CMAKE_SOURCE_DIR}/Engine/Tests
    ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrainECS/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/CBTTerrain/Include
    ${CMAKE_SOURCE_DIR}/Engine/Modules/TerrainECS/Include
  )
  target_compile_definitions(TerrainSkyVisibilityDeclareTests PRIVATE
    ENGINE_TEST_BUILD_DIR="${CMAKE_BINARY_DIR}"
  )
  ge_set_output_tests(TerrainSkyVisibilityDeclareTests)
  ge_stage_runtime_dependencies(TerrainSkyVisibilityDeclareTests)
  if(TARGET CBTCompileShaders)
    add_dependencies(TerrainSkyVisibilityDeclareTests CBTCompileShaders)
    add_custom_command(TARGET TerrainSkyVisibilityDeclareTests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:TerrainSkyVisibilityDeclareTests>/Assets/Shaders/CBT"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_BINARY_DIR}/Shaders/cbt_kernels.comp.spv"
        "${CMAKE_BINARY_DIR}/Shaders/cbt_kernels_heap32.comp.spv"
        "$<TARGET_FILE_DIR:TerrainSkyVisibilityDeclareTests>/Assets/Shaders/CBT"
      COMMENT "Staging the CBT kernels for TerrainSkyVisibilityDeclareTests"
    )
  endif()
  if(TARGET CompileShaderPkgs)
    add_dependencies(TerrainSkyVisibilityDeclareTests CompileShaderPkgs)
  endif()
  if(TARGET StageTestAssets)
    add_dependencies(TerrainSkyVisibilityDeclareTests StageTestAssets)
  endif()
  add_test(NAME TerrainSkyVisibilityDeclareTests COMMAND $<TARGET_FILE:TerrainSkyVisibilityDeclareTests>)
  set_tests_properties(TerrainSkyVisibilityDeclareTests PROPERTIES
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
  )
endif()

# Cross-framework ECS benchmark harness (ours vs EnTT/flecs/gaia-ecs).
# Not a test target: EXCLUDE_FROM_ALL inside keeps it out of default builds;
# it only ever builds when requested explicitly (--target ECSBenchCompare).
add_subdirectory(${CMAKE_SOURCE_DIR}/Tools/Benchmarks/ECS
                 ${CMAKE_BINARY_DIR}/Tools/Benchmarks/ECS)

# Particle runtime timing tool, built only on request (--target ParticleRuntimeBenchmark).
add_subdirectory(${CMAKE_SOURCE_DIR}/Tools/Benchmarks/Particles
                 ${CMAKE_BINARY_DIR}/Tools/Benchmarks/Particles)

# Texture cook encode timing tool, built only on request (--target TextureCookBenchmark).
add_subdirectory(${CMAKE_SOURCE_DIR}/Tools/Benchmarks/TextureCook
                 ${CMAKE_BINARY_DIR}/Tools/Benchmarks/TextureCook)
