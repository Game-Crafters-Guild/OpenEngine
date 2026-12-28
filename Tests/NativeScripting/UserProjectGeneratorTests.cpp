// Generation-shape tests for the persisted user-project CMakeLists (#370).
//
// The file is IDE-openable and outlives the generating Editor, so engine paths under
// the SDK root must go through the GAMEENGINE_SDK_DIR variable with the live root
// baked only as a last-known-good default; a dead baked root must be refreshed (with
// a diagnostic) on the next engine touch; out-of-SDK layouts keep absolute paths.

#include "NativeScripting/ModuleMark.h" // JoinPackageDefinitions
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/SdkManifest.h"
#include "NativeScripting/UserProjectGenerator.h"
#include "EngineLogCapture.h"
#include "../TestTempDir.h"
#include "FakeModule.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <share.h> // _SH_DENYRW
#endif

namespace ns = GameEngine::NativeScripting;
namespace fs = std::filesystem;

namespace
{
// An editor-shaped config: project under <root>/Project, staged SDK under sdkRoot.
ns::NativeBuildConfig MakeSdkConfig(const fs::path& projectRoot, const fs::path& sdkRoot)
{
    ns::NativeBuildConfig config;
    config.SourceDir = projectRoot / "Assets";
    config.BuildDir = projectRoot / ".Cache" / "NativeScripts" / "build";
    config.SdkRoot = sdkRoot;
    config.IncludeDirs = {sdkRoot / "include", sdkRoot / "vcpkg-include"};
    config.EngineImportLib = sdkRoot / "lib" / "Debug" / "Engine.lib";
    config.SdkEntrySource = sdkRoot / "nativescripting" / "UserModuleEntry.cpp";
    return config;
}

std::size_t CountOccurrences(const std::string& haystack, const std::string& needle)
{
    std::size_t count = 0;
    for (std::size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size()))
        ++count;
    return count;
}

std::string ReadFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The generated text for a config.
std::string GeneratedText(const ns::NativeBuildConfig& config)
{
    return ns::UserProjectGenerator::BuildCMakeListsContent(config);
}

// The items of the generated loop `foreach(<loopVariable> IN ITEMS ...)`, as written: each one
// a quoted argument after a space. Empty when the loop is missing.
std::string LoopItems(const std::string& content, std::string_view loopVariable)
{
    const std::string key = "foreach(" + std::string(loopVariable) + " IN ITEMS";
    const std::size_t keyAt = content.find(key);
    if (keyAt == std::string::npos)
        return {};
    const std::size_t itemsAt = keyAt + key.size();
    const std::size_t lineEnd = content.find(")\n", itemsAt);
    return content.substr(itemsAt, lineEnd - itemsAt);
}

// The project the editor generates from a staged SDK: a minimal manifest plus `extraLines`,
// loaded the way the editor loads it.
std::string GenerateFromSdkManifest(const fs::path& sdkRoot, const std::string& extraLines)
{
    std::error_code ec;
    fs::remove_all(sdkRoot, ec);
    fs::create_directories(sdkRoot / "nativescripting", ec);
    {
        std::ofstream manifest(sdkRoot / "nativescripting" / "manifest.txt");
        manifest << "includedir=include\nimportlib=lib/Engine.lib\ninterface=EngineInterface.h\n" << extraLines;
        std::ofstream(sdkRoot / "EngineInterface.h") << ns::Testing::EngineInterfaceText();
    }
    ns::NativeBuildConfig config;
    std::string error;
    EXPECT_TRUE(ns::LoadSdkManifest(sdkRoot, config, error)) << error;
    config.SourceDir = sdkRoot.parent_path() / "Project" / "Assets";
    config.BuildDir = sdkRoot.parent_path() / "Project" / ".Cache" / "NativeScripts" / "build";
    fs::remove_all(sdkRoot, ec);
    return GeneratedText(config);
}
} // namespace

TEST(UserProjectGenerator, SdkPathsGoThroughVariableWithLastKnownGoodDefault)
{
    const auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    const std::string content = GeneratedText(config);

    // The variable block: engine-driven configures override it; the baked default is
    // the IDE last-known-good, guarded by a loud failure when the directory is gone.
    EXPECT_NE(content.find("if(NOT DEFINED GAMEENGINE_SDK_DIR)"), std::string::npos);
    EXPECT_NE(content.find("set(GAMEENGINE_SDK_DIR \"/editor/SDK\")"), std::string::npos);
    EXPECT_NE(content.find("message(FATAL_ERROR \"GameEngine SDK not found at '${GAMEENGINE_SDK_DIR}'"),
              std::string::npos);

    // Every SDK-rooted engine path is expressed through the variable...
    EXPECT_NE(content.find("\"${GAMEENGINE_SDK_DIR}/nativescripting/UserModuleEntry.cpp\""), std::string::npos);
    EXPECT_NE(content.find("\"${GAMEENGINE_SDK_DIR}/include\""), std::string::npos);
    EXPECT_NE(content.find("\"${GAMEENGINE_SDK_DIR}/vcpkg-include\""), std::string::npos);
    EXPECT_NE(content.find("\"${GAMEENGINE_SDK_DIR}/lib/Debug/Engine.lib\""), std::string::npos);
    // ...so the machine's SDK location appears exactly once: the last-known-good default.
    EXPECT_EQ(CountOccurrences(content, "/editor/SDK"), 1u);

    // Project-side paths are relocation-proof too: the user include dir is the source
    // dir itself, and no build folder is named (the scan step writes into the build tree).
    EXPECT_NE(content.find("\"${CMAKE_CURRENT_SOURCE_DIR}\""), std::string::npos);
    EXPECT_EQ(content.find("/geproj"), std::string::npos) << "project paths must not be baked absolute";
}

