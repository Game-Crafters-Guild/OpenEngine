// The [include] sections of the files a scene load reads: a subscene and a prefab file expand their
// includes as a top scene does, with the same errors.

#include "AssetCore/GUID.h"
#include "Components/Name.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneIO.h"
#include "CaseSensitiveVolume.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace
{

// A resolver whose asset sources are the project folder and one package folder, as the engine's are the project's
// assets and its packages. It names no asset root and resolves no path, so a path resolves relative to the file
// that names it.
class ProjectAndPackageResolver final : public Scene::ISceneAssetResolver
{
  public:
    std::filesystem::path project;
    std::filesystem::path package;

    std::filesystem::path GetAssetRoot() const override { return {}; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path&) const override { return {}; }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
    bool TryGetPathAndType(const GUID&, std::filesystem::path&, AssetType&) const override { return false; }
    bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {project, package}; }
};

class SceneIncludeExpansionTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Folder = TestUtils::MakeUniqueTempDirectory("SceneIncludeExpansionTests");
        m_Outside = TestUtils::MakeUniqueTempDirectory("SceneIncludeExpansionTestsOutside");
        m_Package = TestUtils::MakeUniqueTempDirectory("SceneIncludeExpansionTestsPackage");
        // A folder beside the project whose name starts with the project folder's name: it is not in the project.
        m_Sibling = m_Folder.parent_path() / PathFromUtf8(PathToUtf8(m_Folder.filename()) + "2");
        std::filesystem::create_directories(m_Sibling);
        m_Resolver.project = m_Folder;
        m_Resolver.package = m_Package;
        std::ofstream(m_Outside / "Shared.scene", std::ios::binary) << kSharedScene;
        std::ofstream(m_Sibling / "Shared.scene", std::ios::binary) << kSharedScene;
    }

    // A folder link that a test made goes first, so no removal goes through it. The extended-length form removes a
    // folder whose path is longer than 260 characters.
    void TearDown() override
    {
        std::error_code ec;
        if (!m_Link.empty())
            std::filesystem::remove(FileSystem::ExtendedLengthPath(m_Link), ec);
        for (const std::filesystem::path& folder : {m_Folder, m_Outside, m_Package, m_Sibling})
            std::filesystem::remove_all(FileSystem::ExtendedLengthPath(folder), ec);
    }

    // A folder of `length` characters under `root`, made in the form that passes the path limit of the system.
    static std::filesystem::path MakeLongFolder(const std::filesystem::path& root, std::size_t length)
    {
        const std::filesystem::path folder = TestUtils::FolderOfLength(root, length);
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(folder));
        return folder;
    }

    // A file that an include merges.
    static constexpr std::string_view kSharedScene = "[scene name=\"Shared\" version=1]\n";

    // The error of a load of a file whose [include] on line 2 names `shown`, outside the project's assets and its
    // packages. With `linkTarget`, the path leads through a link to that file.
    static std::string OutsideError(std::string_view includerFile, std::string_view includer, std::string_view shown,
                                    std::string_view linkTarget = {})
    {
        const std::string where = linkTarget.empty()
                                      ? std::string(", which is outside")
                                      : ", which leads through a link to " + std::string(linkTarget) + ", outside";
        return std::string(includerFile) + ":2: The [include] on line 2 of " + std::string(includer) + " names " +
               std::string(shown) + where +
               " the project's assets and its packages. Move the file into the project's assets or into a package, "
               "or remove the [include], then load again.";
    }

    // Loads a top scene, Direct.scene, whose second line is `includeLine`, then a scene whose subscene, Area.scene,
    // has the same second line. Expects each file to be refused, because the include of `shown` is outside the
    // project's assets.
    void ExpectRefusedInTopSceneAndSubscene(const std::string& includeLine, const std::string& shown,
                                            std::string_view linkTarget = {})
    {
        const std::string text = "[scene name=\"Included\" version=1]\n" + includeLine + "\n";
        EXPECT_EQ(LoadError(Write("Direct.scene", text)), OutsideError("Direct.scene", "Direct.scene", shown, linkTarget));
        Write("Area.scene", text);
        EXPECT_EQ(ErrorOfTheSubscene("Area.scene"), OutsideError("Area.scene", "Area.scene", shown, linkTarget));
    }

    std::filesystem::path Write(const std::string& file, std::string_view text)
    {
        const std::filesystem::path path = (m_Folder / PathFromUtf8(file)).lexically_normal();
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        return path;
    }

    // A load through the resolver whose sources are the project folder and the package folder. Errors name a file
    // relative to the project folder.
    Scene::SceneInstantiateResult Load(const std::filesystem::path& scene)
    {
        Scene::SceneReadOptions options{};
        options.ProjectRoot = m_Folder;
        options.AssetResolver = &m_Resolver;
        return Scene::ReadSceneInto(m_World, scene, options);
    }

    // The error of a load of `scene` that fails, as "<file relative to the folder>:<line>: <message>".
    std::string LoadError(const std::filesystem::path& scene)
    {
        const auto loaded = Load(scene);
        if (loaded)
        {
            ADD_FAILURE() << PathToUtf8(scene.filename()) << " loads";
            return {};
        }
        return PathToUtf8(loaded.Error->file.lexically_relative(m_Folder)) + ":" +
               std::to_string(loaded.Error->line) + ": " + loaded.Error->message;
    }

    // The error in the load report of `scene`, which places one file that does not load, as LoadError gives it. The row
    // says before it what the scene has not: `effect`.
    std::string ErrorOfThePlacedFile(const std::filesystem::path& scene, const std::string& effect)
    {
        const auto loaded = Load(scene);
        const std::vector<Scene::SceneDegradation::Skip>& rows = loaded.Degradation.skips;
        if (!loaded || rows.size() != 1 || !rows[0].message.starts_with(effect))
        {
            ADD_FAILURE() << (!loaded           ? loaded.Error->message
                              : rows.size() == 1 ? rows[0].message
                                                 : std::to_string(rows.size()) + " rows");
            return {};
        }
        return rows[0].message.substr(effect.size());
    }

    // The same for a scene with the subscene `area`.
    std::string ErrorOfTheSubscene(const std::string& area)
    {
        return ErrorOfThePlacedFile(
            Write("Top.scene", "[scene name=\"Top\" version=1]\n[resource id=\"area\" path=\"" + area +
                                   "\"]\n[subscene id=\"area\" source=\"area\"]\nenabled = true\n"),
            "the subscene has no objects, because its file did not load: ");
    }

    // The count of the world's entities named `name`.
    std::size_t CountNamed(std::string_view name)
    {
        std::size_t count = 0;
        m_World.Query<ECS::Read<Components::Name>>().Each(
            [&count, name](ECS::EntityHandle, const Components::Name& entityName) { count += entityName.View() == name; });
        return count;
    }

    // Loads a top scene, Direct.scene, whose second line is `includeLine`, then a scene whose subscene, Area.scene,
    // has the same second line. Expects from each load the error that `expected` gives for the file of that
    // load's [include] line.
    void ExpectSubsceneFailsAsTopScene(std::string_view includeLine, std::string (*expected)(std::string_view includer))
    {
        const std::string text = "[scene name=\"Included\" version=1]\n" + std::string(includeLine) + "\n";
        EXPECT_EQ(LoadError(Write("Direct.scene", text)), expected("Direct.scene"));
        Write("Area.scene", text);
        EXPECT_EQ(ErrorOfTheSubscene("Area.scene"), expected("Area.scene"));
    }

    std::filesystem::path m_Folder;
    std::filesystem::path m_Outside;
    std::filesystem::path m_Package;
    std::filesystem::path m_Sibling;
    std::filesystem::path m_Link; // a folder link that the test made, removed before its folder
    ProjectAndPackageResolver m_Resolver;
    ECS::World m_World;
};

