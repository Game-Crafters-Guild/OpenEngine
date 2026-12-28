// The far form table (designs/rendering/far-representation.md, 3i and 2f): a far form that an admitted placement names
// reads its file on a job and keeps only the atlas levels that its switch can show under the budget and the match
// preset; a far form that no world names leaves and releases its levels; a file that does not read keeps the far form
// out and states the fix.

#include "Assets/AssetRegistry.h"
#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/StatsSnapshot.h"
#include "../Source/Engine/Rendering/FarRepresentation/FarFormTable.h"
#include "EngineLogCapture.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using Engine::Renderer::FarFormTable;
using Engine::Renderer::FarFormUpload;
using Engine::Renderer::FarPlacementResult;
using Engine::Renderer::FarPlacementState;
namespace fs = std::filesystem;

namespace
{

const GUID kTree = GUID::Derive(GUID{}, "far-table-test/tree");
const FarCombination kBarkAndLeaves{{GUID::Derive(GUID{}, "far-table-test/bark"),
                                     GUID::Derive(GUID{}, "far-table-test/leaves")}};
const FarCombination kOtherLeaves{{GUID::Derive(GUID{}, "far-table-test/bark"),
                                   GUID::Derive(GUID{}, "far-table-test/autumn")}};

// The switch size of the High tier's budget that the test files record: at a budget of 1.0 the far form shows up to
// half of it, 45.5 px, so it needs 64-texel frames of the 128 it bakes.
constexpr float kAnchorPx = 91.0f;
constexpr uint32 kBakedFrameSize = 128u;
constexpr float kProjectBudget = 1.0f;
constexpr Engine::Renderer::FarMatchPreset kDefaultMatch = Engine::Renderer::FarMatchPreset::Default;
constexpr Engine::Renderer::FarMatchPreset kStrictMatch = Engine::Renderer::FarMatchPreset::Strict;
constexpr Engine::Renderer::FarMatchPreset kLooseMatch = Engine::Renderer::FarMatchPreset::Loose;

// Tolerant outline overlaps of one ladder size: each passes the gates of the named preset and of every looser one.
constexpr float kPassesStrict = 0.95f;
constexpr float kPassesDefault = 0.91f;
constexpr float kPassesLoose = 0.87f;
constexpr float kPassesNone = 0.5f;

// The record of a check from kAnchorPx: each pair is a ladder size, largest first, and its tolerant overlap. The
// brightness passes at every size. No pair gives the record of a ladder under the floor, which matches at the anchor.
FarMatchRecord LadderRecord(std::initializer_list<std::pair<float, float>> sizes)
{
    FarMatchRecord match;
    match.SwitchSizePx = kAnchorPx;
    for (const auto& [sizePx, overlap] : sizes)
    {
        FarMatchSizeRecord size;
        size.SizePx = sizePx;
        size.TolerantOverlap = overlap;
        match.Sizes.push_back(size);
    }
    return match;
}

// Default limits it to 64 px, Strict to 45 px and Loose to its anchor: at the project's budget each shows 45.5 px or
// less, so each fits the 64-texel levels; at a budget of 0.25, Loose shows 91 px and needs the 128-texel levels.
FarMatchRecord LimitedByEachPreset()
{
    return LadderRecord({{128.0f, kPassesNone},
                         {91.0f, kPassesLoose},
                         {64.0f, kPassesDefault},
                         {45.0f, kPassesStrict},
                         {32.0f, kPassesStrict}});
}

// A file of the tree drawn with `combination`, 2 x 2 frames of `frameSize` texels; each level's bytes hold its index.
fs::path WriteFile(const fs::path& path, const FarCombination& combination, uint32 frameSize = kBakedFrameSize,
                   const FarMatchRecord& match = LadderRecord({}))
{
    FarFormFile file;
    file.Model = kTree;
    file.Combination = combination;
    file.Layout.FrameCount = 2;
    file.Layout.FrameSize = frameSize;
    file.Layout.MipCount = FarFormMipCount(frameSize);
    file.Layout.SphereRadius = 2.0f;
    file.Key = {ComputeFarIdentityHash(kTree, combination), 1u, 2u, 3u};
    file.Match = match;
    for (uint32 level = 0; level < file.Layout.MipCount; ++level)
    {
        const uint32 side = file.Layout.FrameCount * (frameSize >> level);
        file.Maps.Map0.emplace_back(static_cast<std::size_t>(side) * side, static_cast<uint8>(level));
        file.Maps.Map1.emplace_back(static_cast<std::size_t>(side) * side, static_cast<uint8>(level + 100u));
        file.Maps.Map2.emplace_back(static_cast<std::size_t>(side) * side, static_cast<uint8>(level + 200u));
        file.Maps.Map3.emplace_back(static_cast<std::size_t>(side) * side / 2u, static_cast<uint8>(level + 50u));
    }
    EXPECT_TRUE(WriteFarFormFile(path, file));
    return path;
}

std::vector<std::pair<ECS::EntityHandle, FarPlacementResult>> Placement(const FarCombination& combination)
{
    FarPlacementResult result;
    result.Model = kTree;
    result.Placement.State = FarPlacementState::Formed;
    result.Placement.Combination = combination;
    result.Identity = ComputeFarIdentityHash(kTree, combination);
    result.Admitted = true;
    return {{ECS::EntityHandle{}, result}};
}

uint64 IdentityOf(const FarCombination& combination)
{
    return ComputeFarIdentityHash(kTree, combination);
}

// The GPU bytes that the memory statistics show for the resident far forms of every table alive.
uint64 ResidentMapBytes()
{
    uint64 bytes = 0;
    for (const Memory::StatsEntry& entry : Memory::SnapshotStats())
        if (entry.Name == Engine::Renderer::kFarFormMapsStatsName)
            bytes += entry.Bytes;
    return bytes;
}

// The start of the Log line in which the table refuses a far form.
constexpr std::string_view kRefusalLine = "Impostors: the impostor of";

// Updates `table` until `lines` hold `count` refusal lines, for at most five seconds.
void UpdateUntilRefusals(FarFormTable& table, const std::vector<std::string>& lines, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline)
    {
        table.Update(kProjectBudget, kDefaultMatch);
        Logger::Log::Flush();
        if (TestLog::CountLinesContaining(lines, kRefusalLine) >= count)
            return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// Keeps the one worker of `pool` busy until `release` is true. It returns when the worker holds.
void HoldWorker(JobSystem::WorkStealingThreadPool& pool, std::atomic<bool>& release)
{
    std::atomic<bool> holding = false;
    pool.Submit([&release, &holding]
                {
                    holding = true;
                    while (!release)
                        std::this_thread::yield();
                });
    while (!holding)
        std::this_thread::yield();
}

// The GPU bytes of the maps of `upload`.
uint64 UploadMapBytes(const FarFormUpload& upload)
{
    return Engine::Renderer::FarFormMapBytes(upload.Maps);
}

// The pool runs each read inline, inside Submit, so one Update starts a read and takes its result.
class FarFormTableTest : public ::testing::Test
{
  protected:
    FarFormTableTest() : m_Pool(0), m_Table(m_Registry, m_Pool)
    {
        m_Table.SetFileLocator([this](const GUID&, const FarCombination& combination) -> std::optional<fs::path>
                               { return combination == kBarkAndLeaves ? std::optional(m_File) : std::nullopt; });
    }

    // Names the tree in world 1, reads its file and makes it resident as a holder does.
    FarFormUpload MakeResident()
    {
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        Vector<FarFormUpload> uploads = m_Table.TakeUploads();
        EXPECT_EQ(uploads.size(), 1u);
        if (uploads.empty())
            return {};
        m_Table.MarkResident(uploads.front().Identity, UploadMapBytes(uploads.front()));
        return std::move(uploads.front());
    }

    const TestUtils::ScopedTempDir m_Dir{TestUtils::MakeUniqueTempDirectory("far-form-table")};
    fs::path m_File = WriteFile(m_Dir.Path() / "tree.gefar", kBarkAndLeaves);
    AssetRegistry m_Registry;
    JobSystem::WorkStealingThreadPool m_Pool;
    FarFormTable m_Table;
};

// The match edge that the rows of `identity` carry, in pixels of radius: the switch radius's match term, at half
// precision. None while the far form is not resident.
std::optional<float> MatchEdgePx(const FarFormTable& table, uint64 identity)
{
    const std::optional<Engine::Renderer::FarSwitchRadius> radius = table.SwitchRadiusPx(identity, kProjectBudget);
    return radius ? std::optional(radius->MatchRadiusPx) : std::nullopt;
}

} // namespace

TEST(FarFormUploadRuleTest, TheShownSizeIsTheSmallerOfTheMatchAndTheBudgetSize)
{
    FarMatchRecord match;
    match.SwitchSizePx = kAnchorPx;
    // An empty ladder matches at the anchor; the project's budget of 1.0 halves the size of the High tier's 0.25.
    EXPECT_FLOAT_EQ(Engine::Renderer::FarFormShownSizePx(match, 0.25f, Engine::Renderer::FarMatchPreset::Default),
                    kAnchorPx);
    EXPECT_FLOAT_EQ(Engine::Renderer::FarFormShownSizePx(match, kProjectBudget, Engine::Renderer::FarMatchPreset::Default),
                    kAnchorPx / 2.0f);
    // At a budget of 0 the density rule is off, so the far decision never shows the far form.
    EXPECT_EQ(Engine::Renderer::FarFormShownSizePx(match, 0.0f, Engine::Renderer::FarMatchPreset::Default), 0.0f);
    EXPECT_EQ(Engine::Renderer::FarFormUploadFrameSize(kBakedFrameSize, 45.5f), 64u);
    EXPECT_EQ(Engine::Renderer::FarFormUploadFrameSize(kBakedFrameSize, 91.0f), 128u);
    EXPECT_EQ(Engine::Renderer::FarFormUploadFrameSize(kBakedFrameSize, 300.0f), 128u);
    EXPECT_EQ(Engine::Renderer::FarFormUploadFrameSize(kBakedFrameSize, 3.0f), 32u);
    EXPECT_EQ(Engine::Renderer::FarFormUploadFrameSize(kBakedFrameSize, 0.0f), 0u);
    // Map 0 is one level finer than the other maps, and never finer than the bake.
    EXPECT_EQ(Engine::Renderer::FarFormMap0FrameSize(256u, 64u), 128u);
    EXPECT_EQ(Engine::Renderer::FarFormMap0FrameSize(128u, 128u), 128u);
    EXPECT_EQ(Engine::Renderer::FarFormMap0FrameSize(128u, 32u), 64u);
}

TEST_F(FarFormTableTest, ANamedFarFormIsResidentWithExactlyTheLevelsItsSwitchCanShow)
{
    const FarFormUpload upload = MakeResident();

    EXPECT_EQ(upload.Identity, IdentityOf(kBarkAndLeaves));
    EXPECT_EQ(upload.Layout.FrameSize, 64u);
    EXPECT_EQ(upload.Layout.MipCount, FarFormMipCount(64u));
    ASSERT_EQ(upload.Maps.Map1.size(), FarFormMipCount(64u));
    // The top level of maps 1 to 3 is the second level of the bake, and every finer level stays in the file.
    EXPECT_EQ(upload.Maps.Map1.front().size(), (2u * 64u) * (2u * 64u));
    EXPECT_EQ(upload.Maps.Map1.front().front(), 101u);
    EXPECT_EQ(upload.Maps.Map1.back().front(), 100u + FarFormMipCount(kBakedFrameSize) - 1u);

    EXPECT_EQ(ResidentMapBytes(), UploadMapBytes(upload));
    EXPECT_TRUE(m_Table.TakeReleases().empty());
    m_Table.Update(kProjectBudget, kDefaultMatch);
    EXPECT_TRUE(m_Table.TakeUploads().empty()) << "a resident far form read its file again";
}

// A drawn far pixel reads map 0 two levels finer than its footprint, so the upload keeps map 0 one level finer than maps
// 1 to 3, at most the baked level. At the project's budget map 0 keeps the 128-texel level of the bake and maps 1 to 3
// start at its 64-texel level; at the High tier's budget every map keeps the baked levels.
TEST_F(FarFormTableTest, MapZeroKeepsOneLevelFinerThanTheOtherMapsUpToTheBakedLevel)
{
    const FarFormUpload upload = MakeResident();
    ASSERT_EQ(upload.Maps.Map0.size(), FarFormMipCount(kBakedFrameSize));
    EXPECT_EQ(upload.Maps.Map0.front().size(), (2u * kBakedFrameSize) * (2u * kBakedFrameSize));
    EXPECT_EQ(upload.Maps.Map0.front().front(), 0u);
    for (const Vector<Vector<uint8>>* map : {&upload.Maps.Map1, &upload.Maps.Map2, &upload.Maps.Map3})
        ASSERT_EQ(map->size(), FarFormMipCount(64u));
    EXPECT_EQ(upload.Maps.Map2.front().front(), 201u);
    EXPECT_EQ(upload.Maps.Map3.front().front(), 51u);

    m_Table.Update(0.25f, kDefaultMatch);
    const Vector<FarFormUpload> high = m_Table.TakeUploads();
    ASSERT_EQ(high.size(), 1u) << "the High tier's budget kept the levels of the project's budget";
    const FarFormMaps& maps = high.front().Maps;
    for (const Vector<Vector<uint8>>* map : {&maps.Map0, &maps.Map1, &maps.Map2, &maps.Map3})
        ASSERT_EQ(map->size(), FarFormMipCount(kBakedFrameSize));
    EXPECT_EQ(maps.Map0.front().front(), 0u);
    EXPECT_EQ(maps.Map1.front().front(), 100u);
}

TEST_F(FarFormTableTest, AFarFormThatNoWorldNamesLeavesAndReleasesItsLevels)
{
    MakeResident();

    m_Table.SetNamedFarForms(1u, {});

    EXPECT_EQ(ResidentMapBytes(), 0u);
    EXPECT_EQ(m_Table.TakeReleases(), Vector<uint64>{IdentityOf(kBarkAndLeaves)});
}

TEST_F(FarFormTableTest, AnEntryThatTwoWorldsNameStaysUntilBothLeave)
{
    const FarFormUpload upload = MakeResident();
    m_Table.SetNamedFarForms(2u, Placement(kBarkAndLeaves));

    m_Table.ForgetWorld(1u);
    EXPECT_EQ(ResidentMapBytes(), UploadMapBytes(upload));
    EXPECT_TRUE(m_Table.TakeReleases().empty());

    m_Table.ForgetWorld(2u);
    EXPECT_EQ(ResidentMapBytes(), 0u);
    EXPECT_EQ(m_Table.TakeReleases(), Vector<uint64>{IdentityOf(kBarkAndLeaves)});
}

TEST_F(FarFormTableTest, AFileThatDoesNotReadKeepsTheFarFormOutAndLogsTheFix)
{
    // The file of another combination stands where the locator points.
    m_File = WriteFile(m_Dir.Path() / "other.gefar", kOtherLeaves);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        Logger::Log::Flush();
    }