// The entry source compiles the mark of the module: the hash of its package definitions, and the editor's number in a
// module for the editor. The sources of the module do not see these two definitions.
TEST(UserProjectGenerator, TheEntrySourceKnowsThePackagesAndTheKindOfTheModule)
{
    ns::NativeBuildConfig config = MakeSdkConfig("/geproj", "/editor/SDK");
    ns::AppendPackageDefines(config, {"GE_PACKAGE_A", "GE_PACKAGE_B"});
    const std::string entry = "set_source_files_properties(\"${GAMEENGINE_SDK_DIR}/nativescripting/UserModuleEntry.cpp\" "
                              "PROPERTIES SKIP_PRECOMPILE_HEADERS ON\n    COMPILE_DEFINITIONS "
                              "\"GE_MODULE_PACKAGE_DEFINITIONS=\\\"" +
                              ns::JoinPackageDefinitions({"GE_PACKAGE_A", "GE_PACKAGE_B"}) + "\\\"";
    const std::string runtime = GeneratedText(config);
    EXPECT_NE(runtime.find(entry + "\")"), std::string::npos) << runtime;

    EXPECT_NE(runtime.find("target_compile_definitions(UserScripts PRIVATE GE_NO_HOST_INTERFACE)"), std::string::npos)
        << "each source that includes Core/Application.h compiles again for each engine version";

    config.EditorImportLib = "/editor/SDK/lib/Debug/EditorSDK.lib";
    const std::string editor = GeneratedText(config);
    EXPECT_NE(editor.find(entry + ";GE_EDITOR_KIND_MODULE\")"), std::string::npos) << editor;
}

// The headers of an engine that is installed over another one can be older than the objects of a module. Each compile
// command then names the engine, so that they all compile again. The SDK of an engine build sets new times itself.
TEST(UserProjectGenerator, OnlyTheModulesOfAnInstalledEngineNameItInEachCommand)
{
    ns::NativeBuildConfig config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.Interface = ns::SdkInterface{.Engine = 0x1234u, .Editor = 0x5678u};
    EXPECT_EQ(GeneratedText(config).find("GE_INSTALLED_ENGINE"), std::string::npos);

    config.InstalledSdk = true;
    const std::string installed = GeneratedText(config);
    EXPECT_NE(installed.find("target_compile_definitions(UserScripts PRIVATE "
                             "GE_INSTALLED_ENGINE=00000000000012340000000000005678)"),
              std::string::npos)
        << installed;
}

