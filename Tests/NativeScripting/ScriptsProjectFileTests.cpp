// The text edits of the user's scripts csproj and of a Directory.Packages.props: what the Script
// Packages settings page and the editor's import check change, and that they change nothing else. Then how the package restore
// reads its outputs: the restore's assets file and the project's evaluated references.
#include <gtest/gtest.h>

#include "Scripting/ScriptPackageRestore.h"
#include "Scripting/ScriptsProjectFile.h"

#include "../../Engine/Source/Scripting/ScriptPackageRestoreInternal.h"
#include "../../Engine/Source/Scripting/ScriptsProjectFileInternal.h"

#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

using namespace GameEngine;

namespace
{
const std::string kProject = "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                             "  <Import Project=\"GameEngine.Scripts.Engine.props\" />\n"
                             "  <!-- <PackageReference Include=\"Commented.Out\" Version=\"1.0.0\" /> -->\n"
                             "  <ItemGroup>\n"
                             "    <PackageReference Include=\"Humanizer.Core\" Version=\"2.14.1\" />\n"
                             "    <PackageReference Include=\"Newtonsoft.Json\">\n"
                             "      <Version>13.0.3</Version>\n"
                             "    </PackageReference>\n"
                             "  </ItemGroup>\n"
                             "  <Import Project=\"GameEngine.Scripts.Engine.targets\" />\n"
                             "</Project>\n";
} // namespace

TEST(ScriptsProjectFile, ReadsPackageReferencesAndSkipsComments)
{
    const std::vector<ScriptsProjectFile::PackageReference> packages = ScriptsProjectFile::ReadPackageReferences(kProject);
    ASSERT_EQ(packages.size(), 2u);
    EXPECT_EQ(packages[0].Id, "Humanizer.Core");
    EXPECT_EQ(packages[0].Version, "2.14.1");
    EXPECT_EQ(packages[1].Id, "Newtonsoft.Json");
    EXPECT_EQ(packages[1].Version, "13.0.3");
}

TEST(ScriptsProjectFile, SetChangesOnlyTheVersionOfAnExistingPackage)
{
    std::string text = kProject;
    ScriptsProjectFile::SetPackageReference(text, {"humanizer.core", "3.0.0"});
    std::string expected = kProject;
    expected.replace(expected.find("2.14.1"), 6, "3.0.0");
    EXPECT_EQ(text, expected);

    ScriptsProjectFile::SetPackageReference(text, {"Newtonsoft.Json", "13.0.4"});
    expected.replace(expected.find("13.0.3"), 6, "13.0.4");
    EXPECT_EQ(text, expected);
}

TEST(ScriptsProjectFile, SetAddsAfterTheLastPackageOrInANewItemGroup)
{
    std::string text = kProject;
    ScriptsProjectFile::SetPackageReference(text, {"Serilog", "4.0.0"});
    std::string expected = kProject;
    const std::string last = "    </PackageReference>";
    expected.insert(expected.find(last) + last.size(), "\n    <PackageReference Include=\"Serilog\" Version=\"4.0.0\" />");
    EXPECT_EQ(text, expected);

    std::string fresh = ScriptsProjectFile::NewProjectText();
    ScriptsProjectFile::SetPackageReference(fresh, {"Serilog", "4.0.0"});
    const std::size_t group = fresh.find("  <ItemGroup>\n    <PackageReference Include=\"Serilog\" Version=\"4.0.0\" />\n"
                                         "  </ItemGroup>\n  <Import Project=\"GameEngine.Scripts.Engine.targets\" />");
    EXPECT_NE(group, std::string::npos) << fresh;
    EXPECT_EQ(ScriptsProjectFile::ReadPackageReferences(fresh).size(), 1u);
}

namespace
{
const std::string kPackagesProps = "<Project>\n"
                                   "  <!-- <PackageVersion Include=\"Commented.Out\" Version=\"1.0.0\" /> -->\n"
                                   "  <ItemGroup>\n"
                                   "    <PackageVersion Include=\"Humanizer.Core\" Version=\"2.14.1\" />\n"
                                   "  </ItemGroup>\n"
                                   "</Project>\n";
} // namespace