    EXPECT_TRUE(m_Table.TakeUploads().empty());
    EXPECT_TRUE(m_Table.TakeReleases().empty());
    EXPECT_EQ(ResidentMapBytes(), 0u);
    const std::string name = DescribeFarForm(m_Registry, kTree, kBarkAndLeaves);
    EXPECT_TRUE(std::any_of(lines.begin(), lines.end(), [&name](const std::string& line)
                            { return line.find("Impostors: the impostor of " + name + " is not used") !=
                                         std::string::npos &&
                                     line.find("other materials") != std::string::npos &&
                                     line.find("Bake the impostor again") != std::string::npos; }))
        << "no Log line names the model, the cause and the fix";
}

// A file of the former format holds no part points for the far rows' check: it is refused, and the Log says to bake
// again.
TEST_F(FarFormTableTest, AFileOfTheFormerFormatIsRefusedAndTheLogSaysToBakeAgain)
{
    m_File = WriteFile(m_File, kBarkAndLeaves);
    std::string bytes;
    {
        std::ifstream in(m_File, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const uint32 formerVersion = 2u;
    std::memcpy(bytes.data() + sizeof(uint32), &formerVersion, sizeof(formerVersion));
    std::ofstream(m_File, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        Logger::Log::Flush();
    }

    EXPECT_TRUE(m_Table.TakeUploads().empty());
    EXPECT_TRUE(std::any_of(lines.begin(), lines.end(), [](const std::string& line)
                            { return line.find("another format") != std::string::npos &&
                                     line.find("Bake the impostor again") != std::string::npos; }))
        << "no Log line names the former format and the fix";
}

// The bake names a file by its content key, so the file that it writes again can stand at the path that was refused.
TEST_F(FarFormTableTest, ARefusedFarFormReadsAgainWhenItsFileChangesAtTheSamePath)
{
    WriteFile(m_File, kOtherLeaves);
    {
        std::vector<std::string> lines;
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        Logger::Log::Flush();
    }
    ASSERT_TRUE(m_Table.TakeUploads().empty());

    WriteFile(m_File, kBarkAndLeaves);
    m_Table.FilesChanged();
    m_Table.Update(kProjectBudget, kDefaultMatch);

    EXPECT_EQ(m_Table.TakeUploads().size(), 1u) << "the far form stayed refused after its file changed";
}

// Each state change of a bake calls FilesChanged: a refused far form whose file stays the same reads it once and
// logs one warning.
TEST_F(FarFormTableTest, ARefusedFarFormDoesNotReadItsUnchangedFileAgain)
{
    constexpr int kFilesChangedCalls = 5;
    WriteFile(m_File, kOtherLeaves);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        for (int call = 0; call < kFilesChangedCalls; ++call)
        {
            m_Table.FilesChanged();
            m_Table.Update(kProjectBudget, kDefaultMatch);
        }
        Logger::Log::Flush();
    }

    EXPECT_TRUE(m_Table.TakeUploads().empty());
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 1u)
        << "the refused far form read its unchanged file again";
}

