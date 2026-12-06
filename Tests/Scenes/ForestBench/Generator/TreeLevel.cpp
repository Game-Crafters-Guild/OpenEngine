#include "TreeLevel.h"

#include "ForestRandom.h"

#include "Mathematics/Transcendental.h"

#include <array>
#include <numbers>
#include <vector>

namespace GameEngine::ForestBench
{
namespace
{

using Mathematics::Vector3;

// Random streams of one tree seed: the trunk and branch layout, and the leaf cards.
constexpr std::uint64_t kBranchStream = 0;
constexpr std::uint64_t kLeafStream = 1;

constexpr std::uint32_t kPrimaryBranchCount = 10;
constexpr std::uint32_t kSecondaryBranchesPerPrimary = 6;
constexpr std::uint32_t kCardsPerSecondaryBranch = 130;
constexpr float kSecondaryTipRadius = 0.015f;

// Branch orders, the index of the per-order tables below.
constexpr std::uint32_t kTrunk = 0;
constexpr std::uint32_t kPrimaryBranch = 1;
constexpr std::uint32_t kSecondaryBranch = 2;
constexpr std::uint32_t kBranchOrderCount = 3;

// Per level, per branch order: quads round a tube (fewer than 3 drops the tube) and quads along it.
constexpr std::array<std::array<std::uint32_t, kBranchOrderCount>, kTreeLevelCount> kSidesPerLevel = {
    {{12, 8, 5}, {8, 5, 3}, {6, 3, 0}, {4, 0, 0}}};
constexpr std::array<std::array<std::uint32_t, kBranchOrderCount>, kTreeLevelCount> kRingsPerLevel = {
    {{16, 6, 3}, {8, 3, 2}, {4, 2, 1}, {2, 1, 1}}};
constexpr std::uint32_t kMinimumTubeSides = 3;

// Per level: the share of leaf cards kept, and the scale of each kept card.
constexpr std::array<float, kTreeLevelCount> kCardKeepShare = {1.0f, 0.5f, 0.25f, 0.10f};
constexpr std::array<float, kTreeLevelCount> kCardScale = {1.0f, 1.4f, 2.0f, 3.0f};

struct Branch
{
    Vector3 Start;
    Vector3 End;
    float StartRadius = 0.0f;
    float EndRadius = 0.0f;
    std::uint32_t Order = 0;
};

// The trunk, the primary branches and the secondary branches of a tree; the leaf cards grow along the
// secondary branches. Draws come from one stream in a fixed order, so every level gets the same layout.
// The draw ranges are the shape of the tree: lengths and radii in meters, angles in radians.
std::vector<Branch> BuildBranches(std::uint64_t seed)
{
    constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
    ForestRandom random(seed, kBranchStream);
    const float height = random.Range(13.0f, 18.0f);
    const float trunkRadius = random.Range(0.28f, 0.40f);
    std::vector<Branch> branches;
    branches.push_back({Vector3(0.0f, 0.0f, 0.0f), Vector3(0.0f, height, 0.0f), trunkRadius, trunkRadius * 0.25f, kTrunk});
    for (std::uint32_t primary = 0; primary < kPrimaryBranchCount; ++primary)
    {
        const float heightShare = random.Range(0.35f, 0.92f);
        const float turn = static_cast<float>(primary) / static_cast<float>(kPrimaryBranchCount);
        const float angle = kTwoPi * turn + random.Range(-0.3f, 0.3f);
        const float length = (1.0f - heightShare) * height * 0.55f + 1.5f;
        const float rise = random.Range(0.3f, 0.8f);
        const Vector3 direction = Vector3(Math::Cos(angle), rise, Math::Sin(angle)).Normalize();
        const Vector3 start(0.0f, height * heightShare, 0.0f);
        const Vector3 end = start + direction * length;
        const float radius = trunkRadius * (1.0f - heightShare) * 0.6f + 0.04f;
        branches.push_back({start, end, radius, radius * 0.3f, kPrimaryBranch});
        for (std::uint32_t secondary = 0; secondary < kSecondaryBranchesPerPrimary; ++secondary)
        {
            const float along = random.Range(0.25f, 0.95f);
            const float bendX = random.Range(-0.8f, 0.8f);
            const float bendY = random.Range(-0.2f, 0.6f);
            const float bendZ = random.Range(-0.8f, 0.8f);
            const float lengthShare = random.Range(0.25f, 0.45f);
            const Vector3 twigStart = start + (end - start) * along;
            const Vector3 twigDirection = (direction + Vector3(bendX, bendY, bendZ)).Normalize();
            const Vector3 twigEnd = twigStart + twigDirection * (length * lengthShare);
            branches.push_back({twigStart, twigEnd, radius * 0.35f, kSecondaryTipRadius, kSecondaryBranch});
        }
    }
    return branches;
}

void AddBark(BenchMesh& bark, const std::vector<Branch>& branches, std::uint32_t level)
{
    for (const Branch& branch : branches)
    {
        const std::uint32_t sides = kSidesPerLevel[level][branch.Order];
        if (sides < kMinimumTubeSides)
            continue;
        bark.AddTube(branch.Start, branch.End, branch.StartRadius, branch.EndRadius, sides,
                     kRingsPerLevel[level][branch.Order]);
    }
}

// Every card takes the same draws at every level, so a coarser level keeps a subset of the cards of
// level 0, each at its place and facing, larger.
void AddLeaves(BenchMesh& leaves, std::uint64_t seed, const std::vector<Branch>& branches, std::uint32_t level)
{
    ForestRandom random(seed, kLeafStream);
    for (const Branch& branch : branches)
    {
        if (branch.Order != kSecondaryBranch)
            continue;
        for (std::uint32_t card = 0; card < kCardsPerSecondaryBranch; ++card)
        {
            const bool keep = random.Next() < kCardKeepShare[level];
            const float along = random.Range(0.2f, 1.0f);
            const float offsetX = random.Range(-0.9f, 0.9f);
            const float offsetY = random.Range(-0.9f, 0.9f);
            const float offsetZ = random.Range(-0.9f, 0.9f);
            const float size = random.Range(0.45f, 0.65f) * kCardScale[level];
            const float facingX = random.Range(-1.0f, 1.0f);
            const float facingY = random.Range(-0.3f, 1.0f);
            const float facingZ = random.Range(-1.0f, 1.0f);
            if (!keep)
                continue;
            const Vector3 center = branch.Start + (branch.End - branch.Start) * along + Vector3(offsetX, offsetY, offsetZ);
            leaves.AddCard(center, Vector3(facingX, facingY, facingZ).Normalize(), size);
        }
    }
}

} // namespace

TreeLevel BuildTreeLevel(std::uint64_t seed, std::uint32_t level)
{
    const std::vector<Branch> branches = BuildBranches(seed);
    TreeLevel tree;
    AddBark(tree.Bark, branches, level);
    AddLeaves(tree.Leaves, seed, branches, level);
    return tree;
}

} // namespace GameEngine::ForestBench
