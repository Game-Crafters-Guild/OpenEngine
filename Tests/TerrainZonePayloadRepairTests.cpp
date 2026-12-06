#include <optional>
#include <gtest/gtest.h>

#include "TerrainZoneTexelTestAccess.h"
#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"

#include <vector>

// A zone payload that is replaced whole after the last bake read it: the next bake must repair the
// zone's whole footprint, never only the dabs recorded since. The last bake's snapshot is the reader
// that holds an older version here.
namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

constexpr float32 kWorldSize = 256.0f;
constexpr uint32 kHeightmapDim = 129;
constexpr uint32 kPayloadDim = 33;
constexpr float32 kZoneExtent = 16.0f;
constexpr float32 kEighthTurnRadians = 0.78539816339f; // 45 degrees

// The zone's turn about +Y and its falloff. The default zone has no turn and no falloff.
struct ZonePose
{
    float32 YawRadians = 0.0f;
    float32 Falloff = 0.0f;
};

struct ScopedTerrainService
{
    ScopedTerrainService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~ScopedTerrainService() { TerrainService::Shutdown(); }
};

// Offsets that ramp with U, so each texel of the zone holds a different height.
TerrainZonePayload MakeRamp(uint32 dim, float32 scale)
{
    TerrainZonePayload p;
    p.Allocate(ZonePayloadFormat::SculptOffsetR32F, dim, dim);
    for (uint32 z = 0; z < dim; ++z)
        for (uint32 x = 0; x < dim; ++x)
            TestZoneTexels::Offset(p, static_cast<size_t>(z) * dim + x) = scale * static_cast<float32>(x) / static_cast<float32>(dim - 1);
    return p;
}

// A brush dab: add `amount` to the texel square [first, end) and tell the store.
void Dab(TerrainService& svc, const GUID& guid, int32 first, int32 end, float32 amount)
{
    std::optional<ZoneTexelWriter> writer = svc.EditZoneTexels(guid);
    ASSERT_TRUE(writer.has_value());
    for (int32 z = first; z < end; ++z)
        for (int32 x = first; x < end; ++x)
            writer->Offset(static_cast<uint32>(x), static_cast<uint32>(z)) += amount;
    svc.NotifyZonePayloadEdited(guid, first, first, end, end);
}

// A flat terrain with one sculpt zone at the origin, baked by its own modifier system.
class ZoneScene
{
public:
    ZoneScene(TerrainService& svc, const GUID& payload, const ZonePose& pose = {}) : m_Service(svc)
    {
        Terrain::TerrainConfig cfg{};
        cfg.HeightmapWidth = kHeightmapDim;
        cfg.HeightmapHeight = kHeightmapDim;
        cfg.WorldSizeX = kWorldSize;
        cfg.WorldSizeZ = kWorldSize;
        cfg.HeightScale = 64.0f;
        cfg.LODLevels = 4;
        m_Handle = svc.CreateTerrain(cfg);
        auto* data = svc.GetTerrainData(m_Handle);
        FillHeightfieldBaseRegion(data->Heightfield, Components::TerrainBaseSource::Flat, nullptr, 0, 0,
                                  static_cast<int32>(kHeightmapDim) - 1, static_cast<int32>(kHeightmapDim) - 1);
        data->MarkFullDirty();
        svc.RebuildQuadtree(m_Handle);
        data->ResetSplatmapAndCommitRange();

        m_World.EnableLifecycleEvents<Components::TerrainSculptZone>();
        auto terrainEntity = m_World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = kWorldSize;
        terrain.SizeZ = kWorldSize;
        terrain.HeightScale = 64.0f;
        terrain.TerrainDataHandle = m_Handle.Index;
        terrain.TerrainDataGeneration = m_Handle.Generation;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        m_World.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
        m_World.AddComponentImmediate<Components::WorldTransform>(terrainEntity, Components::WorldTransform{});
        if (payload.IsNull())
            return;
        m_Zone = m_World.CreateEntity();
        Components::TerrainSculptZone zone{};
        zone.ExtentX = kZoneExtent;
        zone.ExtentZ = kZoneExtent;
        zone.Falloff = pose.Falloff;
        zone.Priority = 1000.0f;
        zone.Blend = Components::TerrainModifierBlend::Add;
        zone.PayloadRef.Set(payload);
        m_World.AddComponentImmediate<Components::TerrainSculptZone>(m_Zone, zone);
        Components::WorldTransform zoneXf{};
        zoneXf.Basis = Components::Transform::FromTRS({},
                                                      Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f},
                                                                                             pose.YawRadians),
                                                      {1.0f, 1.0f, 1.0f})
                           .Basis;
        m_World.AddComponentImmediate<Components::WorldTransform>(m_Zone, zoneXf);
    }

    void Tick(int32 updates = 2)
    {
        for (int32 i = 0; i < updates; ++i)
        {
            m_System.Update(m_World, 1.0f / 60.0f);
            m_World.SwapLifecycleEvents();
        }
    }

    // The editor's save moves the zone's reference to the file's GUID.
    void PointZoneAt(const GUID& payload)
    {
        Components::TerrainSculptZone zone = *m_World.GetComponent<Components::TerrainSculptZone>(m_Zone);
        zone.PayloadRef.Set(payload);
        m_World.AddComponentImmediate<Components::TerrainSculptZone>(m_Zone, zone);
    }

    std::vector<float32> Heights() const
    {
        const auto& hf = m_Service.GetTerrainData(m_Handle)->Heightfield;
        const float32* samples = hf.GetRawSamples();
        return std::vector<float32>(samples, samples + hf.GetSampleCount());
    }