// Only the write time of the refused file moves; its size and its identity stay. The far form reads it again.
TEST_F(FarFormTableTest, ARefusedFarFormReadsItsFileAgainWhenItsWriteTimeChanges)
{
    WriteFile(m_File, kOtherLeaves);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        fs::last_write_time(m_File, fs::last_write_time(m_File) + std::chrono::hours(1));
        m_Table.FilesChanged();
        m_Table.Update(kProjectBudget, kDefaultMatch);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 2u)
        << "the refused far form did not read its file after its write time changed";
}

// The refused file changes, but the host reports no change: no Update reads it, so a refused far form starts no job per
// frame.
TEST_F(FarFormTableTest, ARefusedFarFormReadsNothingUntilTheHostFilesChange)
{
    constexpr int kUpdates = 5;
    WriteFile(m_File, kOtherLeaves);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
        m_Table.Update(kProjectBudget, kDefaultMatch);
        fs::last_write_time(m_File, fs::last_write_time(m_File) + std::chrono::hours(1));
        for (int update = 0; update < kUpdates; ++update)
            m_Table.Update(kProjectBudget, kDefaultMatch);
        Logger::Log::Flush();
    }

    EXPECT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 1u) << "an Update without FilesChanged read the file";
}

TEST_F(FarFormTableTest, AFarFormThatTheSwitchCannotShowUploadsNothingUntilTheBudgetShowsIt)
{
    m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
    m_Table.Update(0.0f, kDefaultMatch);
    EXPECT_TRUE(m_Table.TakeUploads().empty());

    m_Table.Update(0.25f, kDefaultMatch);
    const Vector<FarFormUpload> uploads = m_Table.TakeUploads();
    ASSERT_EQ(uploads.size(), 1u);
    EXPECT_EQ(uploads.front().Layout.FrameSize, kBakedFrameSize);
}