TEST(ScriptsProjectFile, ReadsPackageVersionsAndSkipsComments)
{
    const std::vector<ScriptsProjectFile::PackageVersion> versions = ScriptsProjectFile::ReadPackageVersions(kPackagesProps);
    ASSERT_EQ(versions.size(), 1u);
    EXPECT_EQ(versions[0].Id, "Humanizer.Core");
    EXPECT_EQ(versions[0].Version, "2.14.1");
    EXPECT_TRUE(ScriptsProjectFile::ReadPackageVersions(kProject).empty()) << "a PackageReference is not a PackageVersion";
}

TEST(ScriptsProjectFile, SetPackageVersionChangesAddsAndStartsAnItemGroup)
{
    std::string text = kPackagesProps;
    ScriptsProjectFile::SetPackageVersion(text, {"humanizer.core", "3.0.0"});
    std::string expected = kPackagesProps;
    expected.replace(expected.find("2.14.1"), 6, "3.0.0");
    EXPECT_EQ(text, expected);

    ScriptsProjectFile::SetPackageVersion(text, {"Serilog", "4.0.0"});
    const std::string last = "Version=\"3.0.0\" />";
    expected.insert(expected.find(last) + last.size(), "\n    <PackageVersion Include=\"Serilog\" Version=\"4.0.0\" />");
    EXPECT_EQ(text, expected);

    std::string bare = "<Project>\n</Project>\n";
    ScriptsProjectFile::SetPackageVersion(bare, {"Serilog", "4.0.0"});
    EXPECT_EQ(bare, "<Project>\n  <ItemGroup>\n    <PackageVersion Include=\"Serilog\" Version=\"4.0.0\" />\n"
                    "  </ItemGroup>\n</Project>\n");
}

TEST(ScriptsProjectFile, SetKeepsWindowsLineEndings)
{
    std::string text = "<Project Sdk=\"Microsoft.NET.Sdk\">\r\n"
                       "  <ItemGroup>\r\n"
                       "    <PackageReference Include=\"A\" Version=\"1.0.0\" />\r\n"
                       "  </ItemGroup>\r\n"
                       "</Project>\r\n";
    ScriptsProjectFile::SetPackageReference(text, {"B", "2.0.0"});
    EXPECT_NE(text.find("Version=\"1.0.0\" />\r\n    <PackageReference Include=\"B\" Version=\"2.0.0\" />\r\n"),
              std::string::npos)
        << text;
}

TEST(ScriptsProjectFile, RemoveTakesTheWholeLine)
{
    std::string text = kProject;
    EXPECT_TRUE(ScriptsProjectFile::RemovePackageReference(text, "Humanizer.Core"));
    std::string expected = kProject;
    const std::string line = "    <PackageReference Include=\"Humanizer.Core\" Version=\"2.14.1\" />\n";
    expected.erase(expected.find(line), line.size());
    EXPECT_EQ(text, expected);

    EXPECT_TRUE(ScriptsProjectFile::RemovePackageReference(text, "Newtonsoft.Json"));
    EXPECT_TRUE(ScriptsProjectFile::ReadPackageReferences(text).empty());
    EXPECT_FALSE(ScriptsProjectFile::RemovePackageReference(text, "Commented.Out"));
}

TEST(ScriptsProjectFile, ReconcilePutsBackOnlyTheMissingImports)
{
    std::string untouched = kProject;
    const ScriptsProjectFile::ReconcileResult none = ScriptsProjectFile::ReconcileEngineImports(untouched);
    EXPECT_FALSE(none.PropsImportAdded || none.TargetsImportAdded || none.SdkMissing);
    EXPECT_EQ(untouched, kProject);

    std::string bare = "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <PropertyGroup />\n</Project>\n";
    const ScriptsProjectFile::ReconcileResult both = ScriptsProjectFile::ReconcileEngineImports(bare);
    EXPECT_TRUE(both.PropsImportAdded);
    EXPECT_TRUE(both.TargetsImportAdded);
    EXPECT_EQ(bare, "<Project Sdk=\"Microsoft.NET.Sdk\">\n"
                    "  <Import Project=\"GameEngine.Scripts.Engine.props\" />\n"
                    "  <PropertyGroup />\n"
                    "  <Import Project=\"GameEngine.Scripts.Engine.targets\" />\n"
                    "</Project>\n");

    std::string noSdk = "<Project>\n  <Import Project=\"GameEngine.Scripts.Engine.props\" />\n"
                        "  <Import Project=\"GameEngine.Scripts.Engine.targets\" />\n</Project>\n";
    const std::string before = noSdk;
    EXPECT_TRUE(ScriptsProjectFile::ReconcileEngineImports(noSdk).SdkMissing);
    EXPECT_EQ(noSdk, before);
}