private:
    TerrainService& m_Service;
    TerrainHandle m_Handle{};
    ECS::World m_World;
    ECS::EntityHandle m_Zone{};
    TerrainModifierSystem m_System;
};

// The heights of one full bake of `payload` on a new terrain; a flat terrain when it is null.
std::vector<float32> FreshBakeOf(TerrainService& svc, const TerrainZonePayload* payload, const ZonePose& pose = {})
{
    GUID guid = GUID::Null();
    if (payload)
    {
        guid = GUID::Generate();
        svc.SeedZonePayloadForTests(guid, *payload);
    }
    ZoneScene fresh(svc, guid, pose);
    fresh.Tick(1);
    return fresh.Heights();
}

size_t DifferingSamples(const std::vector<float32>& a, const std::vector<float32>& b)
{
    if (a.size() != b.size())
        return a.size() + b.size();
    size_t count = 0;
    for (size_t i = 0; i < a.size(); ++i)
        count += a[i] != b[i] ? 1 : 0;
    return count;
}
} // namespace

// The .tzone changes on disk (a save or a reimport) and is reloaded: the decode replaces the payload whole.
TEST(TerrainZonePayloadRepair, PayloadReloadedSinceTheLastBakeRepairsWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    TerrainZonePayload onDisk = MakeRamp(kPayloadDim, 32.0f);
    svc.SetZonePayloadSourceForTests([&onDisk, guid](const GUID& asked, TerrainZonePayload& out) {
        if (asked != guid)
            return false;
        out = onDisk;
        return true;
    });
    ZoneScene scene(svc, guid);
    scene.Tick();

    onDisk = MakeRamp(kPayloadDim, 8.0f);
    svc.EnqueueAssetInvalidation(guid);
    scene.Tick();

    const TerrainZonePayload expected = onDisk;
    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, &expected)), 0u)
        << "the reloaded payload read as the version the last bake read, so its texels never reached the terrain";
}

// An undo, a redo or a re-key replaces the payload whole in its texel space (SetZonePayload), then a dab lands.
TEST(TerrainZonePayloadRepair, PayloadSetAndDabSinceTheLastBakeRepairWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, guid);
    scene.Tick();

    svc.SetZonePayload(guid, MakeRamp(kPayloadDim, 48.0f));
    Dab(svc, guid, 14, 17, 20.0f);
    scene.Tick();

    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(guid))), 0u)
        << "the bake repaired only the dab's rect, not the payload SetZonePayload replaced";
}

// Play enters with a dab not yet baked, a dab lands in Play, Play exits, and a dab lands before the next bake.
TEST(TerrainZonePayloadRepair, PlayExitSinceTheLastBakeRepairsWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, guid);
    scene.Tick();

    Dab(svc, guid, 4, 7, 20.0f);
    svc.SnapshotZonePayloadsForPlay();
    scene.Tick();
    Dab(svc, guid, 24, 28, 20.0f);
    scene.Tick();
    svc.RestoreZonePayloadsFromPlaySnapshot();
    Dab(svc, guid, 14, 17, 20.0f);
    scene.Tick();

    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(guid))), 0u)
        << "the dab made in Play stayed on the terrain after Play exit restored the payload";
}

// A scene replace clears the store. The next scene's file under this GUID holds other texels; then the
// store is cleared again and the payload cannot be resolved at all.
TEST(TerrainZonePayloadRepair, SceneClearSinceTheLastBakeRepairsWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    TerrainZonePayload onDisk = MakeRamp(kPayloadDim, 32.0f);
    bool registered = true;
    svc.SetZonePayloadSourceForTests([&onDisk, &registered, guid](const GUID& asked, TerrainZonePayload& out) {
        if (!registered || asked != guid)
            return false;
        out = onDisk;
        return true;
    });
    ZoneScene scene(svc, guid);
    scene.Tick();

    svc.ClearZonePayloads();
    onDisk = MakeRamp(kPayloadDim, 8.0f);
    scene.Tick();
    const TerrainZonePayload expected = onDisk;
    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, &expected)), 0u)
        << "the payload decoded after the clear read as the version the last bake read";

    svc.ClearZonePayloads();
    registered = false;
    scene.Tick();
    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, nullptr)), 0u)
        << "a zone whose payload is absent kept the cleared payload's heights";
}