// The manifest names the header with the numbers of the engine. An SDK without it is not complete, and an SDK that is
// not in the folder where the engine build put it is an installed one.
TEST(SdkManifest, TellsTheNumbersOfTheEngineAndWhetherItIsInstalled)
{
    const GameEngine::TestUtils::ScopedTempDir folder(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_sdk_numbers"));
    const auto writeSdk = [&folder](const char* name, const fs::path& stagedAt) {
        const fs::path sdk = folder.Path() / name;
        fs::create_directories(sdk / "nativescripting");
        std::ofstream(sdk / "nativescripting" / "manifest.txt")
            << "includedir=include\nimportlib=lib/Engine.lib\ninterface=EngineInterface.h\nsdkfolder="
            << GameEngine::PathToUtf8(stagedAt) << "\n";
        std::ofstream(sdk / "EngineInterface.h") << ns::Testing::EngineInterfaceText();
        return sdk;
    };
    const fs::path built = writeSdk("built", folder.Path() / "built");
    const fs::path installed = writeSdk("installed", folder.Path() / "built");

    ns::NativeBuildConfig config;
    std::string error;
    ASSERT_TRUE(ns::LoadSdkManifest(built, config, error)) << error;
    EXPECT_EQ(config.Interface.Engine, ns::EngineInterface());
    EXPECT_EQ(config.Interface.Editor, 1u);
    EXPECT_FALSE(config.InstalledSdk);
    ASSERT_TRUE(ns::LoadSdkManifest(installed, config, error)) << error;
    EXPECT_TRUE(config.InstalledSdk);

    fs::remove(built / "EngineInterface.h");
    EXPECT_FALSE(ns::LoadSdkManifest(built, config, error));
    EXPECT_NE(error.find("are not complete"), std::string::npos) << error;
    EXPECT_NE(error.find("Build the Editor to its end"), std::string::npos) << error;
}

TEST(UserProjectGenerator, NonDebugConfigsCarryDebugInfoFlags)
{
    // C6: engine DebugFast/Release map to a "Release" user build; without explicit
    // flags CMake's Release defaults emit no PDB and user crashes decode name-only.
    // The generated project must add RelWithDebInfo-style symbols to every
    // non-Debug config, MSVC and otherwise.
    const auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    const std::string content = GeneratedText(config);

    EXPECT_NE(content.find("target_compile_options(UserScripts PRIVATE "
                           "$<$<NOT:$<CONFIG:Debug>>:/Zi> $<$<NOT:$<CONFIG:Debug>>:/Zo>)"),
              std::string::npos);
    // The image names its PDB by file name only, so a debugger finds it beside the loaded copy.
    EXPECT_NE(content.find("target_link_options(UserScripts PRIVATE $<$<NOT:$<CONFIG:Debug>>:/DEBUG> "
                           "\"/PDBALTPATH:UserScripts.pdb\")"),
              std::string::npos);
    EXPECT_NE(content.find("target_compile_options(UserScripts PRIVATE $<$<NOT:$<CONFIG:Debug>>:-g>)"),
              std::string::npos);
}

// A configure that does not come through the editor or the generated presets stops before project()
// with the fix, and any other configure takes the build lock unless its parent holds it.
TEST(UserProjectGenerator, AConfigureOutsideThePresetsStopsWithTheFixAndOthersTakeTheLock)
{
    const std::string content = GeneratedText(MakeSdkConfig("/geproj", "/editor/SDK"));
    const std::size_t project = content.find("project(UserScripts");
    const std::size_t refusal = content.find(
        "message(FATAL_ERROR \"Build this project through the generated presets (CMakeUserPresets.json). This build "
        "did not start through them, so it cannot take turns with the editor.\")");
    // The wait for the lock: a statement of its own line, after the attempt that prints the wait line.
    const std::size_t lock = content.find("\n        file(LOCK \"${_ge_build_lock}\" GUARD PROCESS)\n");
    ASSERT_NE(refusal, std::string::npos) << content;
    ASSERT_NE(lock, std::string::npos) << content;
    EXPECT_LT(refusal, project);
    EXPECT_LT(lock, project);
    EXPECT_NE(content.find("if(NOT DEFINED ENV{GE_NATIVE_BUILD_LOCK})"), std::string::npos) << content;
    EXPECT_NE(content.find("set(_ge_build_lock \"${GE_NATIVE_ACTIVE_DIR}/NativeBuild.lock\")"), std::string::npos)
        << content;
}

TEST(UserProjectGenerator, DebugFastIsDeclaredForMultiConfigGenerators)
{
    // A user module builds in the HOST engine's config, and DebugFast is one CMake does
    // not know. Multi-config generators fix their configuration list at project() time
    // and reject `--build --config DebugFast` (MSB8013) before compiling anything, so the
    // generated project must declare it — and must do so AFTER project(), which is what
    // seeds CMAKE_CONFIGURATION_TYPES in the first place.
    const auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    const std::string content = GeneratedText(config);

    const std::size_t projectCall = content.find("project(UserScripts LANGUAGES CXX C)");
    const std::size_t declare =
        content.find("if(CMAKE_CONFIGURATION_TYPES AND NOT \"DebugFast\" IN_LIST CMAKE_CONFIGURATION_TYPES)");
    ASSERT_NE(projectCall, std::string::npos);
    ASSERT_NE(declare, std::string::npos);
    EXPECT_GT(declare, projectCall) << "DebugFast declared before project() would be overwritten by it";
    EXPECT_NE(content.find("list(APPEND CMAKE_CONFIGURATION_TYPES DebugFast)"), std::string::npos);

    // Declaring the config without flags would build it with none of Debug's /Od + /Ob0, so
    // the seeding is part of the same contract; /RTC1 is what DebugFast drops.
    EXPECT_NE(content.find("string(REPLACE \"_DEBUGFAST\" \"_DEBUG\" _ge_seed_var \"${_ge_flag}\")"),
              std::string::npos);
    EXPECT_NE(content.find("string(REPLACE \"/RTC1\" \"\" _ge_seed \"${${_ge_seed_var}}\")"),
              std::string::npos);
    // FORCE is load-bearing, and so is its guard: a single-config generator pre-creates an
    // empty cache entry for the active build type, which a plain CACHE set would never
    // overwrite, while an unguarded FORCE would discard a user-supplied value.
    EXPECT_NE(content.find("    if(NOT ${_ge_flag})"), std::string::npos);
    EXPECT_NE(content.find("CACHE STRING \"DebugFast build flags\" FORCE)"), std::string::npos);
}

TEST(UserProjectGenerator, MsvcUserModulesCompileWithBigObj)
{
    // COFF caps an object file at 65,279 sections and emits one per COMDAT, so a TU that
    // includes the EditorSDK or the UI headers approaches it: the worst in the package
    // class measures 86% of the cap. The flag widens a field in the object format and
    // changes no codegen, so it is unconditional.
    //
    // PLACEMENT is what this pins, not merely presence: /bigobj must sit inside the MSVC
    // arm. A refactor that hoisted it out would leave a find() assertion green while every
    // non-MSVC user build broke on an unknown flag, and the else() arm cannot carry an
    // equivalent -- MinGW's -Wa,-mbig-obj is not valid for Linux or macOS clang.
    const auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    const std::string content = GeneratedText(config);

    const std::size_t msvcArm = content.find("if(MSVC)");
    const std::size_t bigObj =
        content.find("target_compile_options(UserScripts PRIVATE /bigobj)");
    ASSERT_NE(msvcArm, std::string::npos);
    ASSERT_NE(bigObj, std::string::npos);
    EXPECT_GT(bigObj, msvcArm);
    EXPECT_LT(bigObj, content.find("else()", msvcArm));
}

// The engine headers need compile options (Engine's interface: /utf-8, /Zc:preprocessor,
// -ffp-contract=off, ...). The SDK manifest carries them, and the generated project compiles every
// user source with each one, generator expressions left for the project's own configure.
TEST(UserProjectGenerator, ManifestCompileOptionsReachTheModule)
{
    const std::string content = GenerateFromSdkManifest(
        fs::temp_directory_path() / "ge_upg_options_sdk",
        "options=/utf-8;/Zc:preprocessor;$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-ffp-contract=off>\n");

    EXPECT_NE(content.find("target_compile_options(UserScripts PRIVATE\n"
                           "    \"/utf-8\"\n"
                           "    \"/Zc:preprocessor\"\n"
                           "    \"$<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-ffp-contract=off>\"\n"
                           ")"),
              std::string::npos)
        << content;
}

// A compile option or definition is one quoted CMake argument: a quote, a backslash or a variable
// reference in it stays text, and a generator expression stays for the project's own configure.
TEST(UserProjectGenerator, CompileOptionsAreQuotedCMakeArguments)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.CompileOptions = {R"(-DGREETING="a\b ${NAME}")", "$<$<CONFIG:Debug>:/Od>", "$ENV{HOME}/$CACHE{NAME}"};
    config.CompileDefinitions = {R"(GREETING="a b ${NAME}")"};
    const std::string content = GeneratedText(config);

    EXPECT_NE(content.find(R"(    "GREETING=\"a b \${NAME}\"")"), std::string::npos) << content;
    EXPECT_NE(content.find(R"(    "-DGREETING=\"a\\b \${NAME}\"")"), std::string::npos) << content;
    EXPECT_NE(content.find(R"(    "\$ENV{HOME}/\$CACHE{NAME}")"), std::string::npos) << content;
    EXPECT_NE(content.find(R"(    "$<$<CONFIG:Debug>:/Od>")"), std::string::npos) << content;
}

// EditorSDK phase 1: an Editor-kind module config links the EditorSDK import
// lib and sees the staged editor headers; a runtime config emits neither.
TEST(UserProjectGenerator, EditorModuleConfigLinksEditorSdk)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ModuleName = "Toolkit.Editor";
    config.EditorImportLib = fs::path("/editor/SDK") / "lib" / "Debug" / "EditorSDK.lib";
    config.EditorIncludeDirs = {fs::path("/editor/SDK") / "include-editor"};

    const std::string content = GeneratedText(config);
    EXPECT_NE(content.find("\"${GAMEENGINE_SDK_DIR}/lib/Debug/EditorSDK.lib\""), std::string::npos);
    EXPECT_NE(content.find("\"${GAMEENGINE_SDK_DIR}/include-editor\""), std::string::npos);

    // Runtime shape: no editor interface anywhere in the generated project.
    const std::string runtimeContent = GeneratedText(MakeSdkConfig("/geproj", "/editor/SDK"));
    EXPECT_EQ(runtimeContent.find("EditorSDK.lib"), std::string::npos);
    EXPECT_EQ(runtimeContent.find("include-editor"), std::string::npos);
}

// The compile and the component scan read one list of include folders: the module's own public folders, the public
// folders of each module it includes, then the engine's. The source root of an included module is not public.
TEST(UserProjectGenerator, TheCompileAndTheComponentScanHaveTheSameIncludeFolders)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ComponentScannerExe = config.SdkRoot / "tools" / "ComponentScanner";
    config.EditorIncludeDirs = {config.SdkRoot / "include-editor"};
    config.PublicIncludeDirs = {fs::path("/geproj/Assets/Include")};
    config.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", fs::path("/packs/sim-core/Native"),
                                                      fs::path("/packs/sim-core"),
                                                      {fs::path("/packs/sim-core/Native/Include")}}};
    const std::string content = GeneratedText(config);

    EXPECT_NE(content.find("set(_ge_include_folders\n"
                           "    \"/geproj/Assets/Include\"\n"
                           "    \"/packs/sim-core/Native/Include\"\n"
                           "    \"${GAMEENGINE_SDK_DIR}/include\"\n"
                           "    \"${GAMEENGINE_SDK_DIR}/vcpkg-include\"\n"
                           "    \"${GAMEENGINE_SDK_DIR}/include-editor\"\n"
                           ")\n"),
              std::string::npos)
        << content;
    EXPECT_NE(content.find("target_include_directories(UserScripts PRIVATE\n"
                           "    \"${GAMEENGINE_USER_SOURCE_DIR}\"\n"
                           "    ${_ge_include_folders}\n"
                           ")\n"),
              std::string::npos)
        << content;
    EXPECT_NE(content.find("list(JOIN _ge_include_folders \"\\n\" _ge_include_folder_lines)\n"
                           "file(GENERATE OUTPUT \"${_ge_generated_dir}/include_folders.txt\" CONTENT "
                           "\"${_ge_include_folder_lines}\\n\")\n"),
              std::string::npos)
        << content;
}