constexpr std::string_view kPartsScene = "[scene name=\"Parts\" version=1]\n"
                                         "[resource id=\"thing\" path=\"Thing.prefab\"]\n";
constexpr std::string_view kThingPrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "Name.value = \"Included thing\"\n";

// A subscene in another folder includes a file beside it: the include path and the included resource's
// path are relative to the subscene's file, as a top scene's are relative to its own.
TEST_F(SceneIncludeExpansionTests, ASubsceneExpandsItsIncludesRelativeToItsOwnFile)
{
    Write("Areas/Parts.scene", kPartsScene);
    Write("Areas/Thing.prefab", kThingPrefab);
    Write("Areas/Area.scene", "[scene name=\"Area\" version=1]\n"
                              "[include path=\"Parts.scene\"]\n"
                              "[prefab id=\"thing\" source=\"thing\"]\n");
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[resource id=\"area\" path=\"Areas/Area.scene\"]\n"
                                                "[subscene id=\"area\" source=\"area\"]\n"
                                                "enabled = true\n"));

    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Included thing"), 1u);
}

// A scene includes a file in another folder, and that file includes a file in a folder below its own. Each
// include path is relative to the file that holds it. With no asset root, as in this fixture, a merged
// resource path is relative to the scene that the includes merge into.
TEST_F(SceneIncludeExpansionTests, AnIncludeInAnotherFolderExpandsItsIncludesRelativeToItsOwnFile)
{
    Write("Areas/Parts/Parts.scene", kPartsScene);
    Write("Thing.prefab", kThingPrefab);
    Write("Areas/Mid.scene", "[scene name=\"Mid\" version=1]\n[include path=\"Parts/Parts.scene\"]\n");
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[include path=\"Areas/Mid.scene\"]\n"
                                                "[prefab id=\"thing\" source=\"thing\"]\n"));

    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Included thing"), 1u);
}