// The first save re-keys the payload to its file's GUID, then a dab lands on the new GUID.
TEST(TerrainZonePayloadRepair, SaveRekeySinceTheLastBakeRepairsWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID minted = GUID::Generate();
    svc.SeedZonePayloadForTests(minted, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, minted);
    scene.Tick();
    Dab(svc, minted, 4, 7, 20.0f);
    scene.Tick();
    Dab(svc, minted, 8, 11, 20.0f);
    scene.Tick();

    const GUID fileGuid = GUID::Generate();
    scene.PointZoneAt(fileGuid);
    TerrainZonePayload moved = *svc.GetZonePayload(minted);
    svc.SetZonePayload(fileGuid, std::move(moved));
    svc.EvictZonePayload(minted);
    Dab(svc, fileGuid, 24, 28, 20.0f);
    scene.Tick();

    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(fileGuid))), 0u)
        << "the dab after the re-key took a version the last bake had read, so it never reached the terrain";
}

// The store's rule for every reader: a change takes a version above every earlier one, over all payloads,
// a whole replacement (ensure, set, decode, Play restore) logs the whole payload, and an absent payload answers
// "repair everything".
TEST(TerrainZonePayloadRepair, VersionsNeverGoBackAndWholeReplacementsLogTheWholePayload)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const DirtyRegionLog::Region wholePayload{0, 0, static_cast<int32>(kPayloadDim), static_cast<int32>(kPayloadDim)};
    const GUID a = GUID::Generate();
    const GUID b = GUID::Generate();
    svc.EnsureZonePayload(a, ZonePayloadFormat::SculptOffsetR32F, kPayloadDim, kPayloadDim);
    const uint64 ensured = svc.GetZonePayload(a)->DataVersion;
    Dab(svc, a, 4, 7, 1.0f);
    const uint64 dabbed = svc.GetZonePayload(a)->DataVersion;
    svc.SeedZonePayloadForTests(b, MakeRamp(kPayloadDim, 1.0f));
    const uint64 seeded = svc.GetZonePayload(b)->DataVersion;
    EXPECT_LT(ensured, dabbed);
    EXPECT_LT(dabbed, seeded) << "two payloads drew from one counter";
    EXPECT_EQ(svc.ZonePayloadRepairSince(a, ensured).Texels.MaxX, 7);

    svc.SetZonePayload(a, MakeRamp(kPayloadDim, 2.0f));
    const uint64 set = svc.GetZonePayload(a)->DataVersion;
    EXPECT_GT(set, seeded);
    EXPECT_TRUE(svc.ZonePayloadRepairSince(a, dabbed).Texels.Contains(wholePayload))
        << "SetZonePayload logged less than the whole payload";
    Dab(svc, a, 10, 12, 1.0f);
    EXPECT_EQ(svc.ZonePayloadRepairSince(a, set).Texels.MinX, 10);

    svc.SnapshotZonePayloadsForPlay();
    Dab(svc, a, 20, 22, 1.0f);
    const uint64 inPlay = svc.GetZonePayload(a)->DataVersion;
    svc.RestoreZonePayloadsFromPlaySnapshot();
    EXPECT_GT(svc.GetZonePayload(a)->DataVersion, inPlay) << "the Play restore took a version back";
    EXPECT_TRUE(svc.ZonePayloadRepairSince(a, inPlay).Texels.Contains(wholePayload));

    EXPECT_TRUE(svc.EvictZonePayload(b));
    EXPECT_TRUE(svc.ZonePayloadRepairSince(b, seeded).Whole) << "an absent payload read as unchanged";

    const uint64 beforeDecode = svc.GetZonePayloadEditEpoch();
    svc.SetZonePayloadSourceForTests([b](const GUID& asked, TerrainZonePayload& out) {
        out = MakeRamp(kPayloadDim, 3.0f);
        return asked == b;
    });
    ASSERT_NE(svc.ResolveZonePayload(b), nullptr);
    EXPECT_GT(svc.GetZonePayload(b)->DataVersion, beforeDecode) << "the decode kept a version a reader may hold";
    EXPECT_TRUE(svc.ZonePayloadRepairSince(b, beforeDecode).Texels.Contains(wholePayload));

    svc.ClearZonePayloads();
    EXPECT_TRUE(svc.ZonePayloadRepairSince(a, svc.GetZonePayloadEditEpoch()).Whole);
}