// The component scan runs again for an edit of a header that it read in another module or in the engine, and for a
// change of the include folders. DEPFILE needs CMake 3.21 with the Visual Studio generators.
TEST(UserProjectGenerator, TheComponentScanRunsAgainForAHeaderThatItReadThroughAnInclude)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ComponentScannerExe = config.SdkRoot / "tools" / "ComponentScanner";
    const std::string content = GeneratedText(config);

    EXPECT_NE(content.find("cmake_minimum_required(VERSION 3.21)\n"), std::string::npos);
    const std::size_t scan = content.find("add_custom_command(OUTPUT \"${_ge_generated_dir}/UserComponentReflection.gen.cpp\"\n");
    ASSERT_NE(scan, std::string::npos) << content;
    const std::string command = content.substr(scan, content.find("VERBATIM)", scan) - scan);
    EXPECT_NE(command.find("--enum-include-root-list \"${_ge_generated_dir}/include_folders.txt\"\n"), std::string::npos) << command;
    EXPECT_NE(command.find("--depfile \"${_ge_generated_dir}/UserComponentReflection.gen.d\"\n"), std::string::npos) << command;
    EXPECT_NE(command.find("    DEPFILE \"${_ge_generated_dir}/UserComponentReflection.gen.d\"\n"), std::string::npos) << command;
    EXPECT_NE(command.find("/ComponentScanner\"\n        \"${_ge_generated_dir}/include_folders.txt\" "
                           "\"${_ge_generated_dir}/shared_headers.txt\"\n"),
              std::string::npos)
        << command;
}

// The folder of the sources can hold files that the build leaves out. Both scans get the list of the files that it keeps, and
// run again when that list or the list of the other files changes.
TEST(UserProjectGenerator, TheScansGetTheListOfTheFilesOfTheBuild)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ComponentScannerExe = config.SdkRoot / "tools" / "ComponentScanner";
    const std::string content = GeneratedText(config);

    EXPECT_NE(content.find("        list(APPEND _ge_kept_relative \"${_ge_relative}\")\n"), std::string::npos) << content;
    EXPECT_NE(content.find("list(JOIN _ge_kept_relative \"\\n\" _ge_build_file_lines)\n"
                           "file(GENERATE OUTPUT \"${_ge_generated_dir}/build_files.txt\" CONTENT \"${_ge_build_file_lines}\\n\")\n"),
              std::string::npos)
        << content;
    EXPECT_NE(content.find("    elseif(NOT _ge_relative_lower MATCHES \"/\\\\.[^/]*/\")\n"
                           "        list(APPEND _ge_left_out_relative \"${_ge_relative}\")\n"),
              std::string::npos)
        << content;
    EXPECT_NE(content.find("list(JOIN _ge_left_out_relative \"\\n\" _ge_left_out_lines)\n"
                           "file(GENERATE OUTPUT \"${_ge_generated_dir}/left_out_files.txt\" CONTENT \"${_ge_left_out_lines}\\n\")\n"),
              std::string::npos)
        << content;
    for (const std::string output : {"UserComponentReflection.gen", "UserSystemRegistration.gen"})
    {
        const std::size_t scan = content.find("add_custom_command(OUTPUT \"${_ge_generated_dir}/" + output + ".cpp\"\n");
        ASSERT_NE(scan, std::string::npos) << content;
        const std::string command = content.substr(scan, content.find("VERBATIM)", scan) - scan);
        EXPECT_NE(command.find("--build-file-list \"${_ge_generated_dir}/build_files.txt\"\n"), std::string::npos) << command;
        EXPECT_NE(command.find("\"${_ge_generated_dir}/build_files.txt\"\n", command.find("DEPENDS")), std::string::npos) << command;
        EXPECT_NE(command.find("\"${_ge_generated_dir}/left_out_files.txt\"", command.find("DEPENDS")), std::string::npos) << command;
        // A scan also reads files that the list leaves out, and names them there.
        EXPECT_NE(command.find("--depfile \"${_ge_generated_dir}/" + output + ".d\"\n"), std::string::npos) << command;
        EXPECT_NE(command.find("    DEPFILE \"${_ge_generated_dir}/" + output + ".d\"\n"), std::string::npos) << command;
    }
}

// A header that comes into a public folder of the module, or of a module that it includes, runs the component scan again.
// The engine's folders are not in the list.
TEST(UserProjectGenerator, TheComponentScanRunsAgainForAHeaderThatComesIntoAPublicFolder)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ComponentScannerExe = config.SdkRoot / "tools" / "ComponentScanner";
    config.PublicIncludeDirs = {fs::path("/geproj/Assets/Include")};
    config.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", fs::path("/packs/sim-core/Native"),
                                                      fs::path("/packs/sim-core"),
                                                      {fs::path("/packs/sim-core/Native/Include")}}};
    const std::string content = GeneratedText(config);

    EXPECT_NE(content.find("file(GLOB_RECURSE _ge_shared_headers CONFIGURE_DEPENDS\n"
                           "    \"/geproj/Assets/Include/*.h\"\n"
                           "    \"/geproj/Assets/Include/*.hpp\"\n"
                           "    \"/geproj/Assets/Include/*.hxx\"\n"
                           "    \"/geproj/Assets/Include/*.hh\"\n"
                           "    \"/packs/sim-core/Native/Include/*.h\"\n"
                           "    \"/packs/sim-core/Native/Include/*.hpp\"\n"
                           "    \"/packs/sim-core/Native/Include/*.hxx\"\n"
                           "    \"/packs/sim-core/Native/Include/*.hh\")\n"
                           "list(JOIN _ge_shared_headers \"\\n\" _ge_shared_header_lines)\n"
                           "file(GENERATE OUTPUT \"${_ge_generated_dir}/shared_headers.txt\" CONTENT "
                           "\"${_ge_shared_header_lines}\\n\")\n"),
              std::string::npos)
        << content;

    config.PublicIncludeDirs.clear();
    config.Dependencies.clear();
    EXPECT_NE(GeneratedText(config).find("\nset(_ge_shared_headers)\n"), std::string::npos) << "a search with no folder";
}

