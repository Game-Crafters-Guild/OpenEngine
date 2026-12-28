// The asset readers outside the FileSystem module ask the game's mounted content (FileSystem::MountedContent) first:
// a file that its packed file holds is read from the packed file, with no loose copy and over a loose copy.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AnimationGraphAsset.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ClipSetAsset.h"
#include "Assets/SceneAsset.h"
#include "EngineLogCapture.h"
#include "FileSystem/Content/ContentSources.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "ScopedShippedContent.h"
#include "Types/ByteBuffer.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

using Bytes = std::vector<std::uint8_t>;
using FileSystem::ScopedShippedContent;

std::filesystem::path MakeRoot()
{
    const auto root = std::filesystem::temp_directory_path() /
                      ("ge_mounted_asset_read_" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(root);
    return root;
}

Bytes Filled(std::size_t count, std::uint8_t seed)
{
    Bytes bytes(count);
    for (std::size_t i = 0; i < count; ++i)
        bytes[i] = static_cast<std::uint8_t>(seed + i * 7);
    return bytes;
}

void WriteAll(const std::filesystem::path& file, const Bytes& bytes)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

Bytes Taken(const AssetDecodeInput& input)
{
    ByteBuffer bytes;
    EXPECT_TRUE(TakeAssetDecodeInputFile(input, bytes)) << input.Path;
    return Bytes(bytes.Data(), bytes.Data() + bytes.Size());
}

} // namespace

// A glTF buffer is a decode input read to its declared length: a prefix of the packed file's entry, the whole entry
// when the prefix is longer, and the packed bytes when a loose file with other bytes is at the same path.
TEST(MountedContentAssetRead, ADecodeInputPrefixOfAPackedFileIsReadFromThePackedFile)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    const Bytes buffer = Filled(48, 3);
    const Bytes shadowed = Filled(20, 1);
    WriteAll(game / "Assets" / "shadowed.bin", Filled(20, 200));
    {
        const ScopedShippedContent content(root / "Content.gepak", game,
                                           {{"Assets/triangle.bin", buffer}, {"Assets/shadowed.bin", shadowed}});
        const auto file = game / "Assets" / "triangle.bin";
        EXPECT_EQ(Taken({file, 36}), Bytes(buffer.begin(), buffer.begin() + 36));
        EXPECT_EQ(Taken({file, 100}), buffer);
        EXPECT_EQ(Taken({file, std::nullopt}), buffer);
        EXPECT_EQ(Taken({game / "Assets" / "shadowed.bin", 8}), Bytes(shadowed.begin(), shadowed.begin() + 8));
    }
    std::filesystem::remove_all(root);
}

// A decode input under the packed file that neither it nor the disk holds fails, the prefix read and the whole read,
// and logs no line: the caller decides what a miss means (an asset load through the read queue carries the content's
// error in its result).
TEST(MountedContentAssetRead, ADecodeInputMissingEverywhereFailsAndLogsNothing)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    const auto missing = game / "Assets" / "missing.bin";
    std::vector<Logger::LogMessage> lines;
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/a.bin", Filled(8, 1)}});
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Trace);
        ByteBuffer bytes;
        EXPECT_FALSE(TakeAssetDecodeInputFile({missing, 16}, bytes));
        EXPECT_FALSE(TakeAssetDecodeInputFile({missing, std::nullopt}, bytes));
        EXPECT_EQ(bytes.Size(), 0u);
        Logger::Log::Flush();
    }
    EXPECT_TRUE(lines.empty()) << lines.size() << " lines, the first: " << lines.front().Message;
    std::filesystem::remove_all(root);
}

// A decode input that the packed file holds but does not read (the packed file cut to no bytes after the mount) fails,
// the prefix read and the whole read each with one logged error that names the file.
TEST(MountedContentAssetRead, ADecodeInputThatThePackedFileDoesNotReadFailsWithOneErrorThatNamesIt)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    std::vector<Logger::LogMessage> lines;
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/cut.bin", Filled(64, 1)}});
        std::filesystem::resize_file(root / "Content.gepak", 0);
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Error);
        ByteBuffer bytes;
        EXPECT_FALSE(TakeAssetDecodeInputFile({game / "Assets" / "cut.bin", 16}, bytes));
        EXPECT_FALSE(TakeAssetDecodeInputFile({game / "Assets" / "cut.bin", std::nullopt}, bytes));
        EXPECT_EQ(bytes.Size(), 0u);
        Logger::Log::Flush();
    }
    const auto named = std::ranges::count_if(
        lines, [](const Logger::LogMessage& line) { return line.Message.find("Assets/cut.bin") != std::string::npos; });
    EXPECT_EQ(named, 2) << "each read logs its own one error that names the file";
    EXPECT_EQ(lines.size(), 2u) << "no other error";
    std::filesystem::remove_all(root);
}

