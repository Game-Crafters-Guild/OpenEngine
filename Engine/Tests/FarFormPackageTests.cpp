// The far forms of a build (designs/rendering/far-representation.md, 3f): the cook step packs each baked far form and
// the list of built combinations, a far form that failed to bake fails the build, a far form with no match is listed
// and not packed, and a packaged game checks the far forms that its placements admit and takes its ranks from the list.

#include "Assets/AssetRegistry.h"
#include "Assets/FarRepresentationCache.h"
#include "Engine/Build/FarFormExport.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "../Source/Engine/Rendering/FarRepresentation/PackagedFarForms.h"
#include "EngineLogCapture.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using Engine::Renderer::FarCombinationRank;
using Engine::Renderer::FarPlacementResult;
using Engine::Renderer::FarPlacementState;
using Engine::Renderer::PackagedFarForms;
namespace fs = std::filesystem;

namespace
{

const GUID kTree = GUID::Derive(GUID{}, "far-package-test/tree");
const GUID kBark = GUID::Derive(GUID{}, "far-package-test/bark");
const GUID kLeaves = GUID::Derive(GUID{}, "far-package-test/leaves");
const GUID kAutumn = GUID::Derive(GUID{}, "far-package-test/autumn");
const GUID kWinter = GUID::Derive(GUID{}, "far-package-test/winter");
const GUID kSpring = GUID::Derive(GUID{}, "far-package-test/spring");

FarCombination Leaves(const GUID& leaves)
{
    return FarCombination{{kBark, leaves}};
}

// The key that WriteBakedFile stores for `combination`.
FarFormKey BakedKey(const FarCombination& combination)
{
    return {ComputeFarIdentityHash(kTree, combination), 1u, 2u, 3u};
}

// A baked file of the tree drawn with `combination` at `path`, whose match record is `match`; an empty record matches.
fs::path WriteBakedFile(const fs::path& path, const FarCombination& combination, const FarMatchRecord& match = {})
{
    FarFormFile file;
    file.Model = kTree;
    file.Combination = combination;
    file.Layout.FrameCount = 2;
    file.Layout.FrameSize = 8;
    file.Layout.MipCount = FarFormMipCount(file.Layout.FrameSize);
    file.Layout.SphereCenter = Mathematics::Vector3(0.0f, 1.0f, 0.0f);
    file.Layout.SphereRadius = 2.0f;
    file.Key = BakedKey(combination);
    file.Match = match;
    for (uint32 level = 0; level < file.Layout.MipCount; ++level)
    {
        const uint32 side = file.Layout.FrameCount * (file.Layout.FrameSize >> level);
        const std::size_t bytes = static_cast<std::size_t>(side / 4u) * (side / 4u) * 16u;
        file.Maps.Map0.emplace_back(bytes, static_cast<uint8>(level + 1));
        file.Maps.Map1.emplace_back(bytes, static_cast<uint8>(level + 7));
        file.Maps.Map2.emplace_back(bytes, static_cast<uint8>(level + 13));
        file.Maps.Map3.emplace_back(bytes / 2u, static_cast<uint8>(level + 19));
    }
    EXPECT_TRUE(WriteFarFormFile(path, file));
    return path;
}

// A record whose every size fails both gates by far: it matches at no size under any preset.
FarMatchRecord NoMatchRecord()
{
    FarMatchRecord record;
    record.SwitchSizePx = 97.7f;
    record.StepsPerOctave = 4u;
    record.FloorPx = 24.0f;
    record.Sizes.push_back({97.7f, 0.1f, 1u, 0.1f, 1u, -0.9f, 1u, 0u});
    record.Sizes.push_back({24.0f, 0.1f, 2u, 0.1f, 2u, -0.9f, 2u, 0u});
    return record;
}

FarFormBuildInput Baked(const FarCombination& combination, const fs::path& file, uint32 placements)
{
    return FarFormBuildInput{kTree, combination, placements, "tree.glb with bark and leaves", file, {}};
}

// An admitted placement result of the tree drawn with `combination`.
std::pair<ECS::EntityHandle, FarPlacementResult> Admitted(const FarCombination& combination)
{
    FarPlacementResult result;
    result.Model = kTree;
    result.Placement.State = FarPlacementState::Formed;
    result.Placement.Combination = combination;
    result.Identity = ComputeFarIdentityHash(kTree, combination);
    result.Admitted = true;
    return {ECS::EntityHandle{}, result};
}

std::ptrdiff_t LinesWith(const std::vector<std::string>& lines, const std::string& text)
{
    Logger::Log::Flush();
    return std::count_if(lines.begin(), lines.end(),
                         [&text](const std::string& line) { return line.find(text) != std::string::npos; });
}

// The packaged game's far forms, once its read job ended. The wait is a time, not a count of yields: a loaded machine
// can take many yields before the job runs.
void WaitForTheList(const PackagedFarForms& packaged)
{
    constexpr std::chrono::seconds kListWait{30};
    const std::chrono::steady_clock::time_point endsBy = std::chrono::steady_clock::now() + kListWait;
    while (!packaged.HasList() && std::chrono::steady_clock::now() < endsBy)
        std::this_thread::yield();
}

// The list at `assetRoot`, read; empty when it does not read.
Vector<FarFormBuildEntry> ReadList(const fs::path& assetRoot)
{
    Vector<FarFormBuildEntry> entries;
    EXPECT_EQ(ReadFarFormBuildList(FarFormBuildListFile(assetRoot), entries), FarFormBuildListStatus::Read);
    return entries;
}

// A packaged game with the list of one packed far form, `combination`, whose stored key is `key`.
void WriteListOfOne(const fs::path& assetRoot, const FarCombination& combination, const FarFormKey& key)
{
    ASSERT_TRUE(WriteFarFormBuildList(FarFormBuildListFile(assetRoot),
                                      std::vector<FarFormBuildEntry>{{kTree, combination, key, 1u, FarFormBuildState::Packed}}));
}

// The log lines of a packaged game that checks the placements `results` against the package at `assetRoot` on two
// frames, so a line that the game logs once per far form shows once.
std::vector<std::string> CheckPackage(const fs::path& assetRoot,
                                      const std::vector<std::pair<ECS::EntityHandle, FarPlacementResult>>& results)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    {
        PackagedFarForms packaged(assetRoot, registry, pool);
        WaitForTheList(packaged);
        packaged.Check(results);
        packaged.Check(results);
    }
    Logger::Log::Flush();
    return lines;
}

} // namespace