TEST(ScriptsProjectFile, PackageIdsAndVersionsAreValidated)
{
    EXPECT_TRUE(ScriptsProjectFile::IsValidPackageId("Newtonsoft.Json"));
    EXPECT_TRUE(ScriptsProjectFile::IsValidPackageId("_Private-Pkg.2"));
    EXPECT_FALSE(ScriptsProjectFile::IsValidPackageId(""));
    EXPECT_FALSE(ScriptsProjectFile::IsValidPackageId("Bad\"Id"));
    EXPECT_FALSE(ScriptsProjectFile::IsValidPackageId(".Leading"));
    EXPECT_TRUE(ScriptsProjectFile::IsValidPackageVersion("13.0.3"));
    EXPECT_TRUE(ScriptsProjectFile::IsValidPackageVersion("[1.0, 2.0)"));
    EXPECT_TRUE(ScriptsProjectFile::IsValidPackageVersion("2.0.0-beta.1+sha"));
    EXPECT_FALSE(ScriptsProjectFile::IsValidPackageVersion(""));
    EXPECT_FALSE(ScriptsProjectFile::IsValidPackageVersion("1.0\" />"));
}

namespace
{
bool IsAsciiLetterOrDigitByte(int byte)
{
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9');
}

bool IsOneOf(char c, std::string_view characters)
{
    return characters.find(c) != std::string_view::npos;
}

// True when ReconcileEngineImports adds the engine props import to a project whose one other Import names `project`.
bool ReconcileAddsThePropsImport(const std::string& project)
{
    std::string text = "<Project Sdk=\"Microsoft.NET.Sdk\">\n  <Import Project=\"" + project +
                       "\" />\n  <Import Project=\"GameEngine.Scripts.Engine.targets\" />\n</Project>\n";
    return ScriptsProjectFile::ReconcileEngineImports(text).PropsImportAdded;
}
} // namespace

// Every byte value: an id starts with an ASCII letter, digit or '_' and goes on with those, '.' or '-'; a version is
// ASCII letters, digits and the range marks. A byte over 127 is none of them.
TEST(ScriptsProjectFile, PackageIdAndVersionCharactersAreAsciiLettersDigitsAndTheirMarks)
{
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const bool letterOrDigit = IsAsciiLetterOrDigitByte(byte);
        EXPECT_EQ(ScriptsProjectFile::IsValidPackageId(std::string(1, c) + "a"), letterOrDigit || c == '_') << byte;
        EXPECT_EQ(ScriptsProjectFile::IsValidPackageId(std::string("a") + c), letterOrDigit || IsOneOf(c, "._-"))
            << byte;
        EXPECT_EQ(ScriptsProjectFile::IsValidPackageVersion(std::string("1") + c),
                  letterOrDigit || IsOneOf(c, ".-+*,[]() "))
            << byte;
    }
}

// Every byte value after a package tag's name: a letter, a digit, '_', '-', '.' or ':' makes a longer name, so the
// element is not a PackageReference; '>' closes the tag before its Include; any other byte ends the name.
TEST(ScriptsProjectFile, APackageTagNameEndsAtTheFirstByteThatIsNotANameCharacter)
{
    for (int byte = 0; byte <= 0xFF; ++byte)
    {
        const char c = static_cast<char>(byte);
        const std::string text = std::string("<Project>\n  <PackageReference") + c +
                                 " Include=\"X\" Version=\"1.0\" />\n</Project>\n";
        const bool continuesTheName = IsAsciiLetterOrDigitByte(byte) || IsOneOf(c, "_-.:");
        EXPECT_EQ(ScriptsProjectFile::ReadPackageReferences(text).size(), (continuesTheName || c == '>') ? 0u : 1u)
            << byte;
    }
}

