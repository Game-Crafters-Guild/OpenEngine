// The engine's text asset files hold LF line ends in every checkout: .gitattributes gives each format
// `text eol=lf`. The test reads the files that StageTestAssets copied from the working tree, as the
// manifest of each mirror lists them (cmake/PruneStagedMirrorOrphans.cmake).

#include <gtest/gtest.h>

#include "FileSystem/SharedFileRead.h"
#include "StagedTestPaths.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

// The text formats that the engine reads and writes. Each one has a `text eol=lf` line in .gitattributes.
constexpr auto kTextAssetExtensions = std::to_array<std::string_view>(
    {".scene", ".prefab", ".timeline", ".clipset", ".material", ".mat", ".mtlx", ".graph", ".animgraph", ".anim",
     ".animation", ".animlib", ".animationlib", ".animcontroller", ".spriteframes", ".rendergraph", ".renderpipeline",
     ".terrainmatlib", ".particlestack", ".lensflare", ".flareatlas", ".oceanpreset", ".oceansettings", ".scribe",
     ".config"});

// A StageTestAssets mirror that holds text asset files: its folder under the staged root, and the
// repository folder that it copies.
struct StagedMirror
{
    std::string_view Staged;
    std::string_view Source;
};

constexpr auto kMirrorsWithTextAssets = std::to_array<StagedMirror>({
    {"Assets", "Engine/Assets"},
    {"Apps/Editor/ProjectTemplates", "Apps/Editor/ProjectTemplates"},
    {"Engine/Tests/Fixtures", "Engine/Tests/Fixtures"},
    {"Tests/Projects/Biggles/Assets/Scenes", "Tests/Projects/Biggles/Assets/Scenes"},
    {"Tests/Projects/WASDDemo/Assets", "Tests/Projects/WASDDemo/Assets"},
    {"Tools/Web/smoke-project/Assets/Scenes", "Tools/Web/smoke-project/Assets/Scenes"},
    {"Tools/Web/smoke-project/Assets/Particles", "Tools/Web/smoke-project/Assets/Particles"},
});

bool IsTextAssetFile(std::string_view relativePath)
{
    const std::string extension = PathToUtf8(PathFromUtf8(relativePath).extension());
    return std::ranges::find(kTextAssetExtensions, extension) != kTextAssetExtensions.end();
}

// The manifests that the mirror into `stagedFolder` wrote beside it: `<folder name>.<key>.mirror-manifest`.
std::vector<std::filesystem::path> FindMirrorManifests(const std::filesystem::path& stagedFolder)
{
    const std::string prefix = PathToUtf8(stagedFolder.filename()) + ".";
    constexpr std::string_view kManifestSuffix = ".mirror-manifest";
    std::vector<std::filesystem::path> manifests;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(stagedFolder.parent_path(), error))
    {
        const std::string name = PathToUtf8(entry.path().filename());
        if (entry.is_regular_file() && name.starts_with(prefix) && name.ends_with(kManifestSuffix))
            manifests.push_back(entry.path());
    }
    return manifests;
}

// The 1-based line of the first carriage return in `text`; 0 when `text` holds none.
std::size_t FirstCarriageReturnLine(std::string_view text)
{
    const std::size_t at = text.find('\r');
    if (at == std::string_view::npos)
        return 0;
    return static_cast<std::size_t>(std::ranges::count(text.substr(0, at), '\n')) + 1;
}

} // namespace

TEST(TextAssetLineEnds, StagedTextAssetFilesHoldNoCarriageReturn)
{
    const std::filesystem::path stagedRoot = TestPaths::StagedRoot();
    for (const StagedMirror& mirror : kMirrorsWithTextAssets)
    {
        int checkedFiles = 0;
        const std::filesystem::path stagedFolder = stagedRoot / PathFromUtf8(mirror.Staged);
        const std::vector<std::filesystem::path> manifests = FindMirrorManifests(stagedFolder);
        ASSERT_FALSE(manifests.empty()) << "No mirror manifest is beside " << PathToUtf8(stagedFolder)
                                        << ". Build StageTestAssets.";
        for (const std::filesystem::path& manifest : manifests)
        {
            std::string listing;
            ASSERT_TRUE(ReadFileTextShared(manifest, listing)) << PathToUtf8(manifest);
            // CMake writes the manifest with the platform's line end.
            for (const std::string_view manifestLine : Split(listing, '\n'))
            {
                const std::string_view relativePath = TrimWhitespaceView(manifestLine);
                if (relativePath.empty() || !IsTextAssetFile(relativePath))
                    continue;
                const std::filesystem::path stagedFile = stagedFolder / PathFromUtf8(relativePath);
                std::string text;
                if (!ReadFileTextShared(stagedFile, text))
                {
                    ADD_FAILURE() << "Cannot read " << PathToUtf8(stagedFile);
                    continue;
                }
                ++checkedFiles;
                const std::size_t line = FirstCarriageReturnLine(text);
                if (line == 0)
                    continue;
                const std::string sourceFile = std::string(mirror.Source) + "/" + std::string(relativePath);
                ADD_FAILURE() << sourceFile << " holds a carriage return on line " << line
                              << ". The engine's text asset files take LF line ends: .gitattributes gives `*"
                              << PathToUtf8(PathFromUtf8(relativePath).extension())
                              << " text eol=lf`. A working tree that checked the file out before that rule keeps"
                                 " CRLF. When the file has no uncommitted change, delete it, run `git checkout -- "
                              << sourceFile << "`, and build StageTestAssets. When it has an uncommitted change,"
                                 " commit it: `git add` stores LF, and the next checkout writes LF.";
            }
        }
        EXPECT_GT(checkedFiles, 0) << "The mirror " << mirror.Staged
                                   << " holds no text asset file: remove it from kMirrorsWithTextAssets.";
    }
}