// The cook step copies a baked far form beside the asset manifest, where a Player reads it with no key, and lists it
// with its placements.
TEST(FarFormPackage, TheBuildPacksABakedImpostorThatThePlayerReadsBack)
{
    const TestUtils::ScopedTempDir cache{TestUtils::MakeUniqueTempDirectory("far-package-cache")};
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const FarCombination combination = Leaves(kLeaves);
    const std::vector<FarFormBuildInput> farForms{Baked(combination, WriteBakedFile(cache.Path() / "baked.gefar", combination), 3u)};

    const FarFormExportResult result = ExportFarForms(content.Path(), farForms, nullptr);
    ASSERT_TRUE(result.Errors.empty()) << result.Errors.front();
    EXPECT_EQ(result.Packed, 1u);

    const fs::path assetRoot = content.Path() / "Assets";
    FarFormFile read;
    EXPECT_EQ(ReadFarFormFile(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, combination)), kTree,
                              combination, nullptr, read),
              FarFormStatus::Hit);
    const Vector<FarFormBuildEntry> list = ReadList(assetRoot);
    ASSERT_EQ(list.size(), 1u);
    EXPECT_EQ(list[0], (FarFormBuildEntry{kTree, combination, BakedKey(combination), 3u, FarFormBuildState::Packed}));
}

// A far form whose bake failed fails the build with an error that names it and the cause, and is not listed.
TEST(FarFormPackage, AFailedBakeFailsTheBuildWithItsName)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    FarFormBuildInput failed = Baked(Leaves(kLeaves), {}, 1u);
    failed.Failure = "Material Leaves.material names a texture in its baseColor slot that is missing.";

    const FarFormExportResult result = ExportFarForms(content.Path(), std::vector<FarFormBuildInput>{failed}, nullptr);
    ASSERT_EQ(result.Errors.size(), 1u);
    EXPECT_NE(result.Errors[0].find("The impostor of tree.glb with bark and leaves failed to bake: Material "
                                    "Leaves.material names a texture in its baseColor slot that is missing. Fix the "
                                    "cause, or set Impostor off on the model's LOD tab."),
              std::string::npos)
        << result.Errors[0];
    EXPECT_EQ(result.Packed, 0u);
}