// A prefab file that a scene places includes the resource of the prefab it nests.
TEST_F(SceneIncludeExpansionTests, APrefabFilePlacedByASceneExpandsItsIncludes)
{
    Write("Parts.scene", kPartsScene);
    Write("Thing.prefab", kThingPrefab);
    Write("Outer.prefab", "[prefab version=1]\n"
                          "[include path=\"Parts.scene\"]\n"
                          "[entity id=\"root\"]\n"
                          "[prefab id=\"inner\" source=\"thing\" parent=\"root\"]\n");
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[resource id=\"outer\" path=\"Outer.prefab\"]\n"
                                                "[prefab id=\"outer\" source=\"outer\"]\n"));

    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Included thing"), 1u);
}

// The error names the file that holds the [include] line, and that line.
TEST_F(SceneIncludeExpansionTests, AMissingIncludeInASubsceneFailsAsInATopScene)
{
    ExpectSubsceneFailsAsTopScene("[include path=\"Missing.scene\"]",
                                  [](std::string_view includer)
                                  {
                                      return std::string(includer) + ":2: The [include] on line 2 of " +
                                             std::string(includer) +
                                             " names Missing.scene, which cannot be read. Restore the file, or "
                                             "remove the [include], then load again.";
                                  });
}

// The path in the [include] line of a backup is relative to the scene, and the line itself is in the backup: the error
// names the file that holds the line to remove.
TEST_F(SceneIncludeExpansionTests, AMissingIncludeInABackupNamesTheBackup)
{
    const std::string text = "[scene name=\"Yard\" version=1]\n[include path=\"Shared/Missing.scene\"]\n";
    Scene::SceneReadOptions options{};
    options.ProjectRoot = m_Folder;
    options.AssetResolver = &m_Resolver;
    options.CopyOf = Write("Scenes/Yard.scene", text);
    const std::filesystem::path backup = Write("Backups/Yard.backup.scene", text);
    const Scene::SceneReadResult read = Scene::ReadSceneDocument(backup, options);

    ASSERT_FALSE(read);
    EXPECT_EQ(read.Error->file, backup);
    EXPECT_EQ(read.Error->line, 2);
    EXPECT_EQ(read.Error->message, "The [include] on line 2 of Backups/Yard.backup.scene names "
                                   "Scenes/Shared/Missing.scene, which cannot be read. Restore the file, or remove "
                                   "the [include], then load again.");
}

// An include path in code page 437 (0x82 for e-acute) is not UTF-8 text: the parse stops at its line with the
// fix, on every platform, and does not take the bytes as a path.
TEST_F(SceneIncludeExpansionTests, AnIncludePathThatIsNotUtf8FailsAtItsLineWithTheFix)
{
    ExpectSubsceneFailsAsTopScene("[include path=\"Caf\x82.scene\"]",
                                  [](std::string_view includer)
                                  {
                                      return std::string(includer) +
                                             ":2: Line 2: the path of the [include] is not valid UTF-8 text; save " +
                                             std::string(includer) + " as UTF-8 text, then load again";
                                  });
}

// Two files that include each other: the load of a subscene that includes one ends with the top scene's
// cycle error, at the [include] line that closes the loop.
TEST_F(SceneIncludeExpansionTests, ACyclicIncludeInASubsceneFailsAsInATopScene)
{
    Write("CycleA.scene", "[scene name=\"A\" version=1]\n[include path=\"CycleB.scene\"]\n");
    Write("CycleB.scene", "[scene name=\"B\" version=1]\n[include path=\"CycleA.scene\"]\n");
    ExpectSubsceneFailsAsTopScene("[include path=\"CycleA.scene\"]",
                                  [](std::string_view)
                                  {
                                      return std::string("CycleB.scene:2: Include cycle: CycleA.scene includes "
                                                         "CycleB.scene includes CycleA.scene. Remove the [include] "
                                                         "on line 2 of CycleB.scene, which closes the loop.");
                                  });
}

