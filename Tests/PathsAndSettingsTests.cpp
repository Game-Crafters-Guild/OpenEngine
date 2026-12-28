#include <gtest/gtest.h>

#include "Core/ApplicationPaths.h"
#include "Core/StandardPaths.h"
#include "Image/Decode.h"
#include "OceanShader/OceanShaderDirectory.h"
#include "ScopedShippedContent.h"
#include "Scripting/PathResolver.h"
#include "Rendering/Sky/SkyRenderer.h"
#include "ScopedCurrentPath.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{
using GameEngine::TestUtils::ScopedCurrentPath;

static bool ContainsForbiddenChars(const std::string& s)
{
    for (unsigned char c : s)
    {
        if (c < 32)
            return true;
        switch (c)
        {
            case '<':
            case '>':
            case ':':
            case '"':
            case '/':
            case '\\':
            case '|':
            case '?':
            case '*': return true;
            default: break;
        }
    }
    return false;
}
} // namespace

TEST(Paths, SanitizeForFolderName_RemovesForbiddenChars)
{
    const std::string in = " My:Game*Name?  ";
    const std::string out = GameEngine::ApplicationPaths::SanitizeForFolderName(in);
    EXPECT_FALSE(out.empty());
    EXPECT_FALSE(ContainsForbiddenChars(out));
}

namespace
{
struct SanitizedName
{
    std::string_view In;
    std::string_view Out;
};

// Device names in several letter cases, with extensions, trailing spaces and dots, and names that only look close.
constexpr SanitizedName kSanitizedNames[] = {
    {"Aux", "Aux_"},
    {"aux", "aux_"},
    {"CON", "CON_"},
    {"con.game", "con_.game"},
    {"Con.tar.gz", "Con_.tar.gz"},
    {"nul .txt", "nul _.txt"},
    {"PRN ", "PRN_"},
    {"con.", "con_"},
    {"Aux. ", "Aux_"},
    {"CON:", "CON_"},
    {"COM1", "COM1_"},
    {"COM0", "COM0_"},
    {"lpt9.log", "lpt9_.log"},
    {"LPT9", "LPT9_"},
    {"CONIN$", "CONIN$_"},
    {"conout$.log", "conout$_.log"},
    {"COM\xC2\xB9", "COM\xC2\xB9_"},
    {"COM10", "COM10"},
    {"Console", "Console"},
    {".con", ".con"},
    {"a.con", "a.con"},
    {"My Game", "My Game"},
    {"Game.", "Game"},
    {"Game.. ", "Game"},
    {"A\tB", "A_B"},
    {" con ", "con_"},
    {"Con.?", "Con_._"},
    {"", "App"},
    {"...", "App"},
    {" . ", "App"},
};
} // namespace

// The same name gives the same folder name on every host, so an export made on macOS for Windows needs no Windows fix.
TEST(Paths, SanitizeForFolderName_GivesADeviceNameAnUnderscoreAndStripsTrailingDotsOnEveryHost)
{
    for (const SanitizedName& name : kSanitizedNames)
        EXPECT_EQ(GameEngine::ApplicationPaths::SanitizeForFolderName(name.In), name.Out) << '"' << name.In << '"';
}

// The callers append ".app" or a solution extension, so the name with an extension must pass the check too.
TEST(Paths, SanitizeForFolderName_GivesNoNameThatWindowsOpensAsADeviceOrRenames)
{
    for (const SanitizedName& name : kSanitizedNames)
    {
        const std::string out = GameEngine::ApplicationPaths::SanitizeForFolderName(name.In);
        EXPECT_FALSE(GameEngine::IsWindowsSpecialPathPart(out)) << '"' << out << '"';
        EXPECT_FALSE(GameEngine::IsWindowsSpecialPathPart(out + ".app")) << '"' << out << ".app\"";
    }
}