// The budget grows while the holder makes the far material of the 64-texel levels: the resident far form reads its
// file again for the levels of the new budget.
TEST_F(FarFormTableTest, ABudgetChangeWhileTheFarMaterialWarmsReadsTheFileAgain)
{
    m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
    m_Table.Update(kProjectBudget, kDefaultMatch);
    const Vector<FarFormUpload> uploads = m_Table.TakeUploads();
    ASSERT_EQ(uploads.size(), 1u);
    m_Table.Update(0.25f, kDefaultMatch);
    m_Table.MarkResident(uploads.front().Identity, UploadMapBytes(uploads.front()));

    m_Table.Update(0.25f, kDefaultMatch);
    const Vector<FarFormUpload> larger = m_Table.TakeUploads();
    ASSERT_EQ(larger.size(), 1u) << "the levels of the budget before the warm-up stayed";
    EXPECT_EQ(larger.front().Layout.FrameSize, kBakedFrameSize);
}

// The resident levels fit every preset, so a change of preset gives the rows a new match term at once, from the record
// that the table holds: the file is gone, and no read, upload, release or Log line follows.
TEST_F(FarFormTableTest, AChangeOfThePresetWritesTheRowsAgainAndAsksForNoBake)
{
    WriteFile(m_File, kBarkAndLeaves, kBakedFrameSize, LimitedByEachPreset());
    const FarFormUpload upload = MakeResident();
    const uint64 identity = IdentityOf(kBarkAndLeaves);
    EXPECT_EQ(MatchEdgePx(m_Table, identity), std::optional(32.0f));
    fs::remove(m_File);

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines);
        const std::pair<Engine::Renderer::FarMatchPreset, float> presets[] = {
            {kStrictMatch, 22.5f}, {kLooseMatch, 45.5f}, {kDefaultMatch, 32.0f}};
        for (const auto& [preset, radiusPx] : presets)
        {
            m_Table.Update(kProjectBudget, preset);
            EXPECT_EQ(MatchEdgePx(m_Table, identity), std::optional(radiusPx))
                << "preset " << Engine::Renderer::ToString(preset);
            EXPECT_TRUE(m_Table.TakeUploads().empty()) << "preset " << Engine::Renderer::ToString(preset);
            EXPECT_TRUE(m_Table.TakeReleases().empty()) << "preset " << Engine::Renderer::ToString(preset);
        }
        Logger::Log::Flush();
    }
    EXPECT_EQ(ResidentMapBytes(), UploadMapBytes(upload));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 0u) << "a change of preset read the file";
}