// A scene includes two files that both include one shared file. The shared file is merged once: its
// resource exists once, and the scene loads.
TEST_F(SceneIncludeExpansionTests, AFileThatTwoIncludesIncludeIsMergedOnce)
{
    Write("Shared.scene", kPartsScene);
    Write("Thing.prefab", kThingPrefab);
    Write("Left.scene", "[scene name=\"Left\" version=1]\n[include path=\"Shared.scene\"]\n");
    Write("Right.scene", "[scene name=\"Right\" version=1]\n[include path=\"Shared.scene\"]\n");
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[include path=\"Left.scene\"]\n"
                                                "[include path=\"Right.scene\"]\n"
                                                "[prefab id=\"thing\" source=\"thing\"]\n"));

    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Included thing"), 1u);
}

// Two includes name one file in two letter cases. Where the volume of the test folder ignores letter case, both
// spellings open the one file, so it is merged once and the scene loads.
TEST_F(SceneIncludeExpansionTests, AFileThatTwoIncludesNameInTwoLetterCasesIsMergedOnce)
{
    Write("Shared.scene", kPartsScene);
    std::error_code ec;
    if (!std::filesystem::equivalent(m_Folder / "shared.scene", m_Folder / "Shared.scene", ec))
        GTEST_SKIP() << "The volume of the temporary folder tells letter cases apart.";
    Write("Thing.prefab", kThingPrefab);
    Write("Left.scene", "[scene name=\"Left\" version=1]\n[include path=\"Shared.scene\"]\n");
    Write("Right.scene", "[scene name=\"Right\" version=1]\n[include path=\"shared.scene\"]\n");
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[include path=\"Left.scene\"]\n"
                                                "[include path=\"Right.scene\"]\n"
                                                "[prefab id=\"thing\" source=\"thing\"]\n"));

    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Included thing"), 1u);
}

// A folder whose name no single code page holds (U+65E5 and U+0416, as UTF-8). A scene that includes a file
// in it loads, and the error of an include of a missing file in it names the folder as the scene spells it.
TEST_F(SceneIncludeExpansionTests, AnIncludeInAFolderWithANameOutsideAsciiLoadsAndItsErrorNamesTheFolder)
{
    const std::string folder = "\xE6\x97\xA5\xD0\x96";
    Write(folder + "/Parts.scene", kPartsScene);
    Write("Thing.prefab", kThingPrefab);
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[include path=\"" + folder + "/Parts.scene\"]\n"
                                                "[prefab id=\"thing\" source=\"thing\"]\n"));
    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Included thing"), 1u);

    EXPECT_EQ(LoadError(Write("Gone.scene", "[scene name=\"Gone\" version=1]\n"
                                            "[include path=\"" + folder + "/Gone.scene\"]\n")),
              "Gone.scene:2: The [include] on line 2 of Gone.scene names " + folder +
                  "/Gone.scene, which cannot be read. Restore the file, or remove the [include], then load again.");
}

// A scene includes two files that declare one resource id. The error names the scene and the line of the
// second [include], with the fix.
TEST_F(SceneIncludeExpansionTests, TwoIncludedFilesThatDeclareOneResourceIdFailAtTheSecondInclude)
{
    Write("Parts/First.scene", kPartsScene);
    Write("Parts/Second.scene", kPartsScene);
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                           "[include path=\"Parts/First.scene\"]\n"
                                           "[include path=\"Parts/Second.scene\"]\n")),
              "Top.scene:3: The [include] on line 3 of Top.scene names Parts/Second.scene, which declares [resource] "
              "id \"thing\" again: Top.scene or an earlier include already declares it. Rename the id in one of the "
              "files, or remove one [include].");
}

// A scene includes two files that declare one [embed] id. The error names the scene and the line of the
// second [include], with the fix.
TEST_F(SceneIncludeExpansionTests, TwoIncludedFilesThatDeclareOneEmbedIdFailAtTheSecondInclude)
{
    constexpr std::string_view paint = "[scene name=\"Paint\" version=1]\n"
                                       "[embed id=\"paint\" type=\"Material\"]\n"
                                       "roughness = 0.4\n";
    Write("Parts/First.scene", paint);
    Write("Parts/Second.scene", paint);
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                           "[include path=\"Parts/First.scene\"]\n"
                                           "[include path=\"Parts/Second.scene\"]\n")),
              "Top.scene:3: The [include] on line 3 of Top.scene names Parts/Second.scene, which declares [embed] id "
              "\"paint\" again: Top.scene or an earlier include already declares it. Rename the id in one of the "
              "files, or remove one [include].");
}