// A project and a package whose paths hold characters that the Windows code page cannot hold
// generate a project: the file holds the paths in UTF-8, the encoding that CMake reads.
TEST(UserProjectGenerator, APathOutsideTheCodePageIsWrittenInUtf8)
{
    const fs::path scratch = fs::temp_directory_path() / fs::path(u8"ge_upg_プロジェクト");
    std::error_code ec;
    fs::remove_all(scratch, ec);
    auto config = MakeSdkConfig(scratch / "Project", "/editor/SDK");
    config.ProjectDir = scratch / "Project" / ".Cache" / "NativeScripts" / "project";
    const fs::path packageInclude = scratch / fs::path(u8"ツール") / "Native" / "Include";
    config.Dependencies = {ns::NativeModuleDependency{"Tool", "tool", packageInclude.parent_path(),
                                                      packageInclude.parent_path().parent_path(), {packageInclude}}};

    bool changed = false;
    std::string error;
    const fs::path written = ns::UserProjectGenerator::Generate(config, changed, error);
    ASSERT_FALSE(written.empty()) << error;
    const std::string content = ReadFile(written);
    EXPECT_NE(content.find(GameEngine::PathToUtf8(config.SourceDir)), std::string::npos) << content;
    EXPECT_NE(content.find(GameEngine::PathToUtf8(packageInclude)), std::string::npos) << content;
    fs::remove_all(scratch, ec);
}

// The source glob names the translation-unit and header extensions of the lists that the digest and
// the watcher read (NativeSourceTree.h). Headers are sources: an IDE shows them, and the scan reads them.
TEST(UserProjectGenerator, TheSourceGlobTakesEveryTranslationUnitExtension)
{
    const std::string content = GeneratedText(MakeSdkConfig("/geproj", "/editor/SDK"));

    EXPECT_NE(content.find("file(GLOB_RECURSE _user_sources CONFIGURE_DEPENDS"
                           " \"${GAMEENGINE_USER_SOURCE_DIR}/*.cpp\" \"${GAMEENGINE_USER_SOURCE_DIR}/*.cc\""
                           " \"${GAMEENGINE_USER_SOURCE_DIR}/*.cxx\" \"${GAMEENGINE_USER_SOURCE_DIR}/*.c\""
                           " \"${GAMEENGINE_USER_SOURCE_DIR}/*.h\" \"${GAMEENGINE_USER_SOURCE_DIR}/*.hpp\""
                           " \"${GAMEENGINE_USER_SOURCE_DIR}/*.hxx\" \"${GAMEENGINE_USER_SOURCE_DIR}/*.hh\")\n"),
              std::string::npos)
        << content;
}

TEST(UserProjectGenerator, SourceGlobExcludesBuildTreesByTheAssetIgnoreRules)
{
    const auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    const std::string content = GeneratedText(config);

    // The excluded names are the engine's asset ignore rules for the source root, not a
    // second list: a package whose sources sit at its root builds into a .Cache inside
    // that root, and the staleness digest walks the same rules.
    const std::string names = LoopItems(content, "_ge_ignored_dir");
    for (const char* name : {".cache", ".git", "cmakefiles"})
        EXPECT_NE(names.find(" \"" + std::string(name) + "\""), std::string::npos) << name;

    // Tool output names apply directly under the source root only, as path prefixes.
    const std::string prefixes = LoopItems(content, "_ge_ignored_path_prefix");
    for (const char* prefix : {"bin/", "build/", "obj/", "out/"})
        EXPECT_NE(prefixes.find(" \"" + std::string(prefix) + "\""), std::string::npos) << prefix;

    // Build trees that name themselves after a configuration need a name prefix.
    EXPECT_NE(content.find("set(_ge_ignored_dir_prefixes \"cmake-build-\")"), std::string::npos);

    // Matched on the lower-cased path relative to the source dir: ".Cache" and ".cache" are
    // the same directory, and a project that happens to live under an "out" or "bin"
    // directory does not filter its own sources away.
    EXPECT_NE(content.find("file(RELATIVE_PATH _ge_relative \"${GAMEENGINE_USER_SOURCE_DIR}\" "
                           "\"${_ge_source}\")"),
              std::string::npos);
    EXPECT_NE(content.find("string(TOLOWER \"/${_ge_relative}\" _ge_relative_lower)"),
              std::string::npos);
}

TEST(UserProjectGenerator, SourceGlobDropsAToolOutputFolderWithAMarkerAtAnyDepth)
{
    // The staleness digest skips a deep "build" that holds CMakeCache.txt, so the compile must
    // skip it too, or a FetchContent _deps/*-src tree inside it compiles into the module.
    const std::string content = GeneratedText(MakeSdkConfig("/geproj", "/editor/SDK"));
    EXPECT_NE(content.find("set(_ge_tool_output_dirs \"bin;build;generated;library;obj;out\")"), std::string::npos);
    EXPECT_NE(content.find("set(_ge_tool_output_markers \"CMakeCache.txt;pyvenv.cfg\")"), std::string::npos);
    EXPECT_NE(content.find("if(_ge_folder_name_lower IN_LIST _ge_tool_output_dirs)"), std::string::npos);
    EXPECT_NE(content.find("if(EXISTS \"${_ge_folder}/${_ge_marker}\" AND NOT IS_DIRECTORY "
                           "\"${_ge_folder}/${_ge_marker}\")"),
              std::string::npos);
}