// Under Strict the far form fails at its smallest size, so it shows at no size: its levels go, and Default reads its
// file again.
TEST_F(FarFormTableTest, APresetUnderWhichAFarFormMatchesAtNoSizeReleasesItsLevels)
{
    WriteFile(m_File, kBarkAndLeaves, kBakedFrameSize,
              LadderRecord({{91.0f, kPassesDefault}, {64.0f, kPassesDefault}, {45.0f, kPassesDefault}}));
    MakeResident();
    const uint64 identity = IdentityOf(kBarkAndLeaves);

    m_Table.Update(kProjectBudget, kStrictMatch);
    EXPECT_EQ(m_Table.TakeReleases(), Vector<uint64>{identity});
    EXPECT_EQ(ResidentMapBytes(), 0u);
    EXPECT_EQ(MatchEdgePx(m_Table, identity), std::nullopt);

    m_Table.Update(kProjectBudget, kDefaultMatch);
    const Vector<FarFormUpload> uploads = m_Table.TakeUploads();
    ASSERT_EQ(uploads.size(), 1u) << "the far form stayed out under the preset that it matches";
    EXPECT_EQ(uploads.front().Layout.FrameSize, 64u);
}

// Strict releases the far form, and Loose then reads its file again: the far form has no match term while its levels
// are read and uploaded, and gets the term of Loose when the holder marks it resident.
TEST_F(FarFormTableTest, AFarFormThatAPresetReleasedHasNoMatchTermUntilItIsResidentAgain)
{
    WriteFile(m_File, kBarkAndLeaves, kBakedFrameSize,
              LadderRecord({{91.0f, kPassesDefault}, {64.0f, kPassesDefault}, {45.0f, kPassesDefault}}));
    MakeResident();
    const uint64 identity = IdentityOf(kBarkAndLeaves);
    ASSERT_EQ(MatchEdgePx(m_Table, identity), std::optional(45.5f));

    m_Table.Update(kProjectBudget, kStrictMatch);
    ASSERT_EQ(m_Table.TakeReleases(), Vector<uint64>{identity});
    EXPECT_EQ(MatchEdgePx(m_Table, identity), std::nullopt) << "a released far form kept its match term";

    m_Table.Update(kProjectBudget, kLooseMatch);
    const Vector<FarFormUpload> uploads = m_Table.TakeUploads();
    ASSERT_EQ(uploads.size(), 1u);
    EXPECT_EQ(MatchEdgePx(m_Table, identity), std::nullopt) << "a far form that is not resident has a match term";
    m_Table.Update(kProjectBudget, kLooseMatch);
    EXPECT_EQ(MatchEdgePx(m_Table, identity), std::nullopt) << "a far form that is not resident has a match term";

    m_Table.MarkResident(identity, UploadMapBytes(uploads.front()));
    EXPECT_EQ(MatchEdgePx(m_Table, identity), std::optional(45.5f));
}