// An included file that does not parse. The error names the included file and its own line, with the fix.
TEST_F(SceneIncludeExpansionTests, AnIncludedFileThatDoesNotParseFailsAtItsOwnLine)
{
    Write("Parts/Broken.scene", "[scene name=\"Broken\" version=1]\n[include]\n");
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"Parts/Broken.scene\"]\n")),
              "Parts/Broken.scene:2: The [include] on line 2 of Top.scene names Parts/Broken.scene, which cannot be "
              "parsed: Missing include path at line 2. Correct the file, or remove the [include], then load again.");
}

// An included file with an [entity] section. The error names the included file and the line of that section,
// with the fix.
TEST_F(SceneIncludeExpansionTests, AnIncludedFileWithEntityContentFailsAtThatSection)
{
    Write("Parts/Props.scene", "[scene name=\"Props\" version=1]\n"
                               "[resource id=\"thing\" path=\"Thing.prefab\"]\n"
                               "[entity id=\"lamp\"]\n");
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"Parts/Props.scene\"]\n")),
              "Parts/Props.scene:3: The [include] on line 2 of Top.scene names Parts/Props.scene, which has entity "
              "content on line 3: an [include] merges only [resource] and [embed] sections. Move that content into a "
              "scene or prefab file, or remove the [include].");
}

// Two files of one name in two folders include each other. The cycle error names each file relative to the
// project, so the two files read apart.
TEST_F(SceneIncludeExpansionTests, ACycleThroughTwoFilesOfOneNameNamesEachByItsFolder)
{
    Write("A/Parts.scene", "[scene name=\"A\" version=1]\n[include path=\"../B/Parts.scene\"]\n");
    Write("B/Parts.scene", "[scene name=\"B\" version=1]\n[include path=\"../A/Parts.scene\"]\n");
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"A/Parts.scene\"]\n")),
              "B/Parts.scene:2: Include cycle: A/Parts.scene includes B/Parts.scene includes A/Parts.scene. Remove "
              "the [include] on line 2 of B/Parts.scene, which closes the loop.");
}

// Link1.scene to Link32.scene each include the next one. A chain of 32 files loads; Top.scene, which includes
// Link1.scene, makes it 33 files, and the error at the 32nd file names the whole chain, with the fix.
TEST_F(SceneIncludeExpansionTests, AnIncludeChainOfMoreThan32FilesFailsAtThe32ndFile)
{
    std::string chain = "Top.scene";
    for (int link = 1; link <= 32; ++link)
    {
        const std::string name = "Link" + std::to_string(link) + ".scene";
        const std::string next = link < 32 ? "[include path=\"Link" + std::to_string(link + 1) + ".scene\"]\n" : "";
        Write(name, "[scene name=\"Link\" version=1]\n" + next);
        chain += " includes " + name;
    }
    ASSERT_TRUE(Load(m_Folder / "Link1.scene"));

    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"Link1.scene\"]\n")),
              "Link31.scene:2: The [include] on line 2 of Link31.scene names Link32.scene, past the limit of 32 files "
              "in one include chain: " + chain + ". Each file of the chain is a different file: include the shared "
              "files from fewer levels.");
}

// A folder link in the project that leads back to the project folder gives the top scene a second spelling. The
// cycle check names a file by its place on disk, so the [include] of the top scene through the link is a cycle at
// its first repeat, not a chain of new spellings that runs to the limit of 32 files.
TEST_F(SceneIncludeExpansionTests, AnIncludeThroughAFolderLinkToItsOwnParentIsACycleAtItsFirstRepeat)
{
    std::error_code ec;
    std::filesystem::create_directory_symlink(m_Folder, m_Folder / "Loop", ec);
    if (ec)
        GTEST_SKIP() << "This process cannot make a folder link: " << ec.message();
    m_Link = m_Folder / "Loop";
    const std::string throughLink = PathToUtf8(std::filesystem::path("Loop") / "Top.scene");
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"Loop/Top.scene\"]\n")),
              "Top.scene:2: Include cycle: Top.scene includes " + throughLink +
                  ". Remove the [include] on line 2 of Top.scene, which closes the loop.");
}

// An [include] by an absolute path to a file outside the project: a top scene with it does not load, and a subscene
// with it has no objects. The error names the file by its name only: no path of the user's machine goes into the log.
TEST_F(SceneIncludeExpansionTests, AnIncludeByAnAbsolutePathOutsideTheProjectFails)
{
    const std::string shared = (m_Outside / "Shared.scene").lexically_normal().generic_string();
    ExpectRefusedInTopSceneAndSubscene("[include path=\"" + shared + "\"]", "Shared.scene");
}

