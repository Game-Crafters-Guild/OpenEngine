#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/MeshLODCache.h"
#include "Assets/MeshLODGenerator.h"
#include "Assets/ModelAsset.h"
#include "Assets/Packages/PackageMounts.h"
#include "Core/ApplicationPaths.h"
#include "EngineLogCapture.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/StagedAssetCook.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileSystem.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
using InstallTree = std::map<fs::path, std::pair<fs::file_time_type, std::string>>;

InstallTree ReadInstallTree(const fs::path& root)
{
    InstallTree result;
    for (const auto& entry : fs::recursive_directory_iterator(root))
    {
        std::string bytes;
        if (entry.is_regular_file())
        {
            std::ifstream file(entry.path(), std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        }
        // Directory timestamps can lag completed child creation on Windows;
        // directory membership and each file's bytes and timestamp define the snapshot.
        const auto modified = entry.is_regular_file() ? entry.last_write_time() : fs::file_time_type{};
        result.emplace(entry.path().lexically_relative(root),
                       std::make_pair(modified, std::move(bytes)));
    }
    return result;
}

// Mounts the archive `archiveFile` alone at `contentRoot`, as a shipped run's start does, for the scope.
class ScopedShippedContent
{
public:
    ScopedShippedContent(const fs::path& archiveFile, const fs::path& contentRoot)
    {
        FileSystem::ContentSources sources;
        std::string error;
        EXPECT_TRUE(sources.AddArchive(archiveFile, contentRoot, error)) << error;
        FileSystem::MountContent(std::move(sources));
    }
    ~ScopedShippedContent()
    {
        FileSystem::MountContent({});
    }
};

// The fix that the shipped run's error for a LOD cache that does not read gives.
constexpr std::string_view kShippedLodCacheFix =
    "Verify or reinstall the game's files, or export the game again (developer).";

std::size_t CountLinesWith(const std::vector<std::string>& lines, std::string_view text)
{
    return static_cast<std::size_t>(
        std::ranges::count_if(lines, [text](const std::string& line) { return line.find(text) != std::string::npos; }));
}

// The first of `lines` that holds `text`; the caller asserts first that one does.
const std::string& FirstLineWith(const std::vector<std::string>& lines, std::string_view text)
{
    return *std::ranges::find_if(lines,
                                 [text](const std::string& line) { return line.find(text) != std::string::npos; });
}

class PackagedModelLodTest : public testing::Test
{
protected:
    PackagedModelLodTest() = default;
    // `installFolder` names the install folder under the test's temporary folder.
    explicit PackagedModelLodTest(const fs::path& installFolder)
        : InstallRoot(TemporaryDirectory.Path() / installFolder)
    {
    }

    void SetUp() override
    {
        PreviousSettings = GetLODImportSettings();
        LODImportSettings settings;
        settings.AutoGenerateOnImport = true;
        SetLODImportSettings(settings);
        fs::create_directories(InstallRoot / "Assets");
        std::ofstream(ModelPath) << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
        std::ofstream(InstallRoot / "Assets/.assetmanifest")
            << R"({"format":"assetmanifest","version":2})" << '\n'
            << "{\"guid\":\"" << ModelGuid.ToString()
            << R"(","path":"triangle.obj","type":"Model"})" << '\n';
    }

    void TearDown() override
    {
        SetLODImportSettings(PreviousSettings);
    }

    void WriteArchive(const std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& entries) const
    {
        FileSystem::ContentArchiveWriter writer;
        for (const auto& [path, bytes] : entries)
            writer.Add(path, {bytes});
        std::string error;
        ASSERT_TRUE(writer.Write(ArchiveFile, error)) << error;
    }

    // Mounts the packed file as a shipped run, loads the model of `assetRoot` twice and returns the engine's log lines.
    std::vector<std::string> LoadShippedTwice(const fs::path& assetRoot, bool cutArchiveAfterMount = false)
    {
        ScopedShippedContent content(ArchiveFile, InstallRoot);
        if (cutArchiveAfterMount)
            fs::resize_file(ArchiveFile, 0);
        AssetManager assets;
        EXPECT_TRUE(assets.Initialize(assetRoot, nullptr,
                                      TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                      TemporaryDirectory.Path() / "UserData/.Cache/AssetDatabase"));
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines);
            Logger::Log::Info("capture is live");
            AssetManager::ScopedThreadAssetManager context(&assets);
            for (int load = 0; load < 2; ++load)
            {
                ModelAsset loaded(ModelGuid, assetRoot / ModelPath.filename());
                EXPECT_TRUE(loaded.Load());
                loaded.PostLoad();
            }
            Logger::Log::Flush();
        }
        assets.Shutdown();
        EXPECT_EQ(CountLinesWith(lines, "capture is live"), 1u);
        return lines;
    }

    TestUtils::ScopedTempDir TemporaryDirectory{TestUtils::MakeUniqueTempDirectory("packaged_model_lod")};
    const fs::path InstallRoot = TemporaryDirectory.Path() / "Install";
    const fs::path ArchiveFile = InstallRoot / FileSystem::kContentArchiveFileName;
    const fs::path ModelPath = InstallRoot / "Assets/triangle.obj";
    const GUID ModelGuid{"22a0544a-5a86-43ea-b8dc-7fbe90aa4592"};
    LODImportSettings PreviousSettings;
};