// A far form that matches its mesh at no size under any preset never draws: the list holds it as "no match", and its
// file is not packed.
TEST(FarFormPackage, AnImpostorWithNoMatchIsListedAndNotPacked)
{
    const TestUtils::ScopedTempDir cache{TestUtils::MakeUniqueTempDirectory("far-package-cache")};
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const FarCombination combination = Leaves(kLeaves);
    const std::vector<FarFormBuildInput> farForms{
        Baked(combination, WriteBakedFile(cache.Path() / "baked.gefar", combination, NoMatchRecord()), 2u)};

    const FarFormExportResult result = ExportFarForms(content.Path(), farForms, nullptr);
    ASSERT_TRUE(result.Errors.empty()) << result.Errors.front();
    EXPECT_EQ(result.NoMatch, 1u);
    EXPECT_EQ(result.Packed, 0u);
    const fs::path assetRoot = content.Path() / "Assets";
    EXPECT_FALSE(fs::exists(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, combination))));
    const Vector<FarFormBuildEntry> list = ReadList(assetRoot);
    ASSERT_EQ(list.size(), 1u);
    EXPECT_EQ(list[0].State, FarFormBuildState::NoMatch);
}

// A far form that no placement of the built content can see below its switch size has no file: the list holds it as
// "never seen far" and nothing is packed. The build warns with its name and the fix, and a packaged game logs it once.
TEST(FarFormPackage, AnImpostorThatNoPlacementSeesFarIsNamedByTheBuildAndByThePlayer)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const FarCombination combination = Leaves(kLeaves);
    FarFormBuildInput notFar = Baked(combination, {}, 2u);
    notFar.NotFar = true;

    const FarFormExportResult result = ExportFarForms(content.Path(), std::vector<FarFormBuildInput>{notFar}, nullptr);
    ASSERT_TRUE(result.Errors.empty()) << result.Errors.front();
    EXPECT_EQ(result.NotFar, 1u);
    EXPECT_EQ(result.Packed, 0u);
    ASSERT_EQ(result.Warnings.size(), 1u);
    EXPECT_NE(result.Warnings[0].find("The impostor of tree.glb with bark and leaves is not baked: no placement of it in "
                                      "the built scenes can be seen below its switch size"),
              std::string::npos)
        << result.Warnings[0];
    EXPECT_NE(result.Warnings[0].find("ship the model's prefab by an Always rule"), std::string::npos)
        << result.Warnings[0];
    const fs::path assetRoot = content.Path() / "Assets";
    const Vector<FarFormBuildEntry> list = ReadList(assetRoot);
    ASSERT_EQ(list.size(), 1u);
    EXPECT_EQ(list[0].State, FarFormBuildState::NotFar);

    const std::vector<std::string> lines = CheckPackage(assetRoot, {Admitted(combination), Admitted(combination)});
    EXPECT_EQ(LinesWith(lines, "is not in the build, because no placement of it in the built scenes can be seen below "
                               "its switch size, so its placements draw their mesh levels"),
              1);
    EXPECT_EQ(LinesWith(lines, "Impostors: 1 in use: 0 read, 0 with no match, 1 never seen far, 0 missing"), 1);
}