// A decode inside the bake's gather draws the payload's version from the edit epoch. The gather read that
// version, so the next update is quiet: a payload's load after a scene clear costs no second gather.
TEST(TerrainZonePayloadRepair, PayloadDecodedByTheGatherWakesNoSecondGather)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SetZonePayloadSourceForTests([guid](const GUID& asked, TerrainZonePayload& out) {
        out = MakeRamp(kPayloadDim, 32.0f);
        return asked == guid;
    });
    ZoneScene scene(svc, guid);
    scene.Tick(3);
    svc.ClearZonePayloads();
    scene.Tick(1);
    ASSERT_NE(svc.GetZonePayload(guid), nullptr) << "the gather decoded nothing, so the count below proves nothing";

    const uint64 gathersAfterLoad = TerrainModifierSystem::GetGatherCount();
    scene.Tick(2);
    EXPECT_EQ(TerrainModifierSystem::GetGatherCount(), gathersAfterLoad) << "the decode woke the gate again";
}

// The zone's reference moves to another payload made before the last bake (an inspector reassignment, an
// undo of a re-key), then a dab lands on it. The version the bake read belongs to the first payload.
TEST(TerrainZonePayloadRepair, PayloadSwappedSinceTheLastBakeRepairsWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID older = GUID::Generate();
    svc.SeedZonePayloadForTests(older, MakeRamp(kPayloadDim, 8.0f));
    const GUID first = GUID::Generate();
    svc.SeedZonePayloadForTests(first, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, first);
    scene.Tick();
    Dab(svc, first, 4, 7, 20.0f);
    scene.Tick();

    scene.PointZoneAt(older);
    Dab(svc, older, 24, 28, 20.0f);
    scene.Tick();

    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(older))), 0u)
        << "the bake read the other payload's dabs since a version of the first payload";
}

// Play exits and restores two payloads of one size, then the zone's reference moves to the other one with no
// dab. Only the version tells the bake that the zone reads other texels, so the two must not share one.
TEST(TerrainZonePayloadRepair, PayloadSwappedAfterPlayExitRepairsWholeFootprint)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID other = GUID::Generate();
    svc.SeedZonePayloadForTests(other, MakeRamp(kPayloadDim, 8.0f));
    const GUID first = GUID::Generate();
    svc.SeedZonePayloadForTests(first, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, first);
    scene.Tick();
    svc.SnapshotZonePayloadsForPlay();
    svc.RestoreZonePayloadsFromPlaySnapshot();
    scene.Tick();

    scene.PointZoneAt(other);
    scene.Tick();

    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(other))), 0u)
        << "the zone's move to another restored payload changed no version, so no bake ran";
}

// The zone's payload is made in Play and Play exits: the restored store holds no payload, and the next bake
// must remove the zone's texels although no payload takes a version.
TEST(TerrainZonePayloadRepair, PayloadMadeInPlayIsGoneAfterPlayExit)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    ZoneScene scene(svc, guid);
    scene.Tick();
    svc.SnapshotZonePayloadsForPlay();
    svc.SeedZonePayloadForTests(guid, MakeRamp(kPayloadDim, 32.0f));
    scene.Tick();
    svc.RestoreZonePayloadsFromPlaySnapshot();
    scene.Tick();

    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, nullptr)), 0u)
        << "the Play exit emptied the store and moved no epoch, so no bake removed the zone's texels";
}

// A zone turned 45 degrees with a wide falloff. The falloff skirt reaches past the turned texel rect at the
// corners, so a whole replacement must repair the skirt there too.
TEST(TerrainZonePayloadRepair, TurnedZoneRepairsTheFalloffSkirtAfterAWholeReplacement)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const ZonePose turned{kEighthTurnRadians, kZoneExtent};
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, guid, turned);
    scene.Tick();

    svc.SetZonePayload(guid, MakeRamp(kPayloadDim, 48.0f));
    scene.Tick();
    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(guid), turned)), 0u)
        << "the whole replacement left the skirt stale at the corners";
}

// The same turned zone: a dab at a corner of the payload must repair the skirt beyond that corner.
TEST(TerrainZonePayloadRepair, TurnedZoneRepairsTheFalloffSkirtAroundACornerDab)
{
    ScopedTerrainService scoped;
    auto& svc = TerrainService::Get();
    const ZonePose turned{kEighthTurnRadians, kZoneExtent};
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, MakeRamp(kPayloadDim, 32.0f));
    ZoneScene scene(svc, guid, turned);
    scene.Tick();

    const int32 last = static_cast<int32>(kPayloadDim);
    Dab(svc, guid, last - 3, last, 20.0f);
    scene.Tick();
    EXPECT_EQ(DifferingSamples(scene.Heights(), FreshBakeOf(svc, svc.GetZonePayload(guid), turned)), 0u)
        << "the corner dab left the skirt stale beyond its corner";
}