// An install folder whose name has Cyrillic and Greek letters, which no single Windows code page holds.
class PackagedModelLodOutsideCodePageTest : public PackagedModelLodTest
{
protected:
    PackagedModelLodOutsideCodePageTest()
        : PackagedModelLodTest(PathFromUtf8("Install-\xD0\x96\xCE\xA9"))
    {
    }
};
} // namespace

TEST_F(PackagedModelLodTest, ShippedCookIsLoadedWithoutWritingIntoInstall)
{
    ModelAsset source(ModelGuid, ModelPath);
    ASSERT_TRUE(source.Load());
    Vector<Mesh> cookedMeshes = source.GetMeshes();
    ASSERT_EQ(cookedMeshes.size(), 1u);
    cookedMeshes.front().ExtraLODs = {{0, 1, 2}};
    cookedMeshes.front().ExtraLODErrors = {0.125f};
    cookedMeshes.front().ExtraLODSloppy = {0};
    const fs::path cookedPath = InstallRoot / "Assets/.lod" / (ModelGuid.ToString() + ".gelod");
    ASSERT_TRUE(WriteLodCache(cookedPath, {17, 29}, ComputeGeneratedLodHash(cookedMeshes), cookedMeshes));
    const auto shipped = ReadInstallTree(InstallRoot);

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(InstallRoot / "Assets", nullptr,
                                 TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                 TemporaryDirectory.Path() / "UserData/.Cache/AssetDatabase"));
    ASSERT_EQ(assets.GetRegistry().GetAssetGUID(ModelPath), ModelGuid);
    ASSERT_FALSE(assets.GetRegistry().AcceptsDerivedRecords(ModelPath));
    // A manifest still exposes a cache-root path; write policy decides its use.
    ASSERT_TRUE(assets.GetRegistry().TryGetCacheRoot(ModelPath).has_value());
    {
        AssetManager::ScopedThreadAssetManager context(&assets);
        ModelAsset loaded(ModelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
        ASSERT_EQ(loaded.GetMeshes().size(), 1u);
        EXPECT_EQ(loaded.GetMeshes().front().ExtraLODs, cookedMeshes.front().ExtraLODs);
        EXPECT_EQ(loaded.GetMeshes().front().ExtraLODErrors, cookedMeshes.front().ExtraLODErrors);
    }
    assets.Shutdown();
    EXPECT_EQ(ReadInstallTree(InstallRoot), shipped);
}