// A packaged game counts each far form that its placements admit once: a packed file that reads, a far form with no
// match, a packed file that is missing, and a combination that the list does not hold. Each missing one logs one
// warning with its fix, and a second check of the same results logs nothing.
TEST(FarFormPackage, APlayerChecksTheAdmittedImpostorsAndWarnsOnceForEachMissingOne)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const fs::path assetRoot = content.Path() / "Assets";
    const FarCombination packed = Leaves(kLeaves);
    const FarCombination noMatch = Leaves(kAutumn);
    const FarCombination lost = Leaves(kWinter);
    const FarCombination unbuilt = Leaves(kSpring);
    WriteBakedFile(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, packed)), packed);
    ASSERT_TRUE(WriteFarFormBuildList(FarFormBuildListFile(assetRoot),
                                      std::vector<FarFormBuildEntry>{{kTree, packed, BakedKey(packed), 4u, FarFormBuildState::Packed},
                                                                     {kTree, noMatch, BakedKey(noMatch), 2u, FarFormBuildState::NoMatch},
                                                                     {kTree, lost, BakedKey(lost), 1u, FarFormBuildState::Packed}}));
    std::vector<std::pair<ECS::EntityHandle, FarPlacementResult>> results{Admitted(packed), Admitted(packed),
                                                                          Admitted(noMatch), Admitted(lost),
                                                                          Admitted(unbuilt)};
    results.push_back(Admitted(Leaves(kBark)));
    results.back().second.Admitted = false;

    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines);
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    PackagedFarForms packaged(assetRoot, registry, pool);
    WaitForTheList(packaged);
    ASSERT_TRUE(packaged.HasList());
    packaged.Check(results);

    EXPECT_EQ(LinesWith(lines, "does not read (it is missing), so its placements draw their mesh levels. Rebuild the "
                               "content."),
              1);
    EXPECT_EQ(LinesWith(lines, "is not in the built content, so its placements draw their mesh levels. Place this "
                               "combination in a scene that the build ships, or keep the part's material."),
              1);
    EXPECT_EQ(LinesWith(lines, "Impostors: 4 in use: 1 read, 1 with no match, 0 never seen far, 2 missing"), 1);

    packaged.Check(results);
    EXPECT_EQ(LinesWith(lines, "Rebuild the content."), 1) << "a far form warns once";
    EXPECT_EQ(LinesWith(lines, "Impostors: 4 in use"), 1) << "the counts did not change";
}

// A packaged game ranks its placements by the placements that the build counted in the built platform's scenes.
TEST(FarFormPackage, APlayerTakesItsRanksFromTheBuiltList)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const fs::path assetRoot = content.Path() / "Assets";
    ASSERT_TRUE(WriteFarFormBuildList(FarFormBuildListFile(assetRoot),
                                      std::vector<FarFormBuildEntry>{{kTree, Leaves(kLeaves), {}, 7u, FarFormBuildState::Packed},
                                                                     {kTree, Leaves(kAutumn), {}, 2u, FarFormBuildState::NoMatch}}));
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    PackagedFarForms packaged(assetRoot, registry, pool);
    WaitForTheList(packaged);

    Vector<FarCombinationRank> ranks = packaged.BuildRanks();
    std::sort(ranks.begin(), ranks.end(),
              [](const FarCombinationRank& a, const FarCombinationRank& b) { return a.BuildPlacements > b.BuildPlacements; });
    ASSERT_EQ(ranks.size(), 2u);
    EXPECT_EQ(ranks[0].Identity, ComputeFarIdentityHash(kTree, Leaves(kLeaves)));
    EXPECT_EQ(ranks[0].BuildPlacements, 7u);
    EXPECT_EQ(ranks[1].BuildPlacements, 2u);
}

// The build admits at most kMaxFarFormsPerModel combinations of a model, ranked by their placements in the built
// platform's scenes, and keeps each one's count for the list; another model's combinations do not take its slots.
TEST(FarFormPackage, TheBuildAdmitsTheCombinationsWithTheMostPlacementsInTheBuiltScenes)
{
    const GUID rock = GUID::Derive(GUID{}, "far-package-test/rock");
    Vector<Engine::Renderer::FarCombinationCount> counts;
    for (uint32 index = 0; index <= Engine::Renderer::kMaxFarFormsPerModel; ++index)
        counts.push_back({kTree, Leaves(GUID::Derive(GUID{}, std::format("far-package-test/leaves{}", index))), index + 1u});
    counts.push_back({rock, FarCombination{{kBark}}, 1u});

    const Vector<Engine::Renderer::FarCombinationCount> admitted = Engine::Renderer::AdmitBuiltFarCombinations(counts);
    ASSERT_EQ(admitted.size(), Engine::Renderer::kMaxFarFormsPerModel + 1u);
    EXPECT_TRUE(std::none_of(admitted.begin(), admitted.end(), [](const Engine::Renderer::FarCombinationCount& count)
                             { return count.Model == kTree && count.Placements == 1u; }))
        << "the tree's combination with the fewest placements is past the bound";
    EXPECT_TRUE(std::any_of(admitted.begin(), admitted.end(), [&rock](const Engine::Renderer::FarCombinationCount& count)
                            { return count.Model == rock && count.Placements == 1u; }));
}