// An [include] that climbs out of the project with `..`: a top scene with it does not load, and a subscene with it has
// no objects.
TEST_F(SceneIncludeExpansionTests, AnIncludeThatClimbsOutOfTheProjectFails)
{
    ExpectRefusedInTopSceneAndSubscene("[include path=\"../" + PathToUtf8(m_Outside.filename()) + "/Shared.scene\"]",
                                       "Shared.scene");
}

// A folder beside the project whose name starts with the project folder's name is outside the project.
TEST_F(SceneIncludeExpansionTests, AnIncludeOfAFolderWhoseNameStartsWithTheProjectFoldersNameFails)
{
    ExpectRefusedInTopSceneAndSubscene("[include path=\"../" + PathToUtf8(m_Sibling.filename()) + "/Shared.scene\"]",
                                       "Shared.scene");
}

// A prefab file with an [include] of a file outside the project: an instance of it has no parts.
TEST_F(SceneIncludeExpansionTests, APrefabFileThatIncludesAFileOutsideTheProjectFails)
{
    Write("Outer.prefab", "[prefab version=1]\n[include path=\"../" + PathToUtf8(m_Outside.filename()) +
                              "/Shared.scene\"]\n[entity id=\"root\"]\n");
    EXPECT_EQ(ErrorOfThePlacedFile(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                      "[resource id=\"outer\" path=\"Outer.prefab\"]\n"
                                                      "[prefab id=\"outer\" source=\"outer\"]\n"),
                                   "the instance has no parts, because its prefab did not load: "),
              OutsideError("Outer.prefab", "Outer.prefab", "Shared.scene"));
}

// A scene follows an [include] into a mounted package. The file of a subscene in the package does not load, because its
// own [include] climbs out of the package and the project. The error names the include relative to the package folder.
TEST_F(SceneIncludeExpansionTests, AnIncludeIntoAMountedPackageIsFollowedAndAPackageFileThatClimbsOutFails)
{
    std::ofstream(m_Package / "Shared.scene", std::ios::binary) << kSharedScene;
    const auto followed = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"" +
                                                      (m_Package / "Shared.scene").generic_string() + "\"]\n"));
    EXPECT_TRUE(followed) << followed.Error->message;

    const std::filesystem::path area = (m_Package / "Area.scene").lexically_normal();
    std::ofstream(area, std::ios::binary) << "[scene name=\"Area\" version=1]\n[include path=\"../" +
                                                 PathToUtf8(m_Outside.filename()) + "/Shared.scene\"]\n";
    EXPECT_EQ(ErrorOfTheSubscene(area.generic_string()), OutsideError(PathToUtf8(area), "Area.scene", "Shared.scene"));
}

// A folder link in the project leads outside it. The file that the link resolves to decides, so a top scene
// with the [include] does not load, a subscene with it has no objects, and the error says that the path leads through a
// link.
TEST_F(SceneIncludeExpansionTests, AnIncludeThroughAFolderLinkThatLeadsOutOfTheProjectFails)
{
    std::error_code ec;
    std::filesystem::create_directory_symlink(m_Outside, m_Folder / "Linked", ec);
    if (ec)
        GTEST_SKIP() << "This process cannot make a folder link: " << ec.message();
    ExpectRefusedInTopSceneAndSubscene("[include path=\"Linked/Shared.scene\"]",
                                       PathToUtf8(std::filesystem::path("Linked") / "Shared.scene"), "Shared.scene");
}

// A folder link in the project at a path longer than 260 characters leads outside it. A read opens such a path in
// the extended-length form, which follows the link, so the [include] stops the load, by a relative and by an
// absolute path. A file at such a path in the project loads.
TEST_F(SceneIncludeExpansionTests, AnIncludeThroughAFolderLinkPastThePathLimitThatLeadsOutOfTheProjectFails)
{
    const std::filesystem::path deep = MakeLongFolder(m_Folder / "Deep", 300);
    std::error_code ec;
    std::filesystem::create_directory_symlink(m_Outside, FileSystem::ExtendedLengthPath(deep / "Linked"), ec);
    if (ec)
        GTEST_SKIP() << "This process cannot make a folder link: " << ec.message();
    m_Link = deep / "Linked";
    const std::string shown = PathToUtf8((m_Link / "Shared.scene").lexically_relative(m_Folder));
    ExpectRefusedInTopSceneAndSubscene("[include path=\"" + shown + "\"]", shown, "Shared.scene");
    ExpectRefusedInTopSceneAndSubscene("[include path=\"" + PathToUtf8(m_Link / "Shared.scene") + "\"]", shown,
                                       "Shared.scene");

    const std::filesystem::path inside = deep / "Inside.scene";
    std::ofstream(FileSystem::ExtendedLengthPath(inside), std::ios::binary) << kSharedScene;
    for (const std::filesystem::path& spelled : {inside.lexically_relative(m_Folder), inside})
    {
        const auto loaded =
            Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"" + PathToUtf8(spelled) + "\"]\n"));
        EXPECT_TRUE(loaded) << loaded.Error->message;
    }
}