TEST(UserProjectGenerator, SourceGlobHonoursTheSourceRootsOwnAssetIgnoreFile)
{
    // A root-relative path prefix is a directory rule too: the staleness digest skips it, so the
    // compile must skip it as well, or an edit under it would compile without ever invalidating
    // the build cache.
    const fs::path root = fs::temp_directory_path() / "ge_userprojgen_assetignore";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto config = MakeSdkConfig(root, "/editor/SDK");
    fs::create_directories(config.SourceDir, ec);
    {
        std::ofstream ignoreFile(config.SourceDir / ".assetignore");
        ignoreFile << "# vendored test suites never compile into the module\n"
                      "ThirdParty/Tests/**\n"
                      "Scratch/\n";
    }

    const std::string content = GeneratedText(config);
    EXPECT_EQ(LoopItems(content, "_ge_ignored_path_prefix"),
              R"( "bin/" "build/" "generated/" "library/" "obj/" "out/" "thirdparty/tests/")");
    EXPECT_NE(content.find("string(FIND \"${_ge_relative_lower}\" \"/${_ge_ignored_path_prefix}\" "
                           "_ge_match)"),
              std::string::npos);
    EXPECT_NE(content.find("if(_ge_match EQUAL 0)"), std::string::npos);
    // A directory-name rule from the same file joins the default names.
    EXPECT_NE(LoopItems(content, "_ge_ignored_dir").find(" \"scratch\""), std::string::npos);

    fs::remove_all(root, ec);
}

// Only an ignored extension that the glob can compile reaches the generated text: an extension rule
// with characters that the CMake text reads as syntax, or a default rule such as .meta, does not.
TEST(UserProjectGenerator, OnlyAnIgnoredTranslationUnitExtensionReachesTheGeneratedText)
{
    const fs::path root = fs::temp_directory_path() / "ge_userprojgen_ignored_extensions";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto config = MakeSdkConfig(root, "/editor/SDK");
    fs::create_directories(config.SourceDir, ec);
    std::ofstream(config.SourceDir / ".assetignore") << "*.cc\n*.x\";${ge_probe}\n";

    const std::string content = GeneratedText(config);
    EXPECT_NE(content.find("set(_ge_ignored_extensions \".cc\")\n"), std::string::npos) << content;
    EXPECT_EQ(content.find("ge_probe"), std::string::npos) << "the rule text reached the generated file";
    EXPECT_EQ(content.find(".meta"), std::string::npos) << "a rule that drops no source reached the generated file";

    fs::remove_all(root, ec);
}

// A folder name or a path prefix of the ignore file is one quoted item of its loop: a character that
// the generated text treats specially stays part of the name, and every later name stays a name.
TEST(UserProjectGenerator, AnIgnoredFolderNameIsOneQuotedItemOfItsLoop)
{
    const fs::path root = fs::temp_directory_path() / "ge_userprojgen_ignored_names";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto config = MakeSdkConfig(root, "/editor/SDK");
    fs::create_directories(config.SourceDir, ec);
    std::ofstream(config.SourceDir / ".assetignore") << "Probe\"${ge_probe}[a;b/\nVendor[x;y/Z/**\n";

    const std::string content = GeneratedText(config);
    const std::string names = LoopItems(content, "_ge_ignored_dir");
    const std::size_t probe = names.find(R"( "probe\"\${ge_probe}[a;b")");
    ASSERT_NE(probe, std::string::npos) << content;
    EXPECT_GT(names.find(R"( "site-packages")"), probe);
    EXPECT_GT(names.find(R"( "venv")"), probe);
    EXPECT_NE(LoopItems(content, "_ge_ignored_path_prefix").find(R"( "vendor[x;y/z/")"), std::string::npos)
        << content;

    fs::remove_all(root, ec);
}

// A package source folder or an include folder of a peer package whose path holds a character that
// the generated text treats specially is one quoted argument.
TEST(UserProjectGenerator, AProjectPathIsOneQuotedArgument)
{
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ProjectDir = "/geproj/.Cache/NativeScripts/project";
    config.SourceDir = "/packs/a${ge_probe}\"b/Native";
    config.Dependencies = {ns::NativeModuleDependency{"Peer", "peer", "/packs/d${ge_probe}\"e", "/packs/d${ge_probe}\"e",
                                                      {"/packs/d${ge_probe}\"e/Native"}}};
    config.BuildDir = "/elsewhere/c${ge_probe}/build";

    const std::string content = GeneratedText(config);
    EXPECT_NE(content.find(R"(set(GAMEENGINE_USER_SOURCE_DIR "/packs/a\${ge_probe}\"b/Native"))"), std::string::npos)
        << content;
    EXPECT_NE(content.find("    " R"("/packs/d\${ge_probe}\"e/Native")" "\n"), std::string::npos) << content;
}

// The ignore file's reader reports a line with a null character as not UTF-8 text and skips it. The
// generation succeeds, nothing of that line reaches the generated file, and the other rules apply.
TEST(UserProjectGenerator, AnIgnoreLineWithANullCharacterIsSkippedAndTheOtherRulesApply)
{
    const fs::path root = fs::temp_directory_path() / "ge_userprojgen_null_character_rule";
    std::error_code ec;
    fs::remove_all(root, ec);
    const auto config = MakeSdkConfig(root, "/editor/SDK");
    fs::create_directories(config.SourceDir, ec);
    const std::string ignoreFile = GameEngine::PathToUtf8(config.SourceDir / ".assetignore");

    // A folder name rule and a path prefix rule, each before a valid folder name rule.
    const std::string unreadableRules[] = {std::string("Scratch") + '\0' + "x/",
                                           std::string("Vendor/Sub") + '\0' + "x/"};
    for (const std::string& unreadableRule : unreadableRules)
    {
        std::ofstream(config.SourceDir / ".assetignore", std::ios::binary) << unreadableRule << "\nDrafts/\n";
        bool changed = false;
        std::string error;
        fs::path generated;
        std::vector<std::string> lines;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
            generated = ns::UserProjectGenerator::Generate(config, changed, error);
            Logger::Log::Flush();
        }

        ASSERT_FALSE(generated.empty()) << error;
        const std::string content = ReadFile(generated);
        EXPECT_EQ(content.find('\0'), std::string::npos);
        EXPECT_EQ(LoopItems(content, "_ge_ignored_dir").find("scratch"), std::string::npos) << content;
        EXPECT_EQ(LoopItems(content, "_ge_ignored_path_prefix").find("vendor/sub"), std::string::npos) << content;
        EXPECT_NE(LoopItems(content, "_ge_ignored_dir").find(R"( "drafts")"), std::string::npos) << content;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "'" + ignoreFile +
                                                                       "' line 1: the text is not UTF-8"),
                  1u);
    }

    fs::remove_all(root, ec);
}