// An Import names the engine props when the file name is the whole Project value or its last part after '/', '\'
// or ')'; a value that only ends with the name, or is shorter than it, is another file, and the import is added.
TEST(ScriptsProjectFile, AnImportNamesTheEnginePropsOnlyAsTheLastPartOfItsPath)
{
    const std::string fileName = "GameEngine.Scripts.Engine.props";
    EXPECT_FALSE(ReconcileAddsThePropsImport(fileName));
    EXPECT_FALSE(ReconcileAddsThePropsImport("Engine/" + fileName));
    EXPECT_FALSE(ReconcileAddsThePropsImport("Engine\\" + fileName));
    EXPECT_FALSE(ReconcileAddsThePropsImport("$(EngineDir)" + fileName));
    EXPECT_TRUE(ReconcileAddsThePropsImport("My" + fileName));
    EXPECT_TRUE(ReconcileAddsThePropsImport(fileName + ".user"));
    EXPECT_TRUE(ReconcileAddsThePropsImport("Engine.props"));
}

TEST(ScriptPackageRestore, ReadsTheRuntimeAssembliesOfTheTarget)
{
    const std::string assets = R"({
      "version": 3,
      "targets": {
        "net10.0": {
          "Humanizer.Core/2.14.1": { "type": "package", "runtime": { "lib/net6.0/Humanizer.dll": {} } },
          "Empty.Shim/1.0.0": { "type": "package", "runtime": { "lib/net10.0/_._": {} } },
          "Other.Project/1.0.0": { "type": "project", "runtime": { "bin/placeholder/Other.Project.dll": {} } }
        }
      },
      "libraries": {
        "Humanizer.Core/2.14.1": { "type": "package", "path": "humanizer.core/2.14.1" },
        "Empty.Shim/1.0.0": { "type": "package", "path": "empty.shim/1.0.0" },
        "Other.Project/1.0.0": { "type": "project", "path": "../Other/Other.csproj" }
      },
      "packageFolders": { "C:\\Users\\dev\\.nuget\\packages\\": {} }
    })";
    std::vector<std::filesystem::path> assemblies;
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(ReadRestoredRuntimeAssemblies(assets, "net10.0", assemblies, warnings, error)) << error;
    EXPECT_TRUE(warnings.empty());
    ASSERT_EQ(assemblies.size(), 1u);
    EXPECT_EQ(assemblies[0],
              (std::filesystem::path("C:\\Users\\dev\\.nuget\\packages\\") / "humanizer.core/2.14.1/lib/net6.0/Humanizer.dll")
                  .lexically_normal());

    assemblies.clear();
    EXPECT_FALSE(ReadRestoredRuntimeAssemblies(assets, "net8.0", assemblies, warnings, error));
    EXPECT_NE(error.find("net8.0"), std::string::npos);
    EXPECT_FALSE(ReadRestoredRuntimeAssemblies("not json", "net10.0", assemblies, warnings, error));
}