TEST(Paths, StandardPaths_GameSavesRoot_IsStableAndSanitized)
{
    const std::string appName = "My:Game*Name?";
    const std::string safe = GameEngine::ApplicationPaths::SanitizeForFolderName(appName);

    const auto p = GameEngine::StandardPaths::GameSavesRoot(appName);
    EXPECT_FALSE(p.empty());
    EXPECT_TRUE(p.is_absolute());

    // The sanitized name namespaces the saves directory, but WHICH segment it is
    // depends on the platform's convention: Windows ends the path at
    // "My Games/<app>", while the Unix layouts nest a saves segment under the
    // per-app data root. Assert the component, not the leaf — the leaf form is
    // covered by the platform-specific tests below.
    const bool namespacedByApp =
        std::any_of(p.begin(), p.end(), [&safe](const std::filesystem::path& part)
                    { return part.string() == safe; });
    EXPECT_TRUE(namespacedByApp) << p.string();

    // Whatever the layout, the raw name never reaches the filesystem.
    EXPECT_EQ(p.string().find(appName), std::string::npos);
}

// A game named after its project folder can hold letters that no single code page holds (Greek and Hebrew here).
// Its per-user folders are named as game.config spells the name, in UTF-8.
TEST(Paths, StandardPaths_UserFoldersKeepAGameNameWithLettersOutsideTheCodePage)
{
    const std::string appName = "\xCE\xA9\xD7\x90 Game";

    EXPECT_EQ(GameEngine::PathToUtf8(GameEngine::StandardPaths::UserDataRoot(appName).filename()), appName);

    const std::filesystem::path saves = GameEngine::StandardPaths::GameSavesRoot(appName);
    const bool namespacedByApp = std::any_of(saves.begin(), saves.end(), [&appName](const std::filesystem::path& part)
                                             { return GameEngine::PathToUtf8(part) == appName; });
    EXPECT_TRUE(namespacedByApp) << GameEngine::PathToUtf8(saves);
}

// A name that is not valid UTF-8 can come from a caller of the C entry points. It gives the folder "App", with no throw.
TEST(Paths, StandardPaths_AGameNameThatIsNotUtf8GivesTheFolderApp)
{
    const std::string appName = "Game \xFF";

    std::filesystem::path data;
    std::filesystem::path saves;
    ASSERT_NO_THROW(data = GameEngine::StandardPaths::UserDataRoot(appName));
    ASSERT_NO_THROW(saves = GameEngine::StandardPaths::GameSavesRoot(appName));

    EXPECT_EQ(data.filename(), std::filesystem::path("App"));
    const bool namespacedByApp = std::any_of(saves.begin(), saves.end(),
                                             [](const std::filesystem::path& part) { return part == "App"; });
    EXPECT_TRUE(namespacedByApp) << GameEngine::PathToUtf8(saves);
}

// Staged engine content is anchored to the executable, never to the working directory.
// A cwd-relative (or cwd-walking) resolver works on a dev machine, because the build tree
// happens to contain a repo Assets/ above the exe, and fails the moment the app is shipped,
// relocated, or simply launched from elsewhere.
TEST(Paths, InstallAssetsRoot_IsAnchoredToTheExecutable)
{
    const auto exeDir = GameEngine::ApplicationPaths::GetExecutableDirectory();
    ASSERT_FALSE(exeDir.empty());

    const auto root = GameEngine::ApplicationPaths::GetInstallAssetsRoot();
    ASSERT_FALSE(root.empty());
    EXPECT_TRUE(root.is_absolute()) << root.string();

    // A test executable is never an app bundle, so its root is exactly <exe>/Assets on every
    // platform — whatever else another target happens to have staged beside the Tests tree.
    EXPECT_EQ(root, (exeDir / "Assets").lexically_normal());
}

namespace
{
// One file under the install assets root, written into a packed file that is mounted alone at the content root
// (the parent of the install assets root), as a shipped game mounts its content, until the scope ends.
class ScopedPackedInstallFile
{
  public:
    explicit ScopedPackedInstallFile(const std::string& entry)
        : m_Shipped(m_Folder.Path() / "Content.gepak", GameEngine::ApplicationPaths::GetInstallAssetsRoot().parent_path(),
                    {{entry, std::vector<std::uint8_t>{'{', '}'}}})
    {
    }

  private:
    // Declared first, so that the mount ends before the folder goes.
    GameEngine::TestUtils::ScopedTempDir m_Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("ge-packed-shaders")};
    GameEngine::FileSystem::ScopedShippedContent m_Shipped;
};
} // namespace