// The probes before a read ask the mounted content first: a packed scene with no loose copy exists and loads.
TEST(MountedContentAssetRead, APackedSceneWithNoLooseCopyExistsAndLoads)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    const std::string text = "[scene]\nname = \"Packed\"\n";
    {
        const ScopedShippedContent content(root / "Content.gepak", game,
                                           {{"Assets/a.scene", Bytes(text.begin(), text.end())}});
        SceneAsset scene(GUID::Generate(), game / "Assets" / "a.scene", AssetType::Scene);
        EXPECT_TRUE(scene.Exists());
        EXPECT_TRUE(scene.Load());
        EXPECT_EQ(scene.GetText(), text);
    }
    std::filesystem::remove_all(root);
}

// With nothing mounted the probe asks the content for no memory before it asks the disk.
TEST(MountedContentAssetRead, WithNothingMountedAnAssetProbeAsksForNoMemory)
{
    FileSystem::MountContent({});
    const SceneAsset scene(GUID::Generate(), std::filesystem::temp_directory_path() / "Game" / "a.scene",
                           AssetType::Scene);
    bool exists = true;
    std::uint64_t allocations = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        exists = scene.Exists();
        allocations = scope.Count();
    }
    EXPECT_FALSE(exists);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(allocations, 0u);
}

// An asset path that only the packed file holds is available, as a loose file is; a path that neither holds is not.
TEST(MountedContentAssetRead, AnAssetPathThatIsOnlyInThePackedFileIsAvailable)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    WriteAll(game / "Assets" / "loose.bin", Filled(4, 9));
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/Shaders/probe.comp.spv", Filled(8, 1)}});
        const AssetRegistry registry;
        const auto packed = game / "Assets" / "Shaders" / "probe.comp.spv";
        ASSERT_FALSE(std::filesystem::exists(packed));
        EXPECT_TRUE(registry.IsAssetPathAvailable(packed));
        EXPECT_TRUE(registry.IsAssetPathAvailable(game / "Assets" / "loose.bin"));
        EXPECT_FALSE(registry.IsAssetPathAvailable(game / "Assets" / "Shaders" / "missing.comp.spv"));
    }
    std::filesystem::remove_all(root);
}

// An animation graph and a clip set that only the packed file holds load by Load(), the read a synchronous load
// makes (AssetManager::LoadAssetSynchronous, AnimationGraphSystem for a graph not loaded), to the documents read loose.
TEST(MountedContentAssetRead, APackedAnimationGraphAndClipSetLoadWithNoLooseCopy)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    const std::string graphText = R"({"rootNode":{"type":"Clip","clip":"walk"}})";
    const std::string clipsText = R"({"clips":["walk","run"]})";
    const Bytes graphBytes(graphText.begin(), graphText.end());
    const Bytes clipsBytes(clipsText.begin(), clipsText.end());
    const auto graphFile = game / "Assets" / "Walk.animgraph";
    const auto clipsFile = game / "Assets" / "Moves.clipset";
    WriteAll(graphFile, graphBytes);
    WriteAll(clipsFile, clipsBytes);
    AnimationGraphAsset looseGraph(GUID::Generate(), graphFile);
    ClipSetAsset looseClips(GUID::Generate(), clipsFile);
    ASSERT_TRUE(looseGraph.Load());
    ASSERT_TRUE(looseClips.Load());
    EXPECT_EQ(looseGraph.GetDocument().at("rootNode").at("clip"), "walk");
    EXPECT_EQ(looseClips.GetDocument().at("clips").size(), 2u);
    std::filesystem::remove(graphFile);
    std::filesystem::remove(clipsFile);
    {
        const ScopedShippedContent content(root / "Content.gepak", game,
                                           {{"Assets/Walk.animgraph", graphBytes}, {"Assets/Moves.clipset", clipsBytes}});
        AnimationGraphAsset graph(GUID::Generate(), graphFile);
        ClipSetAsset clips(GUID::Generate(), clipsFile);
        EXPECT_TRUE(graph.Load());
        EXPECT_TRUE(clips.Load());
        EXPECT_EQ(graph.GetDocument(), looseGraph.GetDocument());
        EXPECT_EQ(clips.GetDocument(), looseClips.GetDocument());
    }
    std::filesystem::remove_all(root);
}

// An asset in the packed file has a file, also when its source has no fixed manifest.
TEST(MountedContentAssetRead, AnAssetInThePackedFileHasAFile)
{
    const auto root = MakeRoot();
    const auto game = root / "Game";
    AssetRegistry registry;
    ASSERT_TRUE(registry.Initialize(nullptr));
    const auto registerMaterial = [&](const char* name)
    {
        AssetMetadata material;
        material.Guid = GUID::Generate();
        material.Type = AssetType::Material;
        material.Path = game / "Assets" / name;
        EXPECT_TRUE(registry.RegisterAssetMetadata(material));
        return material.Guid;
    };
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/bark.material", Filled(8, 1)}});
        EXPECT_TRUE(registry.HasAssetFile(registerMaterial("bark.material")));
        EXPECT_FALSE(registry.HasAssetFile(registerMaterial("lost.material")));
    }
    registry.Shutdown();
    std::filesystem::remove_all(root);
}