TEST_F(PackagedModelLodTest, MissingCookDoesNotCreateAnInstallCache)
{
    const auto shipped = ReadInstallTree(InstallRoot);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(InstallRoot / "Assets", nullptr,
                                 TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                 TemporaryDirectory.Path() / "UserData/.Cache/AssetDatabase"));
    {
        AssetManager::ScopedThreadAssetManager context(&assets);
        ModelAsset loaded(ModelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
    }
    assets.Shutdown();
    EXPECT_EQ(ReadInstallTree(InstallRoot), shipped);
}

TEST_F(PackagedModelLodTest, EditorProjectWritesAndReusesItsDerivedCache)
{
    ASSERT_TRUE(fs::remove(InstallRoot / "Assets/.assetmanifest"));
    const auto sourceTree = ReadInstallTree(InstallRoot);
    const fs::path hostCache = TemporaryDirectory.Path() / "HostCache";
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(InstallRoot / "Assets", nullptr,
                                 TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                 hostCache / "AssetDatabase"));
    const GUID modelGuid = assets.GetRegistry().GetAssetGUID(ModelPath);
    ASSERT_FALSE(modelGuid.IsNull());
    AssetManager::ScopedThreadAssetManager context(&assets);
    {
        ModelAsset loaded(modelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
    }
    ASSERT_TRUE(fs::exists(hostCache / "Lod"));
    const auto generated = ReadInstallTree(hostCache / "Lod");
    ASSERT_EQ(generated.size(), 1u);
    const fs::path cacheFile = hostCache / "Lod" / generated.begin()->first;
    ASSERT_EQ(cacheFile.extension(), ".gelod");
    // A distinct timestamp makes a rewrite observable even on a coarse file clock.
    fs::last_write_time(cacheFile, fs::file_time_type::clock::now() - std::chrono::hours(24));
    const auto cached = ReadInstallTree(hostCache / "Lod");
    {
        ModelAsset loaded(modelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
    }
    EXPECT_EQ(ReadInstallTree(hostCache / "Lod"), cached);
    assets.Shutdown();
    EXPECT_EQ(ReadInstallTree(InstallRoot), sourceTree);
}

// The editor's LOD cache file is named for the model's GUID and its key: each half of the key as 16 lower-case hex
// digits, padded with zeros.
TEST_F(PackagedModelLodTest, AnEditorLodCacheFileIsNamedForItsModelAndItsKey)
{
    ASSERT_TRUE(fs::remove(InstallRoot / "Assets/.assetmanifest"));
    const fs::path hostCache = TemporaryDirectory.Path() / "HostCache";
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(InstallRoot / "Assets", nullptr,
                                 TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                 hostCache / "AssetDatabase"));
    const GUID modelGuid = assets.GetRegistry().GetAssetGUID(ModelPath);
    ASSERT_FALSE(modelGuid.IsNull());
    {
        AssetManager::ScopedThreadAssetManager context(&assets);
        ModelAsset loaded(modelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
    }

    std::ifstream file(ModelPath, std::ios::binary);
    const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const ResolvedLodSettings lod = ResolveLodSettings(&assets, ModelPath);
    const uint64 sourceHash = ComputeLodSourceHash(reinterpret_cast<const uint8*>(source.data()), source.size());
    const uint64 configHash = ComputeLodConfigHash(lod.Config, 0);
    const std::string expected =
        std::format("{}-{:016x}-{:016x}.gelod", modelGuid.ToString(), sourceHash, configHash);

    const auto generated = ReadInstallTree(hostCache / "Lod");
    ASSERT_EQ(generated.size(), 1u);
    EXPECT_EQ(generated.begin()->first.generic_string(), expected);
    assets.Shutdown();
}

TEST_F(PackagedModelLodTest, GitPackageWritesAndReusesItsHostOwnedCache)
{
    const auto packageTree = ReadInstallTree(InstallRoot);
    const fs::path hostCache = TemporaryDirectory.Path() / "HostCache";
    const fs::path projectAssets = TemporaryDirectory.Path() / "Project/Assets";
    fs::create_directories(projectAssets);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(projectAssets, nullptr,
                                 TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                 hostCache / "AssetDatabase"));
    ResolvedPackage package;
    package.Alias = "model-package";
    package.SourceKind = PackageSourceKind::Git;
    package.RootDir = InstallRoot;
    package.AssetsDir = InstallRoot / "Assets";
    ASSERT_TRUE(assets.RegisterSource(MakeGitPackageMount(package, hostCache)));
    ASSERT_EQ(assets.GetRegistry().GetAssetGUID(ModelPath), ModelGuid);
    ASSERT_FALSE(assets.GetRegistry().AcceptsDerivedRecords(ModelPath));
    AssetManager::ScopedThreadAssetManager context(&assets);
    {
        ModelAsset loaded(ModelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
    }
    const fs::path lodDirectory = hostCache / "Packages/model-package/Lod";
    ASSERT_TRUE(fs::exists(lodDirectory));
    const auto generated = ReadInstallTree(lodDirectory);
    ASSERT_EQ(generated.size(), 1u);
    const fs::path cacheFile = lodDirectory / generated.begin()->first;
    ASSERT_EQ(cacheFile.extension(), ".gelod");
    fs::last_write_time(cacheFile, fs::file_time_type::clock::now() - std::chrono::hours(24));
    const auto cached = ReadInstallTree(lodDirectory);
    {
        ModelAsset loaded(ModelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
    }
    EXPECT_EQ(ReadInstallTree(lodDirectory), cached);
    assets.Shutdown();
    EXPECT_EQ(ReadInstallTree(InstallRoot), packageTree);
    EXPECT_TRUE(fs::is_empty(projectAssets));
}

// The export packs the LOD cache and removes the loose file; a shipped run reads the entry, whose bytes are the
// loose file's, and applies its levels.
TEST_F(PackagedModelLodTest, AShippedRunReadsTheLodCacheFromTheContentArchive)
{
    ModelAsset source(ModelGuid, ModelPath);
    ASSERT_TRUE(source.Load());
    Vector<Mesh> cookedMeshes = source.GetMeshes();
    ASSERT_EQ(cookedMeshes.size(), 1u);
    cookedMeshes.front().ExtraLODs = {{0, 1, 2}};
    cookedMeshes.front().ExtraLODErrors = {0.125f};
    cookedMeshes.front().ExtraLODSloppy = {0};
    const std::string entry = "Assets/.lod/" + ModelGuid.ToString() + ".gelod";
    const fs::path cookedPath = InstallRoot / entry;
    ASSERT_TRUE(WriteLodCache(cookedPath, {17, 29}, ComputeGeneratedLodHash(cookedMeshes), cookedMeshes));
    const std::string loose = ReadInstallTree(InstallRoot).at(fs::path(entry)).second;

    std::string error;
    ASSERT_TRUE(PackStagedContent(InstallRoot, {}, {}, {cookedPath}, error)) << error;
    EXPECT_FALSE(fs::exists(cookedPath));
    const fs::path archiveFile = InstallRoot / FileSystem::kContentArchiveFileName;
    const std::optional<FileSystem::ContentArchive> archive = FileSystem::ContentArchive::Open(archiveFile, error);
    ASSERT_TRUE(archive.has_value()) << error;
    std::vector<std::uint8_t> packed;
    ASSERT_TRUE(archive->ReadFile(entry, packed, error)) << error;
    EXPECT_EQ(std::string(packed.begin(), packed.end()), loose);

    ScopedShippedContent content(archiveFile, InstallRoot);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(InstallRoot / "Assets", nullptr,
                                 TemporaryDirectory.Path() / "UserData/AssetDatabase.assetdb",
                                 TemporaryDirectory.Path() / "UserData/.Cache/AssetDatabase"));
    {
        AssetManager::ScopedThreadAssetManager context(&assets);
        ModelAsset loaded(ModelGuid, ModelPath);
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
        ASSERT_EQ(loaded.GetMeshes().size(), 1u);
        EXPECT_EQ(loaded.GetMeshes().front().ExtraLODs, cookedMeshes.front().ExtraLODs);
        EXPECT_EQ(loaded.GetMeshes().front().ExtraLODErrors, cookedMeshes.front().ExtraLODErrors);
    }
    assets.Shutdown();
}

// The export packs and removes the staged shader cache and LOD cache under an install folder whose path is past 260
// characters.
TEST_F(PackagedModelLodTest, TheExportPacksStagedContentUnderAnInstallFolderPastThePathLimit)
{
    const fs::path install = TestUtils::FolderOfLength(TemporaryDirectory.Path(), 300);
    const fs::path shaderFolder = install / ".Cache/Shaders";
    const fs::path lodCache = install / "Assets/.lod/a.gelod";
    ASSERT_TRUE(fs::create_directories(FileSystem::ExtendedLengthPath(shaderFolder)));
    ASSERT_TRUE(fs::create_directories(FileSystem::ExtendedLengthPath(lodCache.parent_path())));
    std::ofstream(FileSystem::ExtendedLengthPath(shaderFolder / "program-index.bin"), std::ios::binary) << "index";
    std::ofstream(FileSystem::ExtendedLengthPath(lodCache), std::ios::binary) << "levels";

    std::string error;
    ASSERT_TRUE(PackStagedContent(install, {}, {}, {lodCache}, error)) << error;
    EXPECT_FALSE(fs::exists(FileSystem::ExtendedLengthPath(shaderFolder)));
    EXPECT_FALSE(fs::exists(FileSystem::ExtendedLengthPath(lodCache.parent_path())));
    const auto archive = FileSystem::ContentArchive::Open(install / FileSystem::kContentArchiveFileName, error);
    ASSERT_TRUE(archive.has_value()) << error;
    EXPECT_TRUE(archive->Contains(".Cache/Shaders/program-index.bin"));
    EXPECT_TRUE(archive->Contains("Assets/.lod/a.gelod"));
    std::error_code ignored;
    fs::remove_all(FileSystem::ExtendedLengthPath(TemporaryDirectory.Path()), ignored);
}

// The export packs and removes the cooked textures of the content and of a package under an install folder whose path
// is past 260 characters.
TEST_F(PackagedModelLodTest, TheExportPacksCookedTexturesUnderAnInstallFolderPastThePathLimit)
{
    const fs::path install = TestUtils::FolderOfLength(TemporaryDirectory.Path(), 300);
    for (const fs::path& file : {install / "Tex/payload.ktx2", install / "Packages/tools/Tex/payload.ktx2"})
    {
        ASSERT_TRUE(fs::create_directories(FileSystem::ExtendedLengthPath(file.parent_path())));
        std::ofstream(FileSystem::ExtendedLengthPath(file), std::ios::binary) << "payload";
    }

    std::string error;
    ASSERT_TRUE(PackStagedContent(install, {}, {}, {}, error)) << error;
    EXPECT_FALSE(fs::exists(FileSystem::ExtendedLengthPath(install / "Tex")));
    EXPECT_FALSE(fs::exists(FileSystem::ExtendedLengthPath(install / "Packages")));
    const auto archive = FileSystem::ContentArchive::Open(install / FileSystem::kContentArchiveFileName, error);
    ASSERT_TRUE(archive.has_value()) << error;
    EXPECT_TRUE(archive->Contains("Tex/payload.ktx2"));
    EXPECT_TRUE(archive->Contains("Packages/tools/Tex/payload.ktx2"));
    std::error_code ignored;
    fs::remove_all(FileSystem::ExtendedLengthPath(TemporaryDirectory.Path()), ignored);
}

// A shipped run whose content lacks the LOD cache of a LOD-enabled model reports it once, also when the model loads
// twice, with the model and the fix, and generates no LODs.
TEST_F(PackagedModelLodTest, AShippedRunWithoutAModelsLodCacheLogsOneErrorAndGeneratesNone)
{
    WriteArchive({{"Assets/other.bin", {1}}});
    const std::vector<std::string> lines = LoadShippedTwice(InstallRoot / "Assets");
    ASSERT_EQ(CountLinesWith(lines, kShippedLodCacheFix), 1u);
    const std::string& errorLine = FirstLineWith(lines, kShippedLodCacheFix);
    EXPECT_NE(errorLine.find(ModelPath.generic_string()), std::string::npos) << errorLine;
    EXPECT_NE(errorLine.find("is missing, so the model"), std::string::npos) << errorLine;
    EXPECT_EQ(CountLinesWith(lines, "LOD gen:"), 0u);
}

// The same error in an install folder whose name is outside the code page names the model in UTF-8.
TEST_F(PackagedModelLodOutsideCodePageTest, AShippedRunWithoutAModelsLodCacheNamesTheModelInUtf8)
{
    WriteArchive({{"Assets/other.bin", {1}}});
    const std::vector<std::string> lines = LoadShippedTwice(InstallRoot / "Assets");
    ASSERT_EQ(CountLinesWith(lines, kShippedLodCacheFix), 1u);
    const std::string& errorLine = FirstLineWith(lines, kShippedLodCacheFix);
    EXPECT_NE(errorLine.find(PathToUtf8(ModelPath)), std::string::npos) << errorLine;
}

// A damaged LOD cache entry in a shipped run is one error that names the model, and no LODs are generated.
TEST_F(PackagedModelLodTest, AShippedRunWithADamagedLodCacheLogsOneErrorAndGeneratesNone)
{
    WriteArchive({{"Assets/.lod/" + ModelGuid.ToString() + ".gelod", {1, 2, 3}}});
    const std::vector<std::string> lines = LoadShippedTwice(InstallRoot / "Assets");
    ASSERT_EQ(CountLinesWith(lines, kShippedLodCacheFix), 1u);
    const std::string& errorLine = FirstLineWith(lines, kShippedLodCacheFix);
    EXPECT_NE(errorLine.find(ModelPath.generic_string()), std::string::npos) << errorLine;
    EXPECT_EQ(CountLinesWith(lines, "LOD gen:"), 0u);
}

// A packed file cut after the mount gives the content's own reason in the one error. The mount keeps the file open,
// so a cut, not a removal, is what makes the read fail.
TEST_F(PackagedModelLodTest, AShippedRunNamesTheContentsReasonWhenItsLodCacheDoesNotRead)
{
    WriteArchive({{"Assets/.lod/" + ModelGuid.ToString() + ".gelod", {1, 2, 3}}});
    const std::vector<std::string> lines = LoadShippedTwice(InstallRoot / "Assets", /*cutArchiveAfterMount=*/true);
    ASSERT_EQ(CountLinesWith(lines, kShippedLodCacheFix), 1u);
    const std::string& errorLine = FirstLineWith(lines, kShippedLodCacheFix);
    EXPECT_NE(errorLine.find("cannot be read at the file"), std::string::npos) << errorLine;
    EXPECT_EQ(CountLinesWith(lines, "LOD gen:"), 0u);
}

// A shipped run whose asset root lies outside the mounted content says so in the one error: the sign that the two
// roots are spelled differently.
TEST_F(PackagedModelLodTest, AShippedRunNamesALodCacheOutsideTheMountedContent)
{
    WriteArchive({{"Assets/.lod/" + ModelGuid.ToString() + ".gelod", {1, 2, 3}}});
    const fs::path outsideRoot = TemporaryDirectory.Path() / "Elsewhere/Assets";
    fs::create_directories(outsideRoot);
    fs::copy_file(InstallRoot / "Assets/.assetmanifest", outsideRoot / ".assetmanifest");
    fs::copy_file(ModelPath, outsideRoot / ModelPath.filename());
    const std::vector<std::string> lines = LoadShippedTwice(outsideRoot);
    ASSERT_EQ(CountLinesWith(lines, kShippedLodCacheFix), 1u);
    const std::string& errorLine = FirstLineWith(lines, kShippedLodCacheFix);
    EXPECT_NE(errorLine.find("is outside the game's content"), std::string::npos) << errorLine;
}

// A shipped run takes its mount root and its asset root from one text, the executable's folder, so a game started
// through a second spelling of its install folder (another letter case where the volume ignores case, a symbolic
// link) reads its LOD cache from the packed file.
TEST_F(PackagedModelLodTest, AShippedRunStartedThroughASecondSpellingOfItsFolderReadsTheLodCache)
{
    ModelAsset source(ModelGuid, ModelPath);
    ASSERT_TRUE(source.Load());
    Vector<Mesh> cookedMeshes = source.GetMeshes();
    ASSERT_EQ(cookedMeshes.size(), 1u);
    cookedMeshes.front().ExtraLODs = {{0, 1, 2}};
    cookedMeshes.front().ExtraLODErrors = {0.125f};
    cookedMeshes.front().ExtraLODSloppy = {0};
    const fs::path cookedPath = InstallRoot / "Assets/.lod" / (ModelGuid.ToString() + ".gelod");
    ASSERT_TRUE(WriteLodCache(cookedPath, {17, 29}, ComputeGeneratedLodHash(cookedMeshes), cookedMeshes));
    std::string error;
    ASSERT_TRUE(PackStagedContent(InstallRoot, {}, {}, {cookedPath}, error)) << error;

    std::vector<fs::path> spellings;
    const fs::path otherCase = TemporaryDirectory.Path() / "INSTALL";
    std::error_code ec;
    const bool madeByLetterCase = fs::equivalent(otherCase, InstallRoot, ec);
    if (madeByLetterCase)
        spellings.push_back(otherCase);
    const fs::path link = TemporaryDirectory.Path() / "InstallLink";
    fs::create_directory_symlink(InstallRoot, link, ec);
    const bool madeByLink = !ec;
    if (madeByLink)
        spellings.push_back(link);
    // The test's result records which second spellings this machine could make.
    RecordProperty("secondSpellingByLetterCase", madeByLetterCase ? "made" : "not made");
    RecordProperty("secondSpellingBySymbolicLink", madeByLink ? "made" : "not made");
    ASSERT_FALSE(spellings.empty()) << "this volume gives no second spelling of a folder";

    for (std::size_t index = 0; index < spellings.size(); ++index)
    {
        // The Player's start: the folder as the executable's own (a flat install), both roots derived from it.
        const fs::path& executableDirectory = spellings[index];
        SCOPED_TRACE(executableDirectory.string());
        const fs::path contentRoot = ApplicationPaths::InstallContentRootFor(executableDirectory);
        const fs::path assetRoot = ApplicationPaths::InstallAssetsRootFor(executableDirectory);
        ScopedShippedContent content(contentRoot / FileSystem::kContentArchiveFileName, contentRoot);
        const fs::path userData = TemporaryDirectory.Path() / ("UserData" + std::to_string(index));
        AssetManager assets;
        ASSERT_TRUE(assets.Initialize(assetRoot, nullptr, userData / "AssetDatabase.assetdb",
                                      userData / ".Cache/AssetDatabase"));
        std::vector<std::string> lines;
        {
            TestLog::ScopedEngineLogCapture capture(&lines);
            AssetManager::ScopedThreadAssetManager context(&assets);
            ModelAsset loaded(ModelGuid, assetRoot / ModelPath.filename());
            ASSERT_TRUE(loaded.Load());
            loaded.PostLoad();
            Logger::Log::Flush();
            ASSERT_EQ(loaded.GetMeshes().size(), 1u);
            EXPECT_EQ(loaded.GetMeshes().front().ExtraLODs, cookedMeshes.front().ExtraLODs);
        }
        assets.Shutdown();
        EXPECT_EQ(CountLinesWith(lines, kShippedLodCacheFix), 0u);
        EXPECT_EQ(CountLinesWith(lines, "LOD gen:"), 0u);
    }
}
