// The engine's shader files are read from the game's mounted content (FileSystem::MountedContent) first: a shader that
// only the packed file holds loads with no loose copy.

#include <gtest/gtest.h>

#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderGraph/SgNodeReflector.h"
#include "ScopedShippedContent.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

using Bytes = std::vector<std::uint8_t>;

// A new folder under the temporary folder. With `outsideCodePage` its name has a letter that only UTF-8 holds, as a
// project folder can: on Windows a caller that turns such a path into narrow text throws before it reads.
std::filesystem::path MakeRoot(bool outsideCodePage)
{
    std::filesystem::path name = outsideCodePage ? std::filesystem::path(u8"ge_shader_files_中_")
                                                 : std::filesystem::path("ge_shader_files_");
    name += std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto root = std::filesystem::temp_directory_path() / name;
    std::filesystem::create_directories(root);
    return root;
}

using FileSystem::ScopedShippedContent;

const Bytes kSpirV{0x03, 0x02, 0x23, 0x07, 0x00, 0x00, 0x01, 0x00};

// A shader graph node file that declares the one node `typeId`.
Bytes NodeFile(const std::string& typeId)
{
    const std::string text = "// @category Math/Probe\n// @sgnode " + typeId + "\n// @display \"" + typeId +
                             "\"\nfloat SG_" + typeId + "(float value) { return value; }\n";
    return Bytes(text.begin(), text.end());
}

// The assets folder that ResolveUnderTestAssets resolves a shader name under.
std::filesystem::path g_TestAssets;

std::filesystem::path ResolveUnderTestAssets(const std::filesystem::path& relativePath)
{
    return g_TestAssets / relativePath;
}

// Resolves shader names under `assets` and installs no file loader until the scope ends, then the hooks it found.
class ScopedShaderHooks
{
  public:
    explicit ScopedShaderHooks(std::filesystem::path assets)
        : m_Resolver(Rendering::Utils::GetShaderPathResolver()), m_Loader(Rendering::Utils::GetShaderFileLoader())
    {
        g_TestAssets = std::move(assets);
        Rendering::Utils::SetShaderPathResolver(&ResolveUnderTestAssets);
        Rendering::Utils::SetShaderFileLoader(nullptr);
    }
    ~ScopedShaderHooks()
    {
        Rendering::Utils::SetShaderPathResolver(m_Resolver);
        Rendering::Utils::SetShaderFileLoader(m_Loader);
    }
    ScopedShaderHooks(const ScopedShaderHooks&) = delete;
    ScopedShaderHooks& operator=(const ScopedShaderHooks&) = delete;

  private:
    Rendering::Utils::ShaderPathResolverFunc m_Resolver;
    Rendering::Utils::ShaderFileLoaderFunc m_Loader;
};

} // namespace

// The project folder's name has a letter outside the code page, and the path reaches the read as a path.
TEST(ShaderFilesFromMountedContent, AnEngineShaderLoadsWithNoLooseShaderFile)
{
    const auto root = MakeRoot(true);
    const auto game = root / "Game";
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/Shaders/probe.comp.spv", kSpirV}});
        const auto file = game / "Assets" / "Shaders" / "probe.comp.spv";
        ASSERT_FALSE(std::filesystem::exists(file));
        EXPECT_EQ(Rendering::Utils::ReadFile(file), kSpirV);
        EXPECT_TRUE(Rendering::Utils::ReadFile(game / "Assets" / "Shaders" / "missing.comp.spv").empty());
    }
    std::filesystem::remove_all(root);
}

// A shader name resolves to a file that only the packed file holds, by its name and by its absolute path, and loads.
TEST(ShaderFilesFromMountedContent, AShaderOnlyInThePackedFileResolvesAndLoadsByName)
{
    const auto root = MakeRoot(false);
    const auto game = root / "Game";
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/Shaders/probe.comp.spv", kSpirV}});
        const ScopedShaderHooks hooks(game / "Assets");
        const auto file = game / "Assets" / "Shaders" / "probe.comp.spv";
        ASSERT_FALSE(std::filesystem::exists(file));
        EXPECT_EQ(Rendering::Utils::ResolveShaderPath("Shaders/probe.comp.spv"), file);
        EXPECT_EQ(Rendering::Utils::ResolveShaderPath(file.string().c_str()), file);
        EXPECT_EQ(Rendering::Utils::LoadShaderFile("Shaders/probe.comp.spv"), kSpirV);
        EXPECT_TRUE(Rendering::Utils::ResolveShaderPath("Shaders/missing.comp.spv").empty());
    }
    std::filesystem::remove_all(root);
}

// The project folder's name has a letter outside the code page: the resolver's answer reaches the read as a path,
// for a shader and for a shader package. Red only where narrow text has a code page (Windows).
TEST(ShaderFilesFromMountedContent, AShaderInAFolderWithALetterOutsideTheCodePageResolvesAndLoadsByName)
{
    const auto root = MakeRoot(true);
    const auto game = root / "Game";
    {
        const ScopedShippedContent content(root / "Content.gepak", game,
                                           {{"Assets/Shaders/probe.comp.spv", kSpirV},
                                            {"Assets/Shaders/probe.shaderpkg", kSpirV}});
        const ScopedShaderHooks hooks(game / "Assets");
        EXPECT_EQ(Rendering::Utils::ResolveShaderPath("Shaders/probe.comp.spv"),
                  game / "Assets" / "Shaders" / "probe.comp.spv");
        EXPECT_EQ(Rendering::Utils::LoadShaderFile("Shaders/probe.comp.spv"), kSpirV);
        EXPECT_EQ(Rendering::ResolveShaderPkgPath("Shaders/probe"), game / "Assets" / "Shaders" / "probe.shaderpkg");
    }
    std::filesystem::remove_all(root);
}