TEST(UserProjectGenerator, PackageModuleAtThePackageRootSkipsThePackagesTestsFolder)
{
    // A module whose root is the package root globs everything under it, so the
    // package's top-level Tests folder must be excluded by name here as it is in
    // discovery; a module rooted below the package root never reaches it. The two
    // scans of the module walk the folder on their own and skip the same one.
    auto config = MakeSdkConfig("/geproj", "/editor/SDK");
    config.ComponentScannerExe = config.SdkRoot / "tools" / "ComponentScanner";
    const auto scansThatSkipTests = [](const std::string& content) {
        const std::regex option(R"(build_files\.txt"\n        --skip-folder "tests"\n)");
        return std::distance(std::sregex_iterator(content.begin(), content.end(), option), std::sregex_iterator());
    };
    config.PackageRootDir = "/packages/helper-pack";
    config.SourceDir = config.PackageRootDir;
    const std::string atRoot = GeneratedText(config);
    // The default prefixes are the tool output folders directly under the source root.
    const std::string defaultPrefixes = R"( "bin/" "build/" "generated/" "library/" "obj/" "out/")";
    EXPECT_EQ(LoopItems(atRoot, "_ge_ignored_path_prefix"), defaultPrefixes + R"( "tests/")");
    EXPECT_EQ(scansThatSkipTests(atRoot), 2) << atRoot;

    config.SourceDir = config.PackageRootDir / "Editor";
    const std::string belowRoot = GeneratedText(config);
    EXPECT_EQ(LoopItems(belowRoot, "_ge_ignored_path_prefix"), defaultPrefixes);
    EXPECT_EQ(belowRoot.find("--skip-folder"), std::string::npos) << belowRoot;

    config.PackageRootDir.clear();
    config.SourceDir = "/geproj/Assets";
    const std::string projectScripts = GeneratedText(config);
    EXPECT_EQ(LoopItems(projectScripts, "_ge_ignored_path_prefix"), defaultPrefixes)
        << "a project's own Tests folder is its business";
    EXPECT_EQ(projectScripts.find("--skip-folder"), std::string::npos) << projectScripts;
}

TEST(UserProjectGenerator, OutOfSdkLayoutKeepsAbsolutePathsAndNoSdkBlock)
{
    // The integration-test shape: engine interface fed from the engine build tree,
    // no SDK root. Paths stay absolute and no GAMEENGINE_SDK_DIR machinery is emitted.
    ns::NativeBuildConfig config;
    config.SourceDir = "/work/Gameplay";
    config.BuildDir = "/work/build";
    config.IncludeDirs = {"/enginebuild/include"};
    config.EngineImportLib = "/enginebuild/lib/Engine.lib";
    config.SdkEntrySource = "/enginebuild/GameSDK/Source/UserModuleEntry.cpp";

    const std::string content = GeneratedText(config);

    EXPECT_EQ(content.find("GAMEENGINE_SDK_DIR"), std::string::npos);
    EXPECT_NE(content.find("\"/enginebuild/lib/Engine.lib\""), std::string::npos);
    EXPECT_NE(content.find("\"/enginebuild/GameSDK/Source/UserModuleEntry.cpp\""), std::string::npos);
}

TEST(UserProjectGenerator, SeparateProjectDirKeepsGeneratedFilesOutOfPackageSources)
{
    const fs::path root = fs::temp_directory_path() / "ge_userprojgen_package_cache";
    std::error_code ec;
    fs::remove_all(root, ec);

    auto config = MakeSdkConfig(root / "Package", root / "Editor" / "SDK");
    config.SourceDir = root / "SignedEditor.app" / "Contents" / "MacOS" /
        "Packages" / "sample" / "Native";
    config.ProjectDir = root / "Derived" / "NativeScripts" / "project";
    config.BuildDir = root / "Derived" / "NativeScripts" / "build";
    fs::create_directories(config.SourceDir, ec);
    ASSERT_FALSE(ec);

    bool changed = false;
    std::string error;
    const fs::path generated = ns::UserProjectGenerator::Generate(config, changed, error);
    ASSERT_EQ(generated, config.ProjectDir / "CMakeLists.txt") << error;
    EXPECT_TRUE(changed);
    EXPECT_FALSE(fs::exists(config.SourceDir / "CMakeLists.txt"));

    const std::string content = ReadFile(generated);
    EXPECT_NE(content.find("set(GAMEENGINE_USER_SOURCE_DIR \"" +
                           config.SourceDir.generic_string() + "\")"),
              std::string::npos);
    EXPECT_NE(content.find("\"${GAMEENGINE_USER_SOURCE_DIR}/*.cpp\""), std::string::npos);
    EXPECT_NE(content.find("\"${GAMEENGINE_USER_SOURCE_DIR}\""), std::string::npos);

    fs::remove_all(root, ec);
}

// A CMakeLists.txt at the project root that the editor did not generate (a project inside a larger CMake
// tree) stays byte-equal, also when it holds the marker on a later line: only a first line that starts
// with the marker is the editor's. The generation fails with a message that names the file and the fix.
TEST(UserProjectGenerator, AUsersCMakeListsAtTheProjectRootIsNeverWrittenOver)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_userprojgen_user_root"));
    auto config = MakeSdkConfig(scratch.Path(), scratch.Path() / "Editor" / "SDK");
    config.ProjectDir = scratch.Path();
    fs::create_directories(config.SourceDir);
    const fs::path userFile = scratch.Path() / "CMakeLists.txt";
    for (const std::string& userText :
         {std::string("cmake_minimum_required(VERSION 3.20)\nproject(ToolsOfMyStudio)\n"),
          std::string("project(ToolsOfMyStudio)\n# AUTO-GENERATED by NativeScripting UserProjectGenerator, copied here\n")})
    {
        std::ofstream(userFile, std::ios::binary | std::ios::trunc) << userText;

        bool changed = false;
        std::string error;
        EXPECT_TRUE(ns::UserProjectGenerator::Generate(config, changed, error).empty());
        EXPECT_FALSE(changed);
        EXPECT_EQ(ReadFile(userFile), userText) << "the editor wrote over a file that it did not generate";
        EXPECT_NE(error.find(GameEngine::PathToUtf8(userFile)), std::string::npos) << error;
        EXPECT_NE(error.find("Move that file to another folder"), std::string::npos) << error;
    }
}