// A packed file that is shorter than its layout says is damaged: the far form counts as missing and warns once.
TEST(FarFormPackage, APackedFileShorterThanItsLayoutIsDamaged)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const fs::path assetRoot = content.Path() / "Assets";
    const FarCombination combination = Leaves(kLeaves);
    const fs::path file = WriteBakedFile(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, combination)),
                                         combination);
    fs::resize_file(file, fs::file_size(file) - 1u);
    WriteListOfOne(assetRoot, combination, BakedKey(combination));

    const std::vector<std::string> lines = CheckPackage(assetRoot, {Admitted(combination)});
    EXPECT_EQ(LinesWith(lines, "does not read (it is damaged), so its placements draw their mesh levels. Rebuild the "
                               "content."),
              1);
    EXPECT_EQ(LinesWith(lines, "Impostors: 1 in use: 0 read, 0 with no match, 0 never seen far, 1 missing"), 1);
}

// A packed file whose key is not the key that the list holds comes from another build: the far form counts as
// missing and warns once.
TEST(FarFormPackage, APackedFileWithAnotherKeyThanTheListIsRefused)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const fs::path assetRoot = content.Path() / "Assets";
    const FarCombination combination = Leaves(kLeaves);
    WriteBakedFile(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, combination)), combination);
    FarFormKey otherBuild = BakedKey(combination);
    ++otherBuild.Source;
    WriteListOfOne(assetRoot, combination, otherBuild);

    const std::vector<std::string> lines = CheckPackage(assetRoot, {Admitted(combination)});
    EXPECT_EQ(LinesWith(lines, "does not read (its key differs), so its placements draw their mesh levels. Rebuild "
                               "the content."),
              1);
}

// A list of built combinations of another format version does not read: the game warns once that every placement
// draws its mesh levels, and checks nothing.
TEST(FarFormPackage, AListOfAnotherVersionWarnsThatItDoesNotRead)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const fs::path assetRoot = content.Path() / "Assets";
    const FarCombination combination = Leaves(kLeaves);
    WriteBakedFile(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, combination)), combination);
    WriteListOfOne(assetRoot, combination, BakedKey(combination));
    // The format version follows the magic number.
    constexpr std::streamoff kVersionOffset = sizeof(uint32);
    const uint32 otherVersion = 1u;
    {
        std::fstream list(FarFormBuildListFile(assetRoot), std::ios::in | std::ios::out | std::ios::binary);
        list.seekp(kVersionOffset);
        list.write(reinterpret_cast<const char*>(&otherVersion), sizeof(otherVersion));
    }
    Vector<FarFormBuildEntry> entries;
    EXPECT_EQ(ReadFarFormBuildList(FarFormBuildListFile(assetRoot), entries), FarFormBuildListStatus::Damaged);

    const std::vector<std::string> lines = CheckPackage(assetRoot, {Admitted(combination)});
    EXPECT_EQ(LinesWith(lines, "Impostors: the list of built impostors does not read, so every placement draws its mesh "
                               "levels. Rebuild the content."),
              1);
    EXPECT_EQ(LinesWith(lines, "in use"), 0) << "with a list that does not read, nothing is checked";
}

// A list of built combinations that is cut inside its last entry does not read: the game warns once that every
// placement draws its mesh levels, and checks nothing.
TEST(FarFormPackage, ACutListWarnsThatItDoesNotRead)
{
    const TestUtils::ScopedTempDir content{TestUtils::MakeUniqueTempDirectory("far-package-content")};
    const fs::path assetRoot = content.Path() / "Assets";
    const FarCombination combination = Leaves(kLeaves);
    WriteBakedFile(PackagedFarFormFile(assetRoot, kTree, ComputeFarIdentityHash(kTree, combination)), combination);
    WriteListOfOne(assetRoot, combination, BakedKey(combination));
    const fs::path list = FarFormBuildListFile(assetRoot);
    fs::resize_file(list, fs::file_size(list) - 1u);
    Vector<FarFormBuildEntry> entries;
    EXPECT_EQ(ReadFarFormBuildList(list, entries), FarFormBuildListStatus::Damaged);

    const std::vector<std::string> lines = CheckPackage(assetRoot, {Admitted(combination)});
    EXPECT_EQ(LinesWith(lines, "Impostors: the list of built impostors does not read, so every placement draws its mesh "
                               "levels. Rebuild the content."),
              1);
    EXPECT_EQ(LinesWith(lines, "in use"), 0) << "with a list that does not read, nothing is checked";
}