// With nothing mounted, as in a development run, a loose shader keeps its answer and a missing one resolves nowhere.
TEST(ShaderFilesFromMountedContent, ALooseShaderInADevelopmentRunKeepsItsAnswer)
{
    const auto root = MakeRoot(false);
    const auto file = root / "Assets" / "Shaders" / "loose.frag.spv";
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(kSpirV.data()),
                                                static_cast<std::streamsize>(kSpirV.size()));
    {
        const ScopedShaderHooks hooks(root / "Assets");
        EXPECT_EQ(Rendering::Utils::ResolveShaderPath("Shaders/loose.frag.spv"), file);
        EXPECT_EQ(Rendering::Utils::ResolveShaderPath(file.string().c_str()), file);
        EXPECT_EQ(Rendering::Utils::LoadShaderFile("Shaders/loose.frag.spv"), kSpirV);
        EXPECT_TRUE(Rendering::Utils::ResolveShaderPath("Shaders/missing.frag.spv").empty());
        EXPECT_TRUE(Rendering::Utils::ResolveShaderPath((root / "missing.frag.spv").string().c_str()).empty());
    }
    std::filesystem::remove_all(root);
}

// The node library is built from node files that only the packed file holds; a file in a folder the walk skips stays
// out of it.
TEST(ShaderFilesFromMountedContent, AShaderGraphsNodeLibraryIsFoundWithNoLooseNodeFile)
{
    const auto root = MakeRoot(false);
    const auto game = root / "Game";
    {
        const ScopedShippedContent content(root / "Content.gepak", game,
                                           {{"Assets/Shaders/Graph/Nodes/Math/Probe.glsl", NodeFile("PackedProbe")},
                                            {"Assets/Shaders/Graph/Nodes/Library/Cached.glsl", NodeFile("CachedProbe")}});
        const auto nodesRoot = game / "Assets" / "Shaders" / "Graph" / "Nodes";
        ASSERT_FALSE(std::filesystem::exists(nodesRoot));
        const ShaderGraph::SgNodeLibraryIndex library = ShaderGraph::SgNodeReflector::BuildIndex(nodesRoot, {});
        EXPECT_TRUE(library.NodesByType.contains("PackedProbe"));
        EXPECT_FALSE(library.NodesByType.contains("CachedProbe"));
    }
    std::filesystem::remove_all(root);
}

// An engine package asked for by an absolute path that only the packed file holds resolves, with its extension and
// without it.
TEST(ShaderFilesFromMountedContent, AnEnginePackageAskedForByAnAbsolutePathThatOnlyThePackedFileHoldsResolves)
{
    const auto root = MakeRoot(false);
    const auto game = root / "Game";
    {
        const ScopedShippedContent content(root / "Content.gepak", game, {{"Assets/Shaders/probe.shaderpkg", kSpirV}});
        const auto file = game / "Assets" / "Shaders" / "probe.shaderpkg";
        ASSERT_FALSE(std::filesystem::exists(file));
        EXPECT_EQ(Rendering::ResolveShaderPkgPath(file.string()), file);
        EXPECT_EQ(Rendering::ResolveShaderPkgPath((game / "Assets" / "Shaders" / "probe").string()), file);
        EXPECT_TRUE(Rendering::ResolveShaderPkgPath((game / "Assets" / "Shaders" / "missing").string()).empty());
    }
    std::filesystem::remove_all(root);
}

// A run with a content folder and a packed file at one folder (a development run over a packed tree) takes the node
// files of the folder's walk and the node files that only the packed file holds. A path that both hold, in any letter
// case, is reflected once.
TEST(ShaderFilesFromMountedContent, AShaderGraphsNodeLibraryInARunWithAContentFolderHoldsTheLooseAndThePackedNodes)
{
    const auto root = MakeRoot(false);
    const auto game = root / "Game";
    const auto nodesRoot = game / "Assets" / "Shaders" / "Graph" / "Nodes";
    std::filesystem::create_directories(nodesRoot / "Math");
    const Bytes loose = NodeFile("LooseProbe");
    std::ofstream(nodesRoot / "Math" / "Loose.glsl", std::ios::binary)
        .write(reinterpret_cast<const char*>(loose.data()), static_cast<std::streamsize>(loose.size()));
    FileSystem::ContentArchiveWriter writer;
    writer.Add("Assets/Shaders/Graph/Nodes/Math/Packed.glsl", {NodeFile("PackedProbe")});
    writer.Add("Assets/Shaders/Graph/Nodes/MATH/LOOSE.glsl", {NodeFile("LooseProbe")});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    FileSystem::ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    FileSystem::MountContent(std::move(sources));
    const ShaderGraph::SgNodeLibraryIndex library = ShaderGraph::SgNodeReflector::BuildIndex(nodesRoot, {});
    FileSystem::MountContent({});
    ASSERT_TRUE(library.NodesByType.contains("LooseProbe"));
    EXPECT_EQ(library.NodesByType.at("LooseProbe").Overloads.size(), 1u);
    EXPECT_TRUE(library.NodesByType.contains("PackedProbe"));
    std::filesystem::remove_all(root);
}