// The switch is the smaller of the budget edge and the match edge of the far terms that the rows carry. The density
// term of a 91 px anchor is 22.75 px: at a view budget of 1 it is the switch, at 0.16 it grows to 56.875 px and the
// match radius of 45.5 px is the switch. A view whose budget is off has no budget edge, so it never draws the quad.
TEST_F(FarFormTableTest, TheSwitchRadiusIsTheSmallerEdgeOfTheFarTerms)
{
    WriteFile(m_File, kBarkAndLeaves, kBakedFrameSize,
              LadderRecord({{91.0f, kPassesDefault}, {64.0f, kPassesDefault}, {45.0f, kPassesDefault}}));
    MakeResident();
    const uint64 identity = IdentityOf(kBarkAndLeaves);

    const std::optional<Engine::Renderer::FarSwitchRadius> budgetEdge = m_Table.SwitchRadiusPx(identity, 1.0f);
    ASSERT_TRUE(budgetEdge.has_value());
    EXPECT_EQ(budgetEdge->BudgetRadiusPx, 22.75f);
    EXPECT_EQ(budgetEdge->MatchRadiusPx, 45.5f);
    EXPECT_EQ(budgetEdge->RadiusPx, 22.75f);
    EXPECT_TRUE(budgetEdge->BudgetRules);

    const std::optional<Engine::Renderer::FarSwitchRadius> matchEdge = m_Table.SwitchRadiusPx(identity, 0.16f);
    ASSERT_TRUE(matchEdge.has_value());
    EXPECT_FLOAT_EQ(matchEdge->BudgetRadiusPx, 56.875f);
    EXPECT_EQ(matchEdge->RadiusPx, 45.5f);
    EXPECT_FALSE(matchEdge->BudgetRules);

    const std::optional<Engine::Renderer::FarSwitchRadius> budgetOff = m_Table.SwitchRadiusPx(identity, 0.0f);
    ASSERT_TRUE(budgetOff.has_value());
    EXPECT_EQ(budgetOff->RadiusPx, 0.0f);
    EXPECT_TRUE(budgetOff->BudgetRules);
}