// A package with native or platform-specific assets stages its assemblies and is named once in a
// warning with the asset it cannot load.
TEST(ScriptPackageRestore, NativeAssetsAreNamedInAWarning)
{
    const std::string assets = R"({
      "targets": {
        "net10.0": {
          "Data.Sqlite/8.0.0": {
            "type": "package",
            "runtime": { "lib/net8.0/Data.Sqlite.dll": {} },
            "runtimeTargets": {
              "runtimes/win-x64/native/e_sqlite3.dll": { "assetType": "native", "rid": "win-x64" },
              "runtimes/linux-x64/native/libe_sqlite3.so": { "assetType": "native", "rid": "linux-x64" }
            }
          },
          "Placeholder.Native/1.0.0": { "type": "package", "native": { "lib/net10.0/_._": {} } }
        }
      },
      "libraries": {
        "Data.Sqlite/8.0.0": { "type": "package", "path": "data.sqlite/8.0.0" },
        "Placeholder.Native/1.0.0": { "type": "package", "path": "placeholder.native/1.0.0" }
      },
      "packageFolders": { "C:/packages/": {} }
    })";
    std::vector<std::filesystem::path> assemblies;
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(ReadRestoredRuntimeAssemblies(assets, "net10.0", assemblies, warnings, error)) << error;
    EXPECT_EQ(assemblies.size(), 1u);
    ASSERT_EQ(warnings.size(), 1u) << "one warning per package; an empty placeholder is not an asset";
    EXPECT_NE(warnings[0].find("Data.Sqlite 8.0.0"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("runtimes/win-x64/native/e_sqlite3.dll"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("not supported: assemblies load from bytes"), std::string::npos) << warnings[0];
}

// The evaluated references keep the csproj's own Reference files, skip the engine's and the
// framework's, and turn a ProjectReference into a warning that names it and the fix.
TEST(ScriptPackageRestore, EvaluatedReferencesKeepOnlyTheProjectsOwnFiles)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptPackageRestore_References"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "lib", ec);
    {
        std::ofstream(workspaceRoot / "lib" / "Local.dll", std::ios::binary) << "MZ";
    }
    const std::string projectDir = (workspaceRoot / "").string();
    const nlohmann::json evaluation = {
        {"Items",
         {{"Reference",
           {{{"Identity", "Local"},
             {"HintPath", "lib/Local.dll"},
             {"DefiningProjectFullPath", (workspaceRoot / "GameEngine.Scripts.csproj").string()},
             {"DefiningProjectDirectory", projectDir}},
            {{"Identity", "GameEngine.Core"},
             {"HintPath", "C:/Engine/GameEngine.Core.dll"},
             {"DefiningProjectFullPath", (workspaceRoot / "GameEngine.Scripts.Engine.props").string()},
             {"DefiningProjectDirectory", projectDir}},
            {{"Identity", "System.Xml"},
             {"DefiningProjectFullPath", (workspaceRoot / "GameEngine.Scripts.csproj").string()},
             {"DefiningProjectDirectory", projectDir}}}},
          {"ProjectReference", {{{"Identity", "../Tools/Tools.csproj"}, {"FullPath", "C:/Tools/Tools.csproj"}}}}}}};
    std::vector<std::filesystem::path> references;
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(ReadEvaluatedReferences(evaluation.dump(), references, warnings, error)) << error;
    ASSERT_EQ(references.size(), 1u);
    EXPECT_EQ(references[0], (workspaceRoot / "lib" / "Local.dll").lexically_normal());
    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("C:/Tools/Tools.csproj"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("add a Reference to its output assembly"), std::string::npos) << warnings[0];

    std::filesystem::remove(workspaceRoot / "lib" / "Local.dll", ec);
    references.clear();
    EXPECT_FALSE(ReadEvaluatedReferences(evaluation.dump(), references, warnings, error));
    EXPECT_NE(error.find("Local.dll"), std::string::npos) << error;
}

// The evaluation prints UTF-8: a HintPath under a folder whose name holds a Greek and a Hebrew letter, which no
// ANSI code page holds together, names that file.
TEST(ScriptPackageRestore, AHintPathUnderAFolderWithLettersOutsideTheCodePageResolves)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptPackageRestore_Utf8"));
    const std::filesystem::path workspaceRoot = workspace.Path() / PathFromUtf8("\xCE\xA9\xD7\x90");
    std::error_code ec;
    std::filesystem::create_directories(workspaceRoot / "lib", ec);
    {
        std::ofstream(workspaceRoot / "lib" / "Local.dll", std::ios::binary) << "MZ";
    }
    const nlohmann::json evaluation = {
        {"Items",
         {{"Reference",
           {{{"Identity", "Local"},
             {"HintPath", "lib/Local.dll"},
             {"DefiningProjectFullPath", PathToUtf8(workspaceRoot / "GameEngine.Scripts.csproj")},
             {"DefiningProjectDirectory", PathToUtf8(workspaceRoot / "")}}}}}}};
    std::vector<std::filesystem::path> references;
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(ReadEvaluatedReferences(evaluation.dump(), references, warnings, error)) << error;
    ASSERT_EQ(references.size(), 1u);
    EXPECT_EQ(PathToUtf8(references[0]), PathToUtf8((workspaceRoot / "lib" / "Local.dll").lexically_normal()));
}