TEST(Paths, InstalledShaderFolder_IsFoundWhenItsFileIsOnlyInThePackedFile)
{
    using GameEngine::ApplicationPaths;
    const std::filesystem::path folder = ApplicationPaths::GetInstallAssetsRoot() / "Shaders" / "PackedOnlyProbe";
    ASSERT_FALSE(std::filesystem::exists(folder)) << GameEngine::PathToUtf8(folder);
    const ScopedPackedInstallFile packed("Assets/Shaders/PackedOnlyProbe/probe.comp");

    EXPECT_EQ(ApplicationPaths::FindInstalledShaderFolder("PackedOnlyProbe", "probe.comp"), folder);
    EXPECT_TRUE(ApplicationPaths::FindInstalledShaderFolder("PackedOnlyProbe", "missing.comp").empty());
}

// A development run mounts no packed file: the finder answers from the disk.
TEST(Paths, InstalledShaderFolder_IsFoundWhenItsFileIsOnlyOnTheDisk)
{
    using GameEngine::ApplicationPaths;
    const std::filesystem::path folder = ApplicationPaths::GetInstallAssetsRoot() / "Shaders" / "DiskOnlyProbe";
    ASSERT_FALSE(std::filesystem::exists(folder)) << GameEngine::PathToUtf8(folder);
    const GameEngine::TestUtils::ScopedTempDir onDisk(folder);
    std::ofstream(folder / "probe.comp") << "{}";

    EXPECT_EQ(ApplicationPaths::FindInstalledShaderFolder("DiskOnlyProbe", "probe.comp"), folder);
    EXPECT_TRUE(ApplicationPaths::FindInstalledShaderFolder("DiskOnlyProbe", "missing.comp").empty());
}

TEST(Paths, OceanShaderDirectory_IsFoundWhenItsProgramIsOnlyInThePackedFile)
{
    const std::filesystem::path folder = GameEngine::ApplicationPaths::GetInstallAssetsRoot() / "Shaders" / "Ocean";
    ASSERT_FALSE(std::filesystem::exists(folder / "packed_only_probe.comp"));
    const ScopedPackedInstallFile packed("Assets/Shaders/Ocean/packed_only_probe.comp");

    EXPECT_EQ(GameEngine::Ocean::OceanShaderDirectory("packed_only_probe.comp"), folder);
}

// The sky's moon picture decodes from a packed file with no loose copy to the same size and pixels as the staged file.
TEST(Paths, TheMoonPictureDecodesTheSameFromThePackedFile)
{
    using GameEngine::Rendering::kSkyMoonFullTextureRelativePath;
    const std::filesystem::path staged =
        GameEngine::ApplicationPaths::GetInstallAssetsRoot() / kSkyMoonFullTextureRelativePath;
    std::ifstream stagedFile(staged, std::ios::binary);
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(stagedFile), {}};
    ASSERT_FALSE(bytes.empty()) << GameEngine::PathToUtf8(staged);
    const GameEngine::Image::Image8 loose = GameEngine::Rendering::DecodeSkyPicture(staged);
    ASSERT_TRUE(loose.Valid);

    const GameEngine::TestUtils::ScopedTempDir folder{GameEngine::TestUtils::MakeUniqueTempDirectory("ge-packed-moon")};
    const std::filesystem::path game = folder.Path() / "Game";
    const std::filesystem::path packedPath = game / "Assets" / kSkyMoonFullTextureRelativePath;
    const GameEngine::FileSystem::ScopedShippedContent shipped(
        folder.Path() / "Content.gepak", game, {{std::string("Assets/") + kSkyMoonFullTextureRelativePath, bytes}});
    ASSERT_FALSE(std::filesystem::exists(packedPath)) << GameEngine::PathToUtf8(packedPath);
    const GameEngine::Image::Image8 packed = GameEngine::Rendering::DecodeSkyPicture(packedPath);

    ASSERT_TRUE(packed.Valid);
    EXPECT_EQ(packed.Width, loose.Width);
    EXPECT_EQ(packed.Height, loose.Height);
    EXPECT_EQ(GameEngine::Hashing::Fnv1a64(packed.Pixels.data(), packed.Pixels.size()),
              GameEngine::Hashing::Fnv1a64(loose.Pixels.data(), loose.Pixels.size()));
}