// At a budget of 0.25, Loose shows the far form up to 91 px, which the 64-texel levels of Default cannot: the far form
// reads its file again for the 128-texel levels.
TEST_F(FarFormTableTest, ALooserPresetThatShowsLargerSizesReadsTheFileAgain)
{
    WriteFile(m_File, kBarkAndLeaves, kBakedFrameSize, LimitedByEachPreset());
    m_Table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
    m_Table.Update(0.25f, kDefaultMatch);
    Vector<FarFormUpload> uploads = m_Table.TakeUploads();
    ASSERT_EQ(uploads.size(), 1u);
    EXPECT_EQ(uploads.front().Layout.FrameSize, 64u);
    m_Table.MarkResident(uploads.front().Identity, UploadMapBytes(uploads.front()));

    m_Table.Update(0.25f, kLooseMatch);
    uploads = m_Table.TakeUploads();
    ASSERT_EQ(uploads.size(), 1u) << "the levels of the stricter preset stayed";
    EXPECT_EQ(uploads.front().Layout.FrameSize, kBakedFrameSize);
}

// The read starts at a budget of 0 and ends after the budget became 0.25, so its levels are of the old budget: the
// table reads the file again for the levels that the new budget shows.
TEST(FarFormTableBudgetTest, ABudgetChangeWhileTheFileIsReadReadsItAgain)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("far-form-table-budget")};
    const fs::path file = WriteFile(dir.Path() / "tree.gefar", kBarkAndLeaves);
    AssetRegistry registry;
    JobSystem::WorkStealingThreadPool pool(2);
    FarFormTable table(registry, pool);
    table.SetFileLocator([&file](const GUID&, const FarCombination&) { return std::optional(file); });

    // Both workers wait, so the read stays queued while the budget changes.
    std::atomic<bool> release = false;
    std::atomic<int> holding = 0;
    for (int worker = 0; worker < 2; ++worker)
        pool.Submit([&release, &holding]
                    {
                        ++holding;
                        while (!release)
                            std::this_thread::yield();
                    });
    while (holding < 2)
        std::this_thread::yield();
    table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
    table.Update(0.0f, kDefaultMatch);
    table.Update(0.25f, kDefaultMatch);
    release = true;

    Vector<FarFormUpload> uploads;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (uploads.empty() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        table.Update(0.25f, kDefaultMatch);
        uploads = table.TakeUploads();
    }
    ASSERT_EQ(uploads.size(), 1u) << "the levels of the budget that the read started with stayed";
    EXPECT_EQ(uploads.front().Layout.FrameSize, kBakedFrameSize);
}