// The restore result is UTF-8 JSON: a package folder whose name holds a Greek and a Hebrew letter, as under a
// user's profile, resolves the assembly that lies there.
TEST(ScriptPackageRestore, APackageFolderWithLettersOutsideTheCodePageResolves)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptPackageRestore_Folder"));
    const std::filesystem::path packageFolder = workspace.Path() / PathFromUtf8("\xCE\xA9\xD7\x90") / "packages";
    const std::filesystem::path assembly = packageFolder / "humanizer.core" / "2.14.1" / "lib" / "net6.0" / "Humanizer.dll";
    std::error_code ec;
    std::filesystem::create_directories(assembly.parent_path(), ec);
    {
        std::ofstream(assembly, std::ios::binary) << "MZ";
    }
    const nlohmann::ordered_json assets = {
        {"targets",
         {{"net10.0",
           {{"Humanizer.Core/2.14.1", {{"type", "package"}, {"runtime", {{"lib/net6.0/Humanizer.dll", nlohmann::json::object()}}}}}}}}},
        {"libraries", {{"Humanizer.Core/2.14.1", {{"type", "package"}, {"path", "humanizer.core/2.14.1"}}}}},
        {"packageFolders", {{PathToUtf8(packageFolder) + "/", nlohmann::json::object()}}}};
    std::vector<std::filesystem::path> assemblies;
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(ReadRestoredRuntimeAssemblies(assets.dump(), "net10.0", assemblies, warnings, error)) << error;
    ASSERT_EQ(assemblies.size(), 1u);
    EXPECT_EQ(PathToUtf8(assemblies[0]), PathToUtf8(assembly.lexically_normal()));
}

// A restore the compile cancels stops, and the compile error says why.
TEST(ScriptPackageRestore, ACancelledRestoreStopsWithItsMessage)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptPackageRestore_Cancel"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    std::string text = ScriptsProjectFile::NewProjectText();
    ScriptsProjectFile::SetPackageReference(text, {"GeTestCancelled", "1.0.0"});
    {
        std::ofstream(workspaceRoot / "GameEngine.Scripts.csproj", std::ios::binary) << text;
        // One empty local source, so a restore that is not stopped never reaches the network.
        std::ofstream(workspaceRoot / "nuget.config", std::ios::binary)
            << "<configuration><packageSources><clear /><add key=\"local\" value=\"feed\" /></packageSources>"
               "</configuration>\n";
    }
    const std::atomic<bool> cancelled{true};
    const ScriptPackageRestoreResult result =
        RestoreScriptPackages(workspaceRoot / "GameEngine.Scripts.csproj", workspaceRoot / "Dependencies", "", &cancelled);
    EXPECT_FALSE(result.Success);
    EXPECT_TRUE(result.Stopped) << "a stop by a newer compile is logged as information, not as an error";
    EXPECT_NE(result.Error.find("was stopped: a newer compile replaced this one"), std::string::npos) << result.Error;
}

// A package's runtime assembly is read when its suffix is in capitals (Shouty.DLL).
TEST(ScriptPackageRestore, ARuntimeAssemblyWithItsSuffixInCapitalsIsRead)
{
    const std::string assets = R"({
      "targets": { "net10.0": { "Shouty/1.0.0": { "type": "package", "runtime": { "lib/net8.0/Shouty.DLL": {} } } } },
      "libraries": { "Shouty/1.0.0": { "type": "package", "path": "shouty/1.0.0" } },
      "packageFolders": { "packages": {} }
    })";
    std::vector<std::filesystem::path> assemblies;
    std::vector<std::string> warnings;
    std::string error;
    ASSERT_TRUE(ReadRestoredRuntimeAssemblies(assets, "net10.0", assemblies, warnings, error)) << error;
    ASSERT_EQ(assemblies.size(), 1u);
    EXPECT_EQ(PathToUtf8(assemblies[0].filename()), "Shouty.DLL");
}