// The layout rule on fabricated directory shapes, so the assertions do not depend on what
// this build happened to stage next to the test executable. This flat case is the
// discriminator: a rule that probes for a Resources/Assets sibling resolves to the stray
// directory here, the shape rule never looks at it.
TEST(Paths, InstallAssetsRootFor_FlatLayoutIgnoresAResourcesSibling)
{
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-install-root-flat"));
    const auto exeDir = tree.Path() / "Tests";
    ASSERT_TRUE(std::filesystem::create_directories(exeDir));
    ASSERT_TRUE(std::filesystem::create_directories(tree.Path() / "Resources" / "Assets"));

    EXPECT_EQ(GameEngine::ApplicationPaths::InstallAssetsRootFor(exeDir), exeDir / "Assets");
}

// Callers spell a directory with or without a trailing separator; the rule reads the same
// shape either way, and an empty directory yields an empty root like the primitive does.
TEST(Paths, InstallAssetsRootFor_IgnoresATrailingSeparatorAndAnEmptyDirectoryYieldsEmpty)
{
    EXPECT_TRUE(GameEngine::ApplicationPaths::InstallAssetsRootFor({}).empty());
#if defined(__APPLE__)
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-install-root-trailing"));
    const auto contentsDir = tree.Path() / "Editor.app" / "Contents";
    ASSERT_TRUE(std::filesystem::create_directories(contentsDir / "MacOS"));
    ASSERT_TRUE(std::filesystem::create_directories(contentsDir / "Resources" / "Assets"));
    const std::filesystem::path exeDirWithSlash((contentsDir / "MacOS").string() + "/");

    EXPECT_EQ(GameEngine::ApplicationPaths::GetBundleResourcesDirectory(exeDirWithSlash), contentsDir / "Resources");
    EXPECT_EQ(GameEngine::ApplicationPaths::InstallAssetsRootFor(exeDirWithSlash),
              contentsDir / "Resources" / "Assets");
#endif
}

#if defined(__APPLE__)
TEST(Paths, InstallAssetsRootFor_BundleUsesStagedResourcesAssets)
{
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-install-root-editor-bundle"));
    const auto contentsDir = tree.Path() / "Editor.app" / "Contents";
    ASSERT_TRUE(std::filesystem::create_directories(contentsDir / "MacOS"));
    ASSERT_TRUE(std::filesystem::create_directories(contentsDir / "Resources" / "Assets"));

    EXPECT_EQ(GameEngine::ApplicationPaths::InstallAssetsRootFor(contentsDir / "MacOS"),
              contentsDir / "Resources" / "Assets");
}

// Every bundle (the Editor, the Player, and each game exported from the Player) keeps its
// data in Contents/Resources: codesign seals a file in Contents/MacOS as code and refuses an
// exported game whose content sits there. An Assets directory beside the executable is not
// a second layout the rule falls back to — the discriminator against a rule that probes for
// which of the two exists.
TEST(Paths, InstallAssetsRootFor_BundleIsResourcesAssetsWhateverSitsBesideTheExecutable)
{
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-install-root-player-bundle"));
    const auto contentsDir = tree.Path() / "Player.app" / "Contents";
    ASSERT_TRUE(std::filesystem::create_directories(contentsDir / "MacOS" / "Assets"));

    EXPECT_EQ(GameEngine::ApplicationPaths::InstallAssetsRootFor(contentsDir / "MacOS"),
              contentsDir / "Resources" / "Assets");
}
#endif