// A package folder at a path longer than 260 characters, and an [include] of a missing file in it that spells the
// folder in another letter case. The folders above a missing file resolve only within 260 characters, so only the
// compare that ignores letter case places the file in the package: the error says that the file cannot be read.
TEST_F(SceneIncludeExpansionTests, AMissingIncludeInAPackagePastThePathLimitSpelledInAnotherCaseCannotBeRead)
{
#ifndef _WIN32
    GTEST_SKIP() << "Only Windows resolves a plain path within 260 characters (PathAsOnDisk).";
#else
    m_Resolver.package = MakeLongFolder(m_Package / "Deep", 300);
    const std::string otherCase = ToUpperAscii(PathToUtf8(m_Resolver.package.lexically_relative(m_Package)));
    std::error_code ec;
    if (!std::filesystem::equivalent(FileSystem::ExtendedLengthPath(m_Package / PathFromUtf8(otherCase)),
                                     FileSystem::ExtendedLengthPath(m_Resolver.package), ec))
        GTEST_SKIP() << "The volume of the temporary folder tells letter cases apart.";
    const std::string missing = PathToUtf8(m_Package / PathFromUtf8(otherCase) / "Missing.scene");
    ExpectSubsceneFailsAsTopScene("[include path=\"" + missing + "\"]",
                                  [](std::string_view includer)
                                  {
                                      return std::string(includer) + ":2: The [include] on line 2 of " +
                                             std::string(includer) +
                                             " names Missing.scene, which cannot be read. Restore the file, or "
                                             "remove the [include], then load again.";
                                  });
#endif
}

// A reserved device name opens a device in any folder, and the resolve names no file for it, so the [include]
// stops the load.
TEST_F(SceneIncludeExpansionTests, AnIncludeOfAReservedDeviceNameFails)
{
#ifndef _WIN32
    GTEST_SKIP() << "Only Windows opens a device by a reserved name in any folder.";
#else
    ExpectSubsceneFailsAsTopScene("[include path=\"NUL\"]",
                                  [](std::string_view includer)
                                  {
                                      return std::string(includer) + ":2: The [include] on line 2 of " +
                                             std::string(includer) +
                                             " names NUL, whose place on disk cannot be resolved, so the load cannot "
                                             "tell whether it is in the project's assets or its packages. Name a "
                                             "file in the project's assets or in a package by a path that goes "
                                             "through no link, or remove the [include], then load again.";
                                  });
#endif
}

// A control character in an include path (0x01 here) stops the parse at its line with the fix: the system would
// open another file than the line names.
TEST_F(SceneIncludeExpansionTests, AnIncludePathWithAControlCharacterFailsAtItsLineWithTheFix)
{
    ExpectSubsceneFailsAsTopScene("[include path=\"Parts\x01.scene\"]",
                                  [](std::string_view includer)
                                  {
                                      return std::string(includer) +
                                             ":2: Line 2: the path of the [include] holds a control character; remove "
                                             "it from the path, then load again";
                                  });
}

// An included file whose own [include] path is not UTF-8 text. The error states each fix once and "then load
// again" once.
TEST_F(SceneIncludeExpansionTests, AnIncludedFileWithAnIncludePathThatIsNotUtf8SaysThenLoadAgainOnce)
{
    Write("Parts/Bad.scene", "[scene name=\"Bad\" version=1]\n[include path=\"Caf\x82.scene\"]\n");
    EXPECT_EQ(LoadError(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"Parts/Bad.scene\"]\n")),
              "Parts/Bad.scene:2: The [include] on line 2 of Top.scene names Parts/Bad.scene, which cannot be parsed: "
              "Line 2: the path of the [include] is not valid UTF-8 text; save Bad.scene as UTF-8 text. Correct the "
              "file, or remove the [include], then load again.");
}

