// The terrain's Heightmap row picker: the raw heightmaps and the images of more than 8 bits a sample
// first, with their grid and sample type; the other images behind "Show all images"; no other texture.
// A project with no heightmap reads how to add one, and a drop still takes every image the base reads.
//
// BOUNDARY: the field is configured by TerrainHeightmapCandidates::ApplyTo, the function the Base section's row
// calls, and its picker's provider is read directly; the SearchDialog is not opened.

#include <gtest/gtest.h>

#include "Terrain/TerrainHeightmapCandidates.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/EditorAssetRegistrations.h"
#include "Editor/DragDropPayloads.h"
#include "Image/Encode.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "UI/AssetField.h"
#include "UI/Controls/SearchDialog.h"
#include "UI/Interaction/DropTarget.h"

#include "../TestTempDir.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

// Opens the field's picker provider, as the picker button does.
class HeightmapFieldProbe : public AssetField
{
public:
    using AssetField::CreateProvider;
};

// The raw heightmaps, listed by default.
const std::vector<std::string> kRawHeightmaps = {"hills.r16", "hills.r32"};
// The images of more than 8 bits a sample, listed by default: a 16-bit gray PNG and a Radiance HDR.
const std::vector<std::string> kDeepImages = {"hills_16bit.png", "hills.hdr"};
// Images of 8 bits a sample or of no header the decoder reads, held back by default.
const std::vector<std::string> kHeldBackImages = {"hills_gray8.png", "hills.jpg", "hills.jpeg", "hills.tga",
                                                  "hills.bmp"};
// Textures in formats the heightmap base cannot decode.
const std::vector<std::string> kOtherTextures = {"logo.svg", "normal.dds", "sky.exr", "albedo.ktx", "albedo.ktx2"};
// What a refused drop on the row says.
constexpr const char* kRefusal =
    "Drop a .r16 or .r32 heightmap, or a PNG, JPEG, TGA, BMP, HDR, PSD, GIF, PIC or PNM image.";
// The status line of a project that holds no file the picker lists by default.
constexpr const char* kNoHeightmaps = "Drag a .r16, .r32, .hdr or 16-bit PNG/PSD/PNM into Assets.";
// The side of the square grid each raw fixture holds.
constexpr uint32_t kRawSide = 129;
// The side of each 8-bit RGBA PNG fixture.
constexpr uint32_t kPngSide = 4;
// The side of each header-only gray PNG fixture.
constexpr uint32_t kGrayPngSide = 64;
// A Radiance HDR header of a 3 x 2 image (its rows hold no pixels).
constexpr const char* kRadianceHeader = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 3\n";
// How long a search may take to deliver its last batch.
constexpr std::chrono::seconds kSearchTimeout{10};

// The batches one search delivers, in order, filled from the test thread and from the job.
struct SearchBatches
{
    std::mutex Mutex;
    std::condition_variable Done;
    std::vector<std::vector<SearchResultItem>> Batches;
    std::vector<bool> Complete;
};