// game.config, Assets/ and the packaged game's other staged folders share one root. Flat
// layouts keep it beside the executable, whatever stray Resources/ sits next to it.
TEST(Paths, InstallContentRootFor_FlatLayoutIsTheExecutableDirectory)
{
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-content-root-flat"));
    const auto exeDir = tree.Path() / "Game";
    ASSERT_TRUE(std::filesystem::create_directories(exeDir));
    ASSERT_TRUE(std::filesystem::create_directories(tree.Path() / "Resources"));

    EXPECT_EQ(GameEngine::ApplicationPaths::InstallContentRootFor(exeDir), exeDir);
    EXPECT_EQ(GameEngine::ApplicationPaths::InstallContentRootFor(exeDir.string() + "/"), exeDir);
    EXPECT_EQ(GameEngine::ApplicationPaths::InstallAssetsRootFor(exeDir),
              GameEngine::ApplicationPaths::InstallContentRootFor(exeDir) / "Assets");
    EXPECT_TRUE(GameEngine::ApplicationPaths::InstallContentRootFor({}).empty());
}

// Inside a macOS bundle the content root is Contents/Resources by shape alone: an exported
// game is resolved by the Player from Contents/MacOS, and the exporter writes to the same
// rule, before anything is staged there.
TEST(Paths, InstallContentRootFor_BundleIsContentsResources)
{
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-content-root-bundle"));
    const auto contentsDir = tree.Path() / "My Game.app" / "Contents";
    ASSERT_TRUE(std::filesystem::create_directories(contentsDir / "MacOS"));

#if defined(__APPLE__)
    EXPECT_EQ(GameEngine::ApplicationPaths::InstallContentRootFor(contentsDir / "MacOS"), contentsDir / "Resources");
    EXPECT_EQ(GameEngine::ApplicationPaths::InstallContentRootFor((contentsDir / "MacOS").string() + "/"),
              contentsDir / "Resources");
#else
    EXPECT_EQ(GameEngine::ApplicationPaths::InstallContentRootFor(contentsDir / "MacOS"), contentsDir / "MacOS");
#endif
}

TEST(Paths, InstallAssetsRoot_DoesNotDependOnWorkingDirectory)
{
    const auto before = GameEngine::ApplicationPaths::GetInstallAssetsRoot();
    ASSERT_FALSE(before.empty());

    {
        ScopedCurrentPath cwdGuard(std::filesystem::temp_directory_path());
        ASSERT_TRUE(cwdGuard.IsActive());
        EXPECT_EQ(GameEngine::ApplicationPaths::GetInstallAssetsRoot(), before)
            << "install assets root moved with the working directory";
    }

    EXPECT_EQ(GameEngine::ApplicationPaths::GetInstallAssetsRoot(), before);
}

// The sky's moon art is loaded natively (outside the AssetDatabase), so it is the one place
// an engine texture path is assembled by hand. Pin both halves of that path: it is relative
// to the install assets root, and it does not re-spell the root's own "Assets" segment.
TEST(Paths, SkyMoonTexture_ResolvesUnderInstallAssetsRootNotWorkingDirectory)
{
    const std::filesystem::path relative(GameEngine::Rendering::kSkyMoonFullTextureRelativePath);
    EXPECT_TRUE(relative.is_relative()) << relative.string();
    EXPECT_NE(relative.filename().string(), "");
    EXPECT_TRUE(std::none_of(relative.begin(), relative.end(),
                             [](const std::filesystem::path& part)
                             { return part.string() == "Assets"; }))
        << "the install assets root already ends in Assets: " << relative.string();

    const auto root = GameEngine::ApplicationPaths::GetInstallAssetsRoot();
    ASSERT_FALSE(root.empty());
    // make_preferred on BOTH sides of every comparison below: the root is spelled with the
    // native separator and the relative constant with '/', so an un-normalized join and a
    // normalized one are different path objects even when they name the same file.
    const auto resolved = (root / relative).make_preferred();
    EXPECT_TRUE(resolved.is_absolute()) << resolved.string();

    // The composition must land on a file a staging rule actually produced, not merely be a
    // well-formed string. This target stages the same asset the Editor and Player stage, so
    // deleting either the staging rule or the constant's directory shape turns this red.
    EXPECT_TRUE(std::filesystem::exists(resolved))
        << "no staged sky art at " << resolved.string()
        << " — the constant and the staging rule have diverged";

    ScopedCurrentPath cwdGuard(std::filesystem::temp_directory_path());
    ASSERT_TRUE(cwdGuard.IsActive());
    EXPECT_EQ((GameEngine::ApplicationPaths::GetInstallAssetsRoot() / relative).make_preferred(), resolved)
        << "moon texture path followed the working directory";
}