// On a volume that ignores letter case, the project folder spelled in another case is the project folder: the
// [include] is followed.
TEST_F(SceneIncludeExpansionTests, AnIncludeThatSpellsTheProjectFolderInAnotherCaseIsFollowedWhereTheVolumeIgnoresCase)
{
    std::string otherCase = PathToUtf8(m_Folder.filename());
    for (char& c : otherCase)
        c = std::islower(static_cast<unsigned char>(c)) ? static_cast<char>(std::toupper(static_cast<unsigned char>(c)))
                                                        : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::error_code ec;
    if (!std::filesystem::equivalent(m_Folder.parent_path() / PathFromUtf8(otherCase), m_Folder, ec))
        GTEST_SKIP() << "The volume of the temporary folder tells letter cases apart.";
    Write("Shared.scene", kSharedScene);
    const auto loaded =
        Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n[include path=\"../" + otherCase + "/Shared.scene\"]\n"));
    EXPECT_TRUE(loaded) << loaded.Error->message;
}

// A file in a folder at a path longer than 260 characters, which two includes name in two letter cases. Each include
// resolves through the extended-length form to the one file on disk, in the letter case on disk: the file is merged
// once, so its resource is declared once and the scene loads.
TEST_F(SceneIncludeExpansionTests, AFileAtALongPathThatTwoIncludesNameInTwoLetterCasesIsMergedOnce)
{
#ifndef _WIN32
    GTEST_SKIP() << "Only Windows limits a plain path to 260 characters.";
#endif
    const std::filesystem::path shared = MakeLongFolder(m_Folder / "Deep", 300) / "Shared.scene";
    std::ofstream(FileSystem::ExtendedLengthPath(shared), std::ios::binary) << kPartsScene;
    const std::string spelled = PathToUtf8(shared.lexically_relative(m_Folder));
    const std::string otherCase = ToUpperAscii(spelled);
    std::error_code ec;
    if (!std::filesystem::equivalent(FileSystem::ExtendedLengthPath(m_Folder / PathFromUtf8(otherCase)),
                                     FileSystem::ExtendedLengthPath(shared), ec))
        GTEST_SKIP() << "The volume of the temporary folder tells letter cases apart.";
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[include path=\"" + spelled + "\"]\n"
                                                "[include path=\"" + otherCase + "\"]\n"));
    EXPECT_TRUE(loaded) << loaded.Error->message;
}

// The include tests on a volume that keeps letter case (TestUtils::CaseSensitiveVolume): the project folder is on
// that volume. Each test skips with the volume's reason where it cannot be made or its switch is not set.
class SceneIncludeExpansionOnACaseSensitiveVolumeTests : public SceneIncludeExpansionTests
{
  protected:
    void SetUp() override
    {
        SceneIncludeExpansionTests::SetUp();
        if (!m_Volume.SkipReason().empty())
            GTEST_SKIP() << m_Volume.SkipReason();
        std::error_code ec;
        std::filesystem::remove_all(m_Folder, ec);
        m_Folder = m_Volume.Root() / "Project";
        std::filesystem::create_directories(m_Folder);
        m_Resolver.project = m_Folder;
    }

    // Detached after TearDown has removed the project folder from it.
    TestUtils::CaseSensitiveVolume m_Volume;
};

// Two files whose names differ only in letter case are two files on this volume. A scene that includes both merges
// both: the identity of an included file follows the volume, so the sections of neither file are lost.
TEST_F(SceneIncludeExpansionOnACaseSensitiveVolumeTests, TwoFilesWhoseNamesDifferOnlyInLetterCaseAreBothMerged)
{
    Write("Shared.scene", "[scene name=\"Upper\" version=1]\n[resource id=\"upper\" path=\"Upper.prefab\"]\n");
    Write("shared.scene", "[scene name=\"Lower\" version=1]\n[resource id=\"lower\" path=\"Lower.prefab\"]\n");
    Write("Upper.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Upper thing\"\n");
    Write("Lower.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Lower thing\"\n");
    const auto loaded = Load(Write("Top.scene", "[scene name=\"Top\" version=1]\n"
                                                "[include path=\"Shared.scene\"]\n"
                                                "[include path=\"shared.scene\"]\n"
                                                "[prefab id=\"upperThing\" source=\"upper\"]\n"
                                                "[prefab id=\"lowerThing\" source=\"lower\"]\n"));

    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(CountNamed("Upper thing"), 1u);
    EXPECT_EQ(CountNamed("Lower thing"), 1u);
}

} // namespace
} // namespace GameEngine