// The write of the root file removes the stale temporary sibling of its own name, and keeps the stale
// sibling of a longer name that only ends in its name: that one belongs to another file.
TEST(UserProjectGenerator, TheWriteRemovesOnlyTheStaleTemporarySiblingOfItsOwnFile)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_userprojgen_siblings"));
    auto config = MakeSdkConfig(scratch.Path(), scratch.Path() / "Editor" / "SDK");
    config.ProjectDir = scratch.Path();
    fs::create_directories(config.SourceDir);
    // A writer number that no running process has.
    const fs::path ownSibling = scratch.Path() / "CMakeLists.txt.ge-2147483600-77-0.tmp";
    const fs::path longerSibling = scratch.Path() / "ToolsCMakeLists.txt.ge-2147483600-77-0.tmp";
    std::ofstream(ownSibling, std::ios::binary) << "x";
    std::ofstream(longerSibling, std::ios::binary) << "x";

    bool changed = false;
    std::string error;
    ASSERT_FALSE(ns::UserProjectGenerator::Generate(config, changed, error).empty()) << error;
    EXPECT_FALSE(fs::exists(ownSibling)) << "the stale sibling of the root file stayed";
    EXPECT_TRUE(fs::exists(longerSibling)) << "the write removed the sibling of another file";
}

// A root CMakeLists.txt that the editor cannot read is not taken for a user's file: the message says that
// the file cannot be read and how to fix that, and the file stays.
TEST(UserProjectGenerator, ARootCMakeListsThatCannotBeReadIsNamedAsUnreadable)
{
#if !defined(_WIN32)
    GTEST_SKIP() << "the test makes the file unreadable by a sharing mode, which only Windows has";
#else
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_userprojgen_unreadable"));
    auto config = MakeSdkConfig(scratch.Path(), scratch.Path() / "Editor" / "SDK");
    config.ProjectDir = scratch.Path();
    fs::create_directories(config.SourceDir);
    const fs::path rootFile = scratch.Path() / "CMakeLists.txt";
    std::ofstream(rootFile, std::ios::binary) << "# AUTO-GENERATED by NativeScripting UserProjectGenerator\n";

    std::string error;
    {
        // Another program holds the file with no sharing: no other handle can open it.
        FILE* held = _wfsopen(rootFile.c_str(), L"rb", _SH_DENYRW);
        ASSERT_NE(held, nullptr);
        bool changed = false;
        EXPECT_TRUE(ns::UserProjectGenerator::Generate(config, changed, error).empty());
        std::fclose(held);
    }
    EXPECT_NE(error.find("cannot read " + GameEngine::PathToUtf8(rootFile)), std::string::npos) << error;
    EXPECT_EQ(error.find("did not generate"), std::string::npos) << "an unreadable file was named a user's file";
    EXPECT_EQ(ReadFile(rootFile), "# AUTO-GENERATED by NativeScripting UserProjectGenerator\n");
#endif
}

TEST(UserProjectGenerator, DeadBakedSdkDirIsRefreshedOnNextGenerate)
{
    const fs::path root = fs::temp_directory_path() / "ge_userprojgen_relocation";
    std::error_code ec;
    fs::remove_all(root, ec);

    // Generate against the "old" SDK location, then delete it — the on-disk file now
    // bakes a dead last-known-good, exactly what a moved/deleted Editor leaves behind.
    const fs::path oldSdk = root / "OldEditor" / "SDK";
    auto config = MakeSdkConfig(root / "Project", oldSdk);
    fs::create_directories(config.SourceDir, ec);
    fs::create_directories(oldSdk, ec);
    ASSERT_FALSE(ec);

    bool changed = false;
    std::string error;
    const fs::path file = ns::UserProjectGenerator::Generate(config, changed, error);
    ASSERT_FALSE(file.empty()) << error;
    EXPECT_TRUE(changed);
    ASSERT_NE(ReadFile(file).find(oldSdk.generic_string()), std::string::npos);

    fs::remove_all(root / "OldEditor", ec);

    // The engine touches the project again from the SDK's new home: the file must be
    // rewritten with the new last-known-good (Generate also fires the ERROR diagnostic
    // naming the dead dir, which is not asserted here).
    const fs::path newSdk = root / "NewEditor" / "SDK";
    config = MakeSdkConfig(root / "Project", newSdk);
    fs::create_directories(newSdk, ec);
    changed = false;
    ASSERT_FALSE(ns::UserProjectGenerator::Generate(config, changed, error).empty()) << error;
    EXPECT_TRUE(changed) << "a dead baked SDK dir must be refreshed on the next engine touch";

    const std::string refreshed = ReadFile(file);
    EXPECT_NE(refreshed.find("set(GAMEENGINE_SDK_DIR \"" + newSdk.generic_string() + "\")"), std::string::npos);
    EXPECT_EQ(refreshed.find(oldSdk.generic_string()), std::string::npos);

    // Steady state: a repeat touch (the cached-load refresh path) is a byte-identical no-op.
    changed = true;
    ASSERT_FALSE(ns::UserProjectGenerator::Generate(config, changed, error).empty()) << error;
    EXPECT_FALSE(changed);

    fs::remove_all(root, ec);
}

// A module built for a newer macOS than the engine does not load where the engine runs, so
// the project takes the SDK's minimum. CMake reads it only before project().
TEST(UserProjectGenerator, SdkMacOSDeploymentTargetIsSetBeforeProject)
{
    const std::string content = GenerateFromSdkManifest(fs::temp_directory_path() / "ge_userprojgen_macos" / "SDK",
                                                        "macosdeploymenttarget=14.2\n");

    const std::size_t target = content.find("set(CMAKE_OSX_DEPLOYMENT_TARGET \"14.2\" CACHE STRING");
    ASSERT_NE(target, std::string::npos) << content;
    EXPECT_LT(content.find("FORCE)", target), content.find('\n', target));
    EXPECT_LT(target, content.find("project("));
    EXPECT_EQ(CountOccurrences(content, "CMAKE_OSX_DEPLOYMENT_TARGET"), 1u);
}

// An SDK without a minimum (Windows, Linux) leaves the deployment target to CMake.
TEST(UserProjectGenerator, NoSdkMacOSDeploymentTargetLeavesCMakeDefault)
{
    const std::string content =
        GenerateFromSdkManifest(fs::temp_directory_path() / "ge_userprojgen_no_macos" / "SDK", "");

    EXPECT_NE(content.find("project("), std::string::npos);
    EXPECT_EQ(content.find("CMAKE_OSX_DEPLOYMENT_TARGET"), std::string::npos);
}