// A macOS app bundle keeps Contents/MacOS code-only and stages everything else as a
// resource; the bundle primitive is structural, and every other layout is exe-relative.
TEST(Paths, BundleResourcesDirectory_ResolvesOnlyFromABundleExecutableDirectory)
{
    namespace fs = std::filesystem;
    const fs::path app = fs::temp_directory_path() / "GE_PathsBundleProbe" / "Probe.app";
    const fs::path bundleResources = GameEngine::ApplicationPaths::GetBundleResourcesDirectory(app / "Contents" / "MacOS");
#if defined(__APPLE__)
    EXPECT_EQ(bundleResources, app / "Contents" / "Resources");
#else
    EXPECT_TRUE(bundleResources.empty()) << bundleResources;
#endif
    EXPECT_TRUE(GameEngine::ApplicationPaths::GetBundleResourcesDirectory(fs::temp_directory_path() / "bin").empty());
    EXPECT_TRUE(GameEngine::ApplicationPaths::GetBundleResourcesDirectory(app / "Contents").empty());
    EXPECT_TRUE(GameEngine::ApplicationPaths::GetBundleResourcesDirectory({}).empty());
}

// The engine managed directory (the csproj EngineBinDir) is Contents/Resources/Managed
// inside a bundle that stages one, and the executable directory everywhere else.
TEST(Paths, EngineManagedDirectory_IsTheBundleManagedResourcesInsideAnAppBundle)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "GE_EngineManagedDirProbe";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path exeDir = root / "Probe.app" / "Contents" / "MacOS";
    const fs::path managedDir = root / "Probe.app" / "Contents" / "Resources" / "Managed";
    ASSERT_TRUE(fs::create_directories(exeDir, ec)) << ec.message();

    // A bundle without staged managed resources (scripting disabled) stays exe-relative.
    EXPECT_EQ(GameEngine::ScriptingPaths::ResolveEngineManagedDirectoryFrom(exeDir), exeDir);

    ASSERT_TRUE(fs::create_directories(managedDir, ec)) << ec.message();
#if defined(__APPLE__)
    EXPECT_EQ(GameEngine::ScriptingPaths::ResolveEngineManagedDirectoryFrom(exeDir), managedDir);
#else
    EXPECT_EQ(GameEngine::ScriptingPaths::ResolveEngineManagedDirectoryFrom(exeDir), exeDir);
#endif

    // A flat layout (Windows, Linux, macOS test binaries) is never redirected, even with a
    // sibling directory that happens to be called Managed.
    const fs::path flatDir = root / "bin";
    ASSERT_TRUE(fs::create_directories(flatDir / "Managed", ec)) << ec.message();
    EXPECT_EQ(GameEngine::ScriptingPaths::ResolveEngineManagedDirectoryFrom(flatDir), flatDir);

    fs::remove_all(root, ec);
}

// The native library resolves from the executable directory only: a library that happens to
// sit in the working directory of a host launched from elsewhere is never picked up.
TEST(Paths, NativeLibrary_IgnoresALibraryInTheWorkingDirectory)
{
    namespace fs = std::filesystem;
#if defined(_WIN32)
    constexpr const char* kLibraryName = "GameEngine.Native.dll";
#elif defined(__APPLE__)
    constexpr const char* kLibraryName = "libGameEngine.Native.dylib";
#else
    constexpr const char* kLibraryName = "libGameEngine.Native.so";
#endif
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-native-library-cwd"));
    const fs::path exeDir = tree.Path() / "bin" / "Tests";
    const fs::path workingDir = tree.Path() / "work";
    ASSERT_TRUE(fs::create_directories(exeDir));
    ASSERT_TRUE(fs::create_directories(workingDir));
    ASSERT_TRUE(std::ofstream(workingDir / kLibraryName).good());

    {
        ScopedCurrentPath cwdGuard(workingDir);
        ASSERT_TRUE(cwdGuard.IsActive());
        EXPECT_EQ(GameEngine::ScriptingPaths::ResolveNativeLibraryDirectoryFrom(exeDir), exeDir);
        EXPECT_TRUE(GameEngine::ScriptingPaths::ResolveNativeLibraryPathFrom(exeDir).empty());
    }

    // Positive control: the same file name next to the executable is found, so the
    // assertions above are not passing on a name the resolver never probes.
    ASSERT_TRUE(std::ofstream(exeDir / kLibraryName).good());
    EXPECT_EQ(GameEngine::ScriptingPaths::ResolveNativeLibraryPathFrom(exeDir), exeDir / kLibraryName);
}