// The write time of the refused file moves after the Update that locates it, and before its job runs. The far form
// reads the file again only when the job, not the table's thread, compares the facts.
TEST(FarFormTableJobTest, ARefusedFarFormComparesItsFileFactsOnTheReadJob)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("far-form-table-job")};
    const fs::path file = WriteFile(dir.Path() / "tree.gefar", kOtherLeaves);
    AssetRegistry registry;
    JobSystem::WorkStealingThreadPool pool(1);
    FarFormTable table(registry, pool);
    table.SetFileLocator([&file](const GUID&, const FarCombination&) { return std::optional(file); });
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
    UpdateUntilRefusals(table, lines, 1u);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 1u);

    // The worker waits, so the job of the next locate stays queued while the write time moves.
    std::atomic<bool> release = false;
    HoldWorker(pool, release);
    table.FilesChanged();
    table.Update(kProjectBudget, kDefaultMatch);
    fs::last_write_time(file, fs::last_write_time(file) + std::chrono::hours(1));
    release = true;
    UpdateUntilRefusals(table, lines, 2u);

    EXPECT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 2u)
        << "the table's thread compared the file facts when it located the far form";
}

// The bake writes the refused file again after the compare job read its facts, but before the table took the job's
// result. The far form reads the new file at a later Update.
TEST(FarFormTableJobTest, ARefusedFarFormReadsAFileChangeThatComesBeforeItsCompareEnds)
{
    const TestUtils::ScopedTempDir dir{TestUtils::MakeUniqueTempDirectory("far-form-table-job")};
    const fs::path file = WriteFile(dir.Path() / "tree.gefar", kOtherLeaves);
    AssetRegistry registry;
    JobSystem::WorkStealingThreadPool pool(1);
    FarFormTable table(registry, pool);
    table.SetFileLocator([&file](const GUID&, const FarCombination&) { return std::optional(file); });
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    table.SetNamedFarForms(1u, Placement(kBarkAndLeaves));
    UpdateUntilRefusals(table, lines, 1u);
    ASSERT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 1u);

    // The worker waits, so the Update that starts the compare job cannot take its result.
    std::atomic<bool> release = false;
    HoldWorker(pool, release);
    table.FilesChanged();
    table.Update(kProjectBudget, kDefaultMatch);
    release = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (pool.GetPendingTasksApprox() != 0u && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    fs::last_write_time(file, fs::last_write_time(file) + std::chrono::hours(1));
    table.FilesChanged();
    UpdateUntilRefusals(table, lines, 2u);

    EXPECT_EQ(TestLog::CountLinesContaining(lines, kRefusalLine), 2u)
        << "a FilesChanged that came while the compare job of the refused far form ran was lost";
}