// A restore deletes the assemblies in Dependencies that it does not stage, with their suffix in any letter case.
TEST(ScriptPackageRestore, ARestoreDeletesAStaleAssemblyWithItsSuffixInCapitals)
{
    const TestUtils::ScopedTempDir workspace(TestUtils::MakeUniqueTempDirectory("GE_ScriptPackageRestore_Stale"));
    const std::filesystem::path& workspaceRoot = workspace.Path();
    const std::string text = ScriptsProjectFile::NewProjectText();
    ASSERT_FALSE(ScriptsProjectFile::DeclaresReferenceItems(text)) << "the restore must stage nothing, without dotnet";
    const std::filesystem::path dependencies = workspaceRoot / "Dependencies";
    std::filesystem::create_directories(dependencies);
    std::ofstream(workspaceRoot / "GameEngine.Scripts.csproj", std::ios::binary) << text;
    for (const char* name : {"Stale.DLL", "Old.dll", "Notes.txt"})
        std::ofstream(dependencies / name, std::ios::binary) << "x";

    const ScriptPackageRestoreResult result =
        RestoreScriptPackages(workspaceRoot / "GameEngine.Scripts.csproj", dependencies, "", nullptr);
    ASSERT_TRUE(result.Success) << result.Error;
    EXPECT_FALSE(std::filesystem::exists(dependencies / "Stale.DLL"));
    EXPECT_FALSE(std::filesystem::exists(dependencies / "Old.dll"));
    EXPECT_TRUE(std::filesystem::exists(dependencies / "Notes.txt")) << "only assemblies are deleted";
}

namespace
{
// A staged Foo.dll over an earlier copy spelled Foo.DLL: the cleanup asks the disk whether the two names are one file.
struct StagedOverAnEarlierSpelling
{
    TestUtils::ScopedTempDir Workspace{TestUtils::MakeUniqueTempDirectory("GE_ScriptPackageRestore_Spelling")};
    std::filesystem::path Dependencies = Workspace.Path() / "Dependencies";
    std::filesystem::path Source = Workspace.Path() / "Package" / "Foo.dll";

    StagedOverAnEarlierSpelling()
    {
        std::filesystem::create_directories(Dependencies);
        std::filesystem::create_directories(Source.parent_path());
        std::ofstream(Dependencies / "Foo.DLL", std::ios::binary) << "old";
        std::ofstream(Source, std::ios::binary) << "new";
    }

    bool VolumeIgnoresCase() const
    {
        std::error_code ec;
        return std::filesystem::exists(Dependencies / "foo.dll", ec);
    }
};
} // namespace

// Where the volume ignores case, the staged assembly can keep the earlier spelling, and it stays.
TEST(ScriptPackageRestore, AStagedAssemblyThatKeepsAnEarlierSpellingStays)
{
    const StagedOverAnEarlierSpelling fixture;
    if (!fixture.VolumeIgnoresCase())
        GTEST_SKIP() << "the volume tells names apart by case: Foo.DLL is another file than the staged Foo.dll";
    std::vector<std::filesystem::path> staged;
    std::string error;
    ASSERT_TRUE(StageAssemblies({fixture.Source}, fixture.Dependencies, staged, error)) << error;
    std::ifstream copy(fixture.Dependencies / "Foo.dll", std::ios::binary);
    ASSERT_TRUE(copy.is_open()) << "the staged assembly was deleted as stale";
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(copy), {}), "new");
}

// Where the volume tells names apart by case, the earlier Foo.DLL is another file, and it goes.
TEST(ScriptPackageRestore, AnEarlierSpellingOfAStagedAssemblyGoesWhereCaseCounts)
{
    const StagedOverAnEarlierSpelling fixture;
    if (fixture.VolumeIgnoresCase())
        GTEST_SKIP() << "the volume ignores case: Foo.DLL and the staged Foo.dll are one file";
    std::vector<std::filesystem::path> staged;
    std::string error;
    ASSERT_TRUE(StageAssemblies({fixture.Source}, fixture.Dependencies, staged, error)) << error;
    EXPECT_TRUE(std::filesystem::exists(fixture.Dependencies / "Foo.dll"));
    EXPECT_FALSE(std::filesystem::exists(fixture.Dependencies / "Foo.DLL"));
}