// A script assembly written before the engine's script ABI or its source generator is one of an older engine.
TEST(Paths, AScriptAssemblyWrittenBeforeTheScriptAbiOrTheGeneratorIsOfAnOlderEngine)
{
    namespace fs = std::filesystem;
    const GameEngine::TestUtils::ScopedTempDir tree(
        GameEngine::TestUtils::MakeUniqueTempDirectory("gameengine-script-abi-age"));
    const fs::path managedDir = tree.Path() / "bin";
    const fs::path assembly = tree.Path() / "ScriptAssemblies" / "GameEngine.Scripts.dll";
    ASSERT_TRUE(fs::create_directories(managedDir));
    ASSERT_TRUE(fs::create_directories(assembly.parent_path()));
    const fs::path abi = managedDir / GameEngine::ScriptingPaths::kScriptingAbiAssemblyFileName;
    ASSERT_TRUE(std::ofstream(abi).good());
    ASSERT_TRUE(std::ofstream(assembly).good());

    const fs::file_time_type abiTime = fs::last_write_time(abi);
    fs::last_write_time(assembly, abiTime - std::chrono::hours(1));
    EXPECT_TRUE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(assembly, managedDir));

    fs::last_write_time(assembly, abiTime);
    EXPECT_FALSE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(assembly, managedDir));

    fs::last_write_time(assembly, abiTime + std::chrono::hours(1));
    EXPECT_FALSE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(assembly, managedDir));

    const fs::path generator = managedDir / GameEngine::ScriptingPaths::kScriptSourceGeneratorFile;
    ASSERT_TRUE(fs::create_directories(generator.parent_path()));
    ASSERT_TRUE(std::ofstream(generator).good());
    fs::last_write_time(generator, abiTime + std::chrono::hours(2));
    EXPECT_TRUE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(assembly, managedDir));
    EXPECT_FALSE(GameEngine::ScriptingPaths::IsOfOlderScriptApi(assembly, managedDir))
        << "the project of the editor scripts has no generator, so a build again would not write a newer file";
    fs::last_write_time(assembly, abiTime + std::chrono::hours(2));
    EXPECT_FALSE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(assembly, managedDir));

    EXPECT_FALSE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(assembly, tree.Path() / "absent"));
    EXPECT_FALSE(GameEngine::ScriptingPaths::IsBuiltByOlderEngine(tree.Path() / "absent.dll", managedDir));
}

#if defined(_WIN32)
TEST(Paths, StandardPaths_GameSavesRoot_UsesMyGamesConventionalSegment)
{
    const auto p = GameEngine::StandardPaths::GameSavesRoot("GameEngineTest");
    const std::string s = p.string();
    // Even if Documents falls back (rare), we still append "My Games".
    EXPECT_NE(s.find("My Games"), std::string::npos);
}
#endif

namespace
{
using NativePathChar = std::filesystem::path::value_type;

// A stand-in of the Windows call that reads the executable's path: it gives the length without the terminator when
// the path fits, else it cuts the path to the size and gives the size. It counts its calls.
struct CuttingPathCall
{
    std::filesystem::path::string_type Path;
    int Calls = 0;

    std::ptrdiff_t operator()(NativePathChar* buffer, std::size_t size)
    {
        ++Calls;
        const std::size_t written = std::min(Path.size(), size - 1);
        std::copy_n(Path.data(), written, buffer);
        buffer[written] = NativePathChar{};
        return static_cast<std::ptrdiff_t>(Path.size() < size ? Path.size() : size);
    }
};
} // namespace

