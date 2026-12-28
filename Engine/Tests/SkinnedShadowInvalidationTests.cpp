// SkinnedShadowInvalidationTests — a bone-palette content change must advance
// the world's shadow-caster content version.
//
// Every shadow family's retain/re-render decision keys on that scalar version:
// CascadeShadowCache (directional cascades and their glass-tint twins), the
// point/spot PointShadowAtlasPlanner, and the RT shadow mask. A character
// animating in place moves no instance data, so if the palette change does not
// reach the version, every cache input compares byte-identical and the caches
// serve a layer rasterized at an older pose — the mesh animates while its
// shadow holds still. Pinning the version at this seam closes the class for all
// three consumers at once rather than per-cache.

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Rendering/Core/GPUScene.h"

#include <gtest/gtest.h>

using GameEngine::Engine::Renderer::RenderServices;

namespace
{

constexpr GameEngine::uint64 kWorld = 1;
constexpr GameEngine::uint64 kOtherWorld = 2;

TEST(SkinnedShadowInvalidation, PaletteContentChangeAdvancesCasterVersion)
{
    RenderServices rs;
    const uint64_t before = rs.ReadShadowCasterContentVersion(kWorld);

    rs.NotifySkinPaletteContentChanged(kWorld);

    EXPECT_GT(rs.ReadShadowCasterContentVersion(kWorld), before)
        << "a re-posed skinned caster must invalidate the shadow caches";
    EXPECT_TRUE(rs.ReadShadowCasterChanges(kWorld).Unbounded)
        << "a pose change no extraction named can reach every cache";
}

TEST(SkinnedShadowInvalidation, EveryFrameThatChangesAPaletteAdvancesTheVersionOnce)
{
    RenderServices rs;

    // One advance per notifying frame: a cache that compared equal on any
    // animated frame would retain that frame's pose. Two animation systems
    // that notify in one frame share its advance.
    uint64_t previous = rs.ReadShadowCasterContentVersion(kWorld);
    for (int frame = 0; frame < 4; ++frame)
    {
        rs.NotifySkinPaletteContentChanged(kWorld);
        rs.NotifySkinPaletteContentChanged(kWorld);
        const uint64_t current = rs.ReadShadowCasterContentVersion(kWorld);
        EXPECT_EQ(current, previous + 1u) << "frame " << frame;
        previous = current;
    }
}

TEST(SkinnedShadowInvalidation, APoseChangeAfterAReadAdvancesWithoutAFrameClose)
{
    RenderServices rs;
    // A frame driver that never reaches BeginWorldDrawFrame: no close between frames.
    rs.NotifySkinPaletteContentChanged(kWorld);
    const uint64_t seen = rs.ReadShadowCasterContentVersion(kWorld);

    rs.NotifySkinPaletteContentChanged(kWorld);

    EXPECT_EQ(rs.ReadShadowCasterContentVersion(kWorld), seen + 1u)
        << "a pose change after a reader read the version must advance it, or the caches keep the old pose";
}

TEST(SkinnedShadowInvalidation, AReadBeforeTheExtractionNamesThePoseSeesItUnbounded)
{
    using GameEngine::Engine::Renderer::ShadowCasterChangeSphere;
    const ShadowCasterChangeSphere posed{{0.0f, 1.0f, 0.0f}, 1.5f};
    RenderServices rs;

    // Positive control: with no read between, the extraction names the pose.
    rs.NotifySkinPaletteContentChanged(kWorld);
    rs.AttributeSkinPoseChange(kWorld, std::span(&posed, 1u));
    EXPECT_FALSE(rs.ReadShadowCasterChanges(kWorld).Unbounded);

    // An early reader (a probe or a view stamp) reads before the extraction runs.
    rs.NotifySkinPaletteContentChanged(kWorld);
    const auto early = rs.ReadShadowCasterChanges(kWorld);
    EXPECT_TRUE(early.Unbounded) << "an unnamed pose change can reach every cache";
    rs.AttributeSkinPoseChange(kWorld, std::span(&posed, 1u));
    const auto later = rs.ReadShadowCasterChanges(kWorld);
    EXPECT_EQ(later.Version, early.Version);
    EXPECT_TRUE(later.Unbounded) << "the changes of an advance a reader read must not narrow or grow";
}

TEST(SkinnedShadowInvalidation, PaletteChangeIsScopedToItsWorld)
{
    RenderServices rs;
    const uint64_t ownBefore = rs.ReadShadowCasterContentVersion(kWorld);
    const uint64_t otherBefore = rs.ReadShadowCasterContentVersion(kOtherWorld);

    rs.NotifySkinPaletteContentChanged(kWorld);

    // Positive control first: without it, a notify that bumps nothing at all
    // satisfies the scoping assertion below and the test proves nothing.
    EXPECT_GT(rs.ReadShadowCasterContentVersion(kWorld), ownBefore)
        << "the notified world must advance";
    EXPECT_EQ(rs.ReadShadowCasterContentVersion(kOtherWorld), otherBefore)
        << "an animation in one world must not invalidate another world's shadows";
}

// A skinned caster can draw as far as its pose reach goes: its change sphere holds the reach, times the view margin
// that the first cascade's frustum test applies.
TEST(SkinnedShadowInvalidation, ACastersChangeSphereHoldsItsPoseReach)
{
    GameEngine::Rendering::GPUInstance row{};
    row.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    row.boundingRadius = 0.2f;
    row.skinPaletteOffset = 64u;
    row.normalMatrixCol1.w = 1.5f;
    EXPECT_FLOAT_EQ(GameEngine::Engine::Renderer::CasterReachRadius(row, {}),
                    1.7f * GameEngine::Rendering::kCullMarginConservative);
}

// Two rows that differ only in their pose reach are not the same caster: the change sphere must cover the new reach.
TEST(SkinnedShadowInvalidation, ARowWhosePoseReachChangedIsAChangedCaster)
{
    GameEngine::Rendering::GPUInstance row{};
    row.transform = GameEngine::Mathematics::Matrix4x4::Identity();
    row.boundingRadius = 0.2f;
    row.skinPaletteOffset = 64u;
    GameEngine::Rendering::GPUInstance reached = row;
    reached.normalMatrixCol1.w = 1.5f;
    EXPECT_TRUE(GameEngine::Engine::Renderer::SameCasterRow(row, row)) << "control";
    EXPECT_FALSE(GameEngine::Engine::Renderer::SameCasterRow(row, reached));
}

} // namespace