std::vector<std::string> Concat(std::vector<std::string> a, const std::vector<std::string>& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

std::vector<std::string> Sorted(std::vector<std::string> files)
{
    std::ranges::sort(files);
    return files;
}

std::string BigEndian32(uint32_t value)
{
    return {static_cast<char>(value >> 24), static_cast<char>(value >> 16), static_cast<char>(value >> 8),
            static_cast<char>(value)};
}

// The signature and IHDR of a gray PNG of `bitDepth`, then an empty IDAT: the header alone.
std::string GrayPngHeader(uint32_t side, uint8_t bitDepth)
{
    std::string png("\x89PNG\r\n\x1a\n", 8);
    png += BigEndian32(13) + "IHDR" + BigEndian32(side) + BigEndian32(side);
    png += std::string{static_cast<char>(bitDepth), '\0', '\0', '\0', '\0'};
    png += BigEndian32(0) + BigEndian32(0) + "IDAT" + BigEndian32(0);
    return png;
}

// Writes the fixture `path` names: a square raw grid for .r16 and .r32 ("odd" in the name: 5 bytes, no
// grid), an 8-bit RGBA PNG for "*_color.png", a gray PNG header for "*_16bit.png" and "*_gray8.png", a
// Radiance header for .hdr, and five bytes for every other file.
void WriteFixture(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const std::string name = path.filename().string();
    const std::string ext = path.extension().string();
    if (name.ends_with("_color.png"))
    {
        const std::vector<uint8_t> rgba(kPngSide * kPngSide * 4, 128);
        ASSERT_TRUE(Image::WritePngFile(path, rgba, kPngSide, kPngSide)) << path.string();
        return;
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << path.string();
    if (name.ends_with("_16bit.png") || name.ends_with("_gray8.png"))
    {
        out << GrayPngHeader(kGrayPngSide, name.ends_with("_16bit.png") ? 16 : 8);
        return;
    }
    if (ext == ".hdr")
    {
        out << kRadianceHeader;
        return;
    }
    const size_t bytesPerSample = ext == ".r16" ? 2 : ext == ".r32" ? 4 : 0;
    if (bytesPerSample == 0 || name.find("odd") != std::string::npos)
    {
        out << "DUMMY";
        return;
    }
    out << std::string(static_cast<size_t>(kRawSide) * kRawSide * bytesPerSample, '\0');
}

class TerrainHeightmapPicker : public ::testing::Test
{
protected:
    void TearDown() override
    {
        m_Registry.Shutdown();
        m_Pool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    // A project holding `projectFiles` under Assets/Terrain, and an editor mount holding an icon in
    // each format a terrain could otherwise list.
    void Mount(const std::vector<std::string>& projectFiles)
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_terrain_heightmap_picker");
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
        const std::filesystem::path project = m_Root / "Project" / "Assets";
        const std::filesystem::path editor = m_Root / "Editor" / "Assets";
        for (const std::string& file : projectFiles)
            WriteFixture(project / "Terrain" / file);
        WriteFixture(editor / "Icons" / "2d.svg");
        WriteFixture(editor / "Icons" / "TitleBarLogo.png");

        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        ASSERT_TRUE(m_Registry.Initialize(project, m_Pool.get()));
        (void)m_Registry.ScanDirectoryAsync(project, true).get();
        ASSERT_TRUE(m_Registry.RegisterSource(MakeEditorAssetSource(editor)));
        m_Registry.WaitForStartupScan(kAssetSourceAliasEditor);

        // Instrument check: the editor's PNG is a texture the picker could list.
        AssetMetadata icon{};
        ASSERT_TRUE(m_Registry.TryGetAssetMetadata(editor / "Icons" / "TitleBarLogo.png", icon));
        ASSERT_EQ(icon.Type, AssetType::Texture);

        m_Field.SetAssetRegistry(&m_Registry);
        TerrainHeightmapCandidates::ApplyTo(m_Field, m_Registry, *m_Pool);
        Open();
    }

    // Opens the picker again: a new provider, as each press of the picker button makes.
    void Open()
    {
        m_Provider = m_Field.CreateProvider();
        ASSERT_NE(m_Provider, nullptr);
    }

    // The feedback of a drop of the project's file `file` on the field.
    UI::Interaction::DropFeedback DropOf(const std::string& file)
    {
        Editor::AssetPathsDragPayload payload;
        payload.paths = {m_Root / "Project" / "Assets" / "Terrain" / file};
        UI::Interaction::DropRequest request;
        request.payload = UI::Interaction::DragPayload::Create(std::move(payload));
        return m_Field.CanDrop(request);
    }

    // The facts that lead the detail line of the row the last search listed for `file`, before its
    // path; empty when it listed no such row or the row has no facts.
    std::string FactsOf(const std::string& file) const
    {
        for (const SearchResultItem& item : m_Results)
        {
            const size_t pathStart = item.Detail.rfind(" - ");
            if (std::filesystem::path(item.Detail).filename().string() == file && pathStart != std::string::npos)
                return item.Detail.substr(0, pathStart);
        }
        return {};
    }

    std::string Summary() const { return m_Provider->FormatResultSummary(m_Results); }

    // The file names the picker lists for `query`.
    std::vector<std::string> Listed(const std::string& query)
    {
        m_Results.clear();
        for (std::vector<SearchResultItem>& batch : Search(query))
            m_Results.insert(m_Results.end(), batch.begin(), batch.end());
        return FileNames(m_Results);
    }

    // The batches the picker delivers for `query`, up to the last one.
    std::vector<std::vector<SearchResultItem>> Search(const std::string& query)
    {
        auto batches = std::make_shared<SearchBatches>();
        m_Provider->BeginSearch(query, [batches](std::vector<SearchResultItem> batch, bool isComplete) {
            std::lock_guard lock(batches->Mutex);
            batches->Batches.push_back(std::move(batch));
            batches->Complete.push_back(isComplete);
            batches->Done.notify_all();
        });
        std::unique_lock lock(batches->Mutex);
        const bool completed = batches->Done.wait_for(lock, kSearchTimeout, [&batches] {
            return !batches->Complete.empty() && batches->Complete.back();
        });
        EXPECT_TRUE(completed) << "the search for '" << query << "' delivered no last batch";
        m_Complete = batches->Complete;
        return batches->Batches;
    }

    // The file names of the result rows; the action row is no file.
    static std::vector<std::string> FileNames(const std::vector<SearchResultItem>& items)
    {
        std::vector<std::string> files;
        for (const SearchResultItem& item : items)
        {
            if (!item.IsAction)
                files.push_back(std::filesystem::path(item.Detail).filename().string());
        }
        return files;
    }

    // The label of the last search's action row; empty when it ended with none.
    std::string ActionLabel() const
    {
        return !m_Results.empty() && m_Results.back().IsAction ? m_Results.back().Label : std::string{};
    }

    // Runs the last search's action row ("Show all images" or "Show heightmaps only"), as a press on it does.
    void RunActionRow()
    {
        ASSERT_FALSE(ActionLabel().empty()) << "the last search ended with no action row";
        m_Provider->RunAction(m_Results.back());
    }

    std::filesystem::path m_Root;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    AssetRegistry m_Registry;
    HeightmapFieldProbe m_Field;
    std::unique_ptr<ISearchProvider> m_Provider;
    std::vector<SearchResultItem> m_Results;
    // Whether each batch of the last Search was its last.
    std::vector<bool> m_Complete;
};

TEST_F(TerrainHeightmapPicker, ListsTheHeightmapsAndShowsEveryOtherImageTheTerrainReadsBehindOneAction)
{
    Mount(Concat(Concat(Concat(kRawHeightmaps, kDeepImages), kHeldBackImages), kOtherTextures));

    EXPECT_EQ(Sorted(Listed("")), Sorted(Concat(kRawHeightmaps, kDeepImages)));
    EXPECT_EQ(Summary(), "4 results. 5 more in all images");
    EXPECT_EQ(ActionLabel(), "Show all images (5)");

    RunActionRow();
    EXPECT_EQ(Sorted(Listed("")), Sorted(Concat(Concat(kRawHeightmaps, kDeepImages), kHeldBackImages)));
    EXPECT_EQ(ActionLabel(), "Show heightmaps only");
}

// The first opening reads the image headers on a job, and a later one finds them cached: both list the
// same rows in the same order, the raw heightmaps first, so the dialog preselects the same first row.
TEST_F(TerrainHeightmapPicker, AColdAndAWarmOpeningListTheSameRowsInTheSameOrder)
{
    Mount({"dunes.r16", "ridge_long.r32", "hills.hdr", "mesa_16bit.png", "ash_gray8.png"});
    const std::vector<std::string> expected = {"dunes.r16", "ridge_long.r32", "hills.hdr", "mesa_16bit.png"};

    EXPECT_EQ(Listed(""), expected) << "the first opening, with no header read yet";
    Open();
    EXPECT_EQ(Listed(""), expected) << "a later opening, with every header cached";
}

// "Show all images" lists the heightmaps first and the other images after them, and its last row
// returns to the default list.
TEST_F(TerrainHeightmapPicker, ShowAllListsTheHeightmapsFirstAndEndsWithTheWayBack)
{
    Mount({"dunes.r16", "mesa_16bit.png", "ash.jpg", "cliffs_gray8.png"});
    Listed("");

    RunActionRow();
    EXPECT_EQ(Listed(""), (std::vector<std::string>{"dunes.r16", "mesa_16bit.png", "ash.jpg", "cliffs_gray8.png"}));
    EXPECT_EQ(ActionLabel(), "Show heightmaps only");
    EXPECT_EQ(Summary(), "4 results");

    RunActionRow();
    EXPECT_EQ(Listed(""), (std::vector<std::string>{"dunes.r16", "mesa_16bit.png"}));
    EXPECT_EQ(ActionLabel(), "Show all images (2)");
}

// The detail line says why a row is listed: its grid and its sample type, before its path.
TEST_F(TerrainHeightmapPicker, EachRowLeadsWithItsGridAndSampleType)
{
    Mount({"hills.r16", "hills.r32", "odd.r16", "hills_16bit.png", "hills.hdr", "hills_gray8.png",
           "cliffs_color.png"});

    Listed("");
    EXPECT_EQ(FactsOf("hills.r16"), "129 x 129, 16-bit");
    EXPECT_EQ(FactsOf("hills.r32"), "129 x 129, 32-bit float");
    EXPECT_EQ(FactsOf("odd.r16"), "16-bit, set Samples X and Samples Z");
    EXPECT_EQ(FactsOf("hills_16bit.png"), "64 x 64, 16-bit");
    EXPECT_EQ(FactsOf("hills.hdr"), "3 x 2, 32-bit float");
    RunActionRow();
    Listed("");
    EXPECT_EQ(FactsOf("hills_gray8.png"), "64 x 64, 8-bit");
    EXPECT_EQ(FactsOf("cliffs_color.png"), "4 x 4, 8-bit");
}

TEST_F(TerrainHeightmapPicker, AQueryThatMatchesOnlyHeldBackImagesSaysWhereTheyAre)
{
    Mount({"hills.r16", "cliffs_color.png"});

    EXPECT_TRUE(Listed("cliffs").empty());
    EXPECT_EQ(Summary(), "No results found. 1 more in all images");
    EXPECT_EQ(ActionLabel(), "Show all images (1)");
}

TEST_F(TerrainHeightmapPicker, AQueryThatMatchesNothingSaysNoResults)
{
    Mount(Concat(kRawHeightmaps, kHeldBackImages));

    EXPECT_TRUE(Listed("nothing-is-named-this").empty());
    EXPECT_EQ(Summary(), "No results found");
    EXPECT_EQ(ActionLabel(), "");
}

// A project with only 8-bit images reads what the picker lists and how to add one, and offers its images.
TEST_F(TerrainHeightmapPicker, AProjectWithOnlyEightBitImagesSaysWhatIsListedAndOffersItsImages)
{
    Mount(Concat(kOtherTextures, {"cliffs_color.png"}));

    EXPECT_TRUE(Listed("").empty());
    EXPECT_EQ(Summary(), kNoHeightmaps);
    EXPECT_EQ(ActionLabel(), "Show all images (1)");
}

// A project with no image the terrain reads gets the same line and no action row.
TEST_F(TerrainHeightmapPicker, AProjectWithNoImageTheTerrainReadsSaysWhatIsListed)
{
    Mount(kOtherTextures);

    EXPECT_TRUE(Listed("").empty());
    EXPECT_EQ(Summary(), kNoHeightmaps);
    EXPECT_EQ(ActionLabel(), "");
}

// "Show all images" lasts one opening of the picker.
TEST_F(TerrainHeightmapPicker, TheNextOpeningListsTheHeightmapsFirstAgain)
{
    Mount({"hills.r16", "cliffs_color.png"});
    Listed("");
    RunActionRow();
    EXPECT_EQ(Sorted(Listed("")), Sorted({"cliffs_color.png", "hills.r16"}));

    Open();
    EXPECT_EQ(Listed(""), std::vector<std::string>{"hills.r16"});
    EXPECT_EQ(ActionLabel(), "Show all images (1)");
}

// The opening reads no image header on the UI thread: the raw heightmaps arrive at once, and the
// 16-bit image fills in from the job that reads its header.
TEST_F(TerrainHeightmapPicker, TheOpeningListsTheRawHeightmapsAtOnceAndTheDeepImagesFromAJob)
{
    Mount({"hills.r16", "cliffs_16bit.png"});

    const std::vector<std::vector<SearchResultItem>> batches = Search("");
    ASSERT_EQ(batches.size(), 2u);
    EXPECT_EQ(m_Complete, (std::vector<bool>{false, true}));
    EXPECT_EQ(FileNames(batches[0]), std::vector<std::string>{"hills.r16"});
    EXPECT_EQ(FileNames(batches[1]), std::vector<std::string>{"cliffs_16bit.png"});
}

// A keystroke reads no file: the facts of an image come from the header read when the picker first
// listed it, so they stay after the file is gone from the disk.
TEST_F(TerrainHeightmapPicker, AnImageHeaderIsReadOnceNotAtEveryKeystroke)
{
    Mount({"hills.r16", "cliffs_color.png"});
    Listed("");
    RunActionRow();
    Listed("");
    ASSERT_EQ(FactsOf("cliffs_color.png"), "4 x 4, 8-bit");

    std::error_code ec;
    ASSERT_TRUE(std::filesystem::remove(m_Root / "Project" / "Assets" / "Terrain" / "cliffs_color.png", ec));
    Listed("c");
    EXPECT_EQ(FactsOf("cliffs_color.png"), "4 x 4, 8-bit");
}

// The search field names the list it searches, after each action row too.
TEST_F(TerrainHeightmapPicker, TheSearchFieldNamesTheListItSearches)
{
    Mount({"hills.r16", "cliffs_color.png"});
    EXPECT_EQ(m_Provider->GetPlaceholderText(), "Search heightmaps");

    Listed("");
    RunActionRow();
    EXPECT_EQ(m_Provider->GetPlaceholderText(), "Search all images");

    Listed("");
    RunActionRow();
    EXPECT_EQ(m_Provider->GetPlaceholderText(), "Search heightmaps");
}

// A long path keeps its end and starts with an ellipsis that the label can draw (U+2026 in UTF-8).
TEST_F(TerrainHeightmapPicker, ALongPathStartsWithAnEllipsis)
{
    Mount({"a_heightmap_whose_name_is_longer_than_the_path_line.r16"});

    Listed("");
    ASSERT_FALSE(m_Results.empty());
    const std::string& detail = m_Results.front().Detail;
    const size_t pathStart = detail.rfind(" - ");
    ASSERT_NE(pathStart, std::string::npos);
    EXPECT_EQ(detail.substr(pathStart + 3, 3), "\xE2\x80\xA6");
}

// A file the terrain cannot read, of an accepted type (an SVG texture) or not (a model), is refused
// with what the row takes. An image the picker holds back still drops.
TEST_F(TerrainHeightmapPicker, ARefusedDropSaysWhatTheRowTakes)
{
    Mount({"logo.svg", "rock.fbx", "hills.r16", "cliffs_color.png"});

    const UI::Interaction::DropFeedback svg = DropOf("logo.svg");
    EXPECT_FALSE(svg.Allowed);
    EXPECT_EQ(svg.Reason, kRefusal);
    const UI::Interaction::DropFeedback model = DropOf("rock.fbx");
    EXPECT_FALSE(model.Allowed);
    EXPECT_EQ(model.Reason, kRefusal);
    EXPECT_TRUE(DropOf("hills.r16").Allowed);
    EXPECT_TRUE(DropOf("cliffs_color.png").Allowed);
}

} // namespace