// The first buffer holds 256 units with the terminator: a path of 255 units fits it in one call, and a path of
// 256 units is cut and takes a second call.
TEST(Paths, AnExecutablePathFitsTheFirstBufferOnlyWithRoomForItsTerminator)
{
    CuttingPathCall fits{std::filesystem::path::string_type(255, NativePathChar('a'))};
    EXPECT_EQ(GameEngine::ApplicationPaths::ReadPathIntoGrowingBuffer(fits).native(), fits.Path);
    EXPECT_EQ(fits.Calls, 1);

    CuttingPathCall cut{std::filesystem::path::string_type(256, NativePathChar('a'))};
    EXPECT_EQ(GameEngine::ApplicationPaths::ReadPathIntoGrowingBuffer(cut).native(), cut.Path);
    EXPECT_EQ(cut.Calls, 2) << "buffers of 256 and 512 units";
}

// A path of 2000 units does not fit the first buffer of 256 units: the read grows the buffer three times.
TEST(Paths, AnExecutablePathPastTheClassicLimitIsReadWhole)
{
    CuttingPathCall call{std::filesystem::path::string_type(2000, NativePathChar('a'))};
    EXPECT_EQ(GameEngine::ApplicationPaths::ReadPathIntoGrowingBuffer(call).native(), call.Path);
    EXPECT_EQ(call.Calls, 4) << "buffers of 256, 512, 1024 and 2048 units";
}

// A failed call gives no path at once, and a path that never fits gives no path after the longest buffer.
TEST(Paths, AFailedReadOfTheExecutablePathGivesNoPath)
{
    int calls = 0;
    auto failingCall = [&calls](NativePathChar*, std::size_t) -> std::ptrdiff_t {
        ++calls;
        return -1;
    };
    EXPECT_TRUE(GameEngine::ApplicationPaths::ReadPathIntoGrowingBuffer(failingCall).empty());
    EXPECT_EQ(calls, 1);

    CuttingPathCall tooLong{std::filesystem::path::string_type(70000, NativePathChar('a'))};
    EXPECT_TRUE(GameEngine::ApplicationPaths::ReadPathIntoGrowingBuffer(tooLong).empty());
    EXPECT_EQ(tooLong.Calls, 9) << "buffers of 256 to 65536 units";
}

// The function sets the current folder of the test process; the guard restores it before the folder is removed.
// The folder name holds a Greek and a Hebrew letter, which no single-byte code page holds together.
TEST(Paths, EnsureWorkingDirectoryMatches_SetsAFolderWithLettersOutsideTheCodePage)
{
    const GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("WorkingDirectoryTwoScripts"));
    const std::filesystem::path folder = root.Path() / GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90");
    std::filesystem::create_directories(folder);
    const ScopedCurrentPath cwdGuard(root.Path());
    ASSERT_TRUE(cwdGuard.IsActive());

    EXPECT_NO_THROW(GameEngine::ApplicationPaths::EnsureWorkingDirectoryMatches(folder));

    // UTF-8 text on both sides: gtest prints a path through the code page, which throws for these letters.
    EXPECT_EQ(GameEngine::PathToUtf8(std::filesystem::current_path()), GameEngine::PathToUtf8(folder));
}

#if defined(_WIN32)
// A user profile in a folder whose name holds a Greek and a Hebrew letter: the user data and cache folders keep them.
TEST(Paths, UserFoldersFollowAnEnvironmentFolderWithLettersOutsideTheCodePage)
{
    const GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("UserFoldersTwoScripts"));
    const std::filesystem::path folder = root.Path() / GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90");
    const std::string folderText = GameEngine::PathToUtf8(folder);
    const GameEngine::Testing::ScopedEnvVar appData("APPDATA", folderText);
    const GameEngine::Testing::ScopedEnvVar localAppData("LOCALAPPDATA", folderText);

    EXPECT_EQ(GameEngine::PathToUtf8(GameEngine::ApplicationPaths::GetUserDataDirectory()), folderText);
    EXPECT_EQ(GameEngine::PathToUtf8(GameEngine::ApplicationPaths::GetUserCacheDirectory()), folderText);
}
#endif

