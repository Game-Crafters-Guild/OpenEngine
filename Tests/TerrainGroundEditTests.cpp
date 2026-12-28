// An edit of a terrain modifier bakes the ground near what changed, not the box of the whole volume, and the ground it
// leaves is the ground of a full bake, byte for byte.

#include <gtest/gtest.h>

#include "TerrainGroundEditScene.h"
#include "TerrainModifierSystemTestAccess.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/TerrainModifierBlend.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Spline/SplineData.h"
#include "TerrainECS/ModifierBakeInputs.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TileCompose.h"
#include "TerrainRowBands.h" // TerrainECS/Source: kParallelBakeMinTexels
#include "Types/Types.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <numbers>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using Components::TerrainModifierBlend;
using Components::TerrainVolumeShape;
using TerrainTests::GroundEditScene;
using TerrainTests::GroundVolume;
using TerrainTests::kZoneTexelsPerSide;
using TerrainTests::ScopedGroundServices;
using TerrainTests::ZoneDab;

constexpr float32 kScopeWorldSize = 1024.0f;
constexpr float32 kScopeSamplesPerMeter = 2.0f;

// 98 points, 6.1 m apart, along half a circle: 595 m of road, as long as a promenade around a harbor. It grades,
// claims, clears the grass and paints. With TerrainModifierBlend::Average it is the road that a recipe provisions.
GroundVolume LongCurvedRoad(TerrainModifierBlend blend)
{
    constexpr std::size_t kPoints = 98;
    constexpr float32 kRadius = 189.0f;
    GroundVolume road;
    road.Shape = TerrainVolumeShape::SplinePath;
    road.Radius = 5.2f;
    road.Claims = true;
    road.Blend = blend;
    for (std::size_t point = 0; point < kPoints; ++point)
    {
        const float32 angle = std::numbers::pi_v<float32> * static_cast<float32>(point) / static_cast<float32>(kPoints - 1);
        road.Points.push_back({512.0f + kRadius * std::cos(angle), 20.0f, 400.0f + kRadius * std::sin(angle)});
    }
    return road;
}

GroundVolume FlattenedCircle(uint32 id, float32 x, float32 z)
{
    GroundVolume circle;
    circle.Id = id;
    circle.X = x;
    circle.Z = z;
    circle.Radius = 10.0f;
    circle.Falloff = 4.0f;
    circle.Blend = TerrainModifierBlend::Set;
    return circle;
}

uint64 DirtyTexels(const TerrainFieldData& field)
{
    return field.Dirty ? static_cast<uint64>(field.DirtyMaxX - field.DirtyMinX) * (field.DirtyMaxZ - field.DirtyMinZ)
                       : 0u;
}

} // namespace

// Four segments of 6.1 m and a reach of 8.7 m on each side: about 42 m x 18 m of ground, 3,000 samples.
TEST(TerrainGroundEditScope, AnEditOfOnePointOfALongRoadBakesTheGroundNearThePoint)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kScopeWorldSize, kScopeWorldSize, kScopeSamplesPerMeter);
    GroundVolume road = LongCurvedRoad(TerrainModifierBlend::Set);
    scene.SetVolumes({road});
    scene.Settle();
    road.Points[49].x += 0.1f;
    scene.SetVolumes({road});
    scene.Update();
    const uint64 texels = scene.System().GetLastSplatBakeCountsForTests().Texels;
    RecordProperty("splatTexels", std::to_string(texels));
    EXPECT_GT(texels, 1000u);
    EXPECT_LT(texels, 16000u);
}

// An averaging flatten grades to the stations of the road, which all move with one point. So the ground changes along
// the whole road: 595 m x 17.4 m, 41,000 samples. The bake takes boxes along the axes, about twice as many samples on a
// slanted road. The box around the road has 340,000.
TEST(TerrainGroundEditScope, AnEditOfOnePointOfAPooledRoadBakesTheGroundAlongTheRoad)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kScopeWorldSize, kScopeWorldSize, kScopeSamplesPerMeter);
    GroundVolume road = LongCurvedRoad(TerrainModifierBlend::Average);
    scene.SetVolumes({road});
    scene.Settle();
    road.Points[49].x += 0.1f;
    scene.SetVolumes({road});
    scene.Update();
    const uint64 texels = scene.System().GetLastSplatBakeCountsForTests().Texels;
    RecordProperty("splatTexels", std::to_string(texels));
    EXPECT_GT(texels, 41000u);
    EXPECT_LT(texels, 120000u);
    EXPECT_TRUE(scene.System().GetLastSplatBakeCountsForTests().OnPool) << "the frame's thread baked the road alone";
}

// Two circles of 14 m reach, 800 m apart: about 6,000 samples each for the old and the new place.
TEST(TerrainGroundEditScope, TwoEditsFarApartBakeNoGroundBetweenThem)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kScopeWorldSize, kScopeWorldSize, kScopeSamplesPerMeter);
    std::vector<GroundVolume> circles = {FlattenedCircle(1, 100.0f, 100.0f), FlattenedCircle(2, 900.0f, 900.0f)};
    scene.SetVolumes(circles);
    scene.Settle();
    for (GroundVolume& circle : circles)
        circle.X += 0.1f;
    scene.SetVolumes(circles);
    scene.Update();
    const uint64 texels = scene.System().GetLastSplatBakeCountsForTests().Texels;
    RecordProperty("splatTexels", std::to_string(texels));
    EXPECT_GT(texels, 4000u);
    EXPECT_LT(texels, 20000u);
}

// The road clears its grass, so the grass field changes along the moved segments only.
TEST(TerrainGroundEditScope, AnEditOfOnePointOfARoadRemakesTheGrassNearThePoint)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kScopeWorldSize, kScopeWorldSize, kScopeSamplesPerMeter);
    GroundVolume road = LongCurvedRoad(TerrainModifierBlend::Set);
    scene.SetVolumes({road});
    scene.Settle();
    ASSERT_TRUE(scene.Tiled().GrassUnifiedField.IsActive());
    scene.Tiled().GrassUnifiedField.Dirty = false;
    road.Points[49].x += 0.1f;
    scene.SetVolumes({road});
    scene.Settle();
    const uint64 texels = DirtyTexels(scene.Tiled().GrassUnifiedField);
    RecordProperty("grassTexels", std::to_string(texels));
    EXPECT_GT(texels, 1000u);
    EXPECT_LT(texels, 16000u);
}

// The color map reads the grass and the splat, so it changes along the moved segments only.
TEST(TerrainGroundEditScope, AnEditOfOnePointOfARoadRemakesTheColorNearThePoint)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kScopeWorldSize, kScopeWorldSize, kScopeSamplesPerMeter);
    GroundVolume road = LongCurvedRoad(TerrainModifierBlend::Set);
    scene.SetVolumes({road});
    scene.Settle();
    ASSERT_TRUE(scene.Tiled().ColorUnifiedMap.IsActive());
    scene.Tiled().ColorUnifiedMap.Dirty = false;
    road.Points[49].x += 0.1f;
    scene.SetVolumes({road});
    scene.Settle();
    const uint64 texels = DirtyTexels(scene.Tiled().ColorUnifiedMap);
    RecordProperty("colorTexels", std::to_string(texels));
    EXPECT_GT(texels, 1000u);
    EXPECT_LT(texels, 16000u);
}

namespace
{

void ExpectNoReaderOfTheOldStack(GroundEditScene& scene, const std::vector<GroundVolume>& edited, const char* edit)
{
    const std::weak_ptr<const ModifierStack> old = TerrainModifierSystemTestAccess::StackOf(scene.System());
    ASSERT_FALSE(old.expired());
    scene.SetVolumes(edited);
    scene.SettleAndEndRangeJob();
    EXPECT_TRUE(old.expired()) << "the stack from before the edit of the " << edit << " is still held " << old.use_count()
                               << " times";
}

} // namespace

// The ground, the grass and the color map each keep the stack that they show, for the compare of the next edit. An edit
// of one of them moves the other two to the new stack, so the old one goes with its curves and its zone texels.
TEST(TerrainGroundEditScope, AnEditOfOneListLeavesNoReaderOnTheOldStack)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kScopeWorldSize, kScopeWorldSize, 1.0f);
    std::vector<GroundVolume> volumes = {FlattenedCircle(1, 200.0f, 200.0f), FlattenedCircle(2, 500.0f, 500.0f),
                                         FlattenedCircle(3, 800.0f, 800.0f)};
    volumes[2].ColorStrength = 0.5f;
    scene.SetVolumes(volumes);
    scene.Settle();
    volumes[0].Height = 3.0f;
    ExpectNoReaderOfTheOldStack(scene, volumes, "heights");
    volumes[1].GrassDensity = 0.5f;
    ExpectNoReaderOfTheOldStack(scene, volumes, "grass");
    volumes[2].ColorStrength = 0.8f;
    ExpectNoReaderOfTheOldStack(scene, volumes, "color");
}

namespace
{

// Two tiles beside each other, so edits cross a seam.
constexpr float32 kParitySizeX = 1024.0f;
constexpr float32 kParitySizeZ = 512.0f;
constexpr float32 kParitySamplesPerMeter = 1.0f;
constexpr float32 kZoneX = 500.0f;
constexpr float32 kZoneZ = 250.0f;

// Every byte that the modifiers write into a terrain, by the name of its map.
using GroundBytes = std::vector<std::pair<std::string, std::vector<uint8>>>;

void AppendBytes(GroundBytes& bytes, std::string name, const void* data, std::size_t size)
{
    const auto* first = static_cast<const uint8*>(data);
    bytes.emplace_back(std::move(name), std::vector<uint8>(first, first + size));
}

// The overlay of the height pages: what it adds to a page of zeros, for each page of each level.
void AppendOverlay(GroundBytes& bytes, const TiledTerrainData& tiled)
{
    if (!tiled.PageOverlay)
        return;
    std::vector<float32> samples(PageStreaming::kPageSampleCount);
    const std::span<const PageStreaming::PageStoreLevel> levels = tiled.PageOverlay->Levels();
    for (uint32 level = 0; level < levels.size(); ++level)
        for (uint32 z = 0; z < levels[level].PagesZ; ++z)
            for (uint32 x = 0; x < levels[level].PagesX; ++x)
            {
                std::fill(samples.begin(), samples.end(), 0.0f);
                tiled.PageOverlay->ApplyToPage(PageStreaming::PageAddress{0, static_cast<uint8>(level), x, z}, samples);
                AppendBytes(bytes, "overlay page " + std::to_string(level) + "/" + std::to_string(x) + "/" + std::to_string(z),
                            samples.data(), samples.size() * sizeof(float32));
            }
}

GroundBytes BytesOf(const TiledTerrainData& tiled)
{
    GroundBytes bytes;
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
        {
            const auto found = tiled.Tiles.find(TileCoord{static_cast<int32>(x), static_cast<int32>(z)});
            if (found == tiled.Tiles.end())
                continue;
            const TerrainTileData& tile = *found->second;
            const std::string at = " of tile " + std::to_string(x) + "," + std::to_string(z);
            const Terrain::HeightfieldData& heights = tile.Heightfield();
            AppendBytes(bytes, "heights" + at, heights.GetRawSamples(), heights.GetSampleCount() * sizeof(float32));
            AppendBytes(bytes, "splat" + at, tile.Splatmap.data(), tile.Splatmap.size());
            AppendBytes(bytes, "grass" + at, tile.GrassField.Pixels.data(), tile.GrassField.Pixels.size());
            AppendBytes(bytes, "color" + at, tile.ColorMap.Pixels.data(), tile.ColorMap.Pixels.size());
        }
    AppendBytes(bytes, "grass", tiled.GrassUnifiedField.Pixels.data(), tiled.GrassUnifiedField.Pixels.size());
    AppendBytes(bytes, "darkening", tiled.GrassUnifiedField.GroundDarkening.data(),
                tiled.GrassUnifiedField.GroundDarkening.size());
    AppendBytes(bytes, "coarse grass", tiled.GrassCoarseField.Pixels.data(), tiled.GrassCoarseField.Pixels.size());
    AppendBytes(bytes, "color", tiled.ColorUnifiedMap.Pixels.data(), tiled.ColorUnifiedMap.Pixels.size());
    AppendBytes(bytes, "coarse color", tiled.ColorCoarseMap.Pixels.data(), tiled.ColorCoarseMap.Pixels.size());
    AppendBytes(bytes, "height range", &tiled.CachedGlobalMinH, sizeof(float32));
    AppendBytes(bytes, "height range top", &tiled.CachedGlobalMaxH, sizeof(float32));
    AppendOverlay(bytes, tiled);
    return bytes;
}

// The bytes of the map `name`; empty when there is none.
std::vector<uint8> MapOf(const GroundBytes& bytes, std::string_view name)
{
    const auto found = std::find_if(bytes.begin(), bytes.end(), [name](const auto& map) { return map.first == name; });
    return found == bytes.end() ? std::vector<uint8>{} : found->second;
}

// The first map in which `edited` and `baked` differ, with its count and its first byte; empty when none does.
std::string FirstDifference(const GroundBytes& edited, const GroundBytes& baked)
{
    if (edited.size() != baked.size())
        return "one has " + std::to_string(edited.size()) + " maps, the other " + std::to_string(baked.size());
    for (std::size_t map = 0; map < edited.size(); ++map)
    {
        const std::vector<uint8>& a = edited[map].second;
        const std::vector<uint8>& b = baked[map].second;
        if (a == b)
            continue;
        std::string text = edited[map].first + ": " + std::to_string(a.size()) + " and " + std::to_string(b.size()) + " bytes";
        std::size_t count = 0;
        std::size_t first = 0;
        for (std::size_t byte = std::min(a.size(), b.size()); byte-- > 0;)
            if (a[byte] != b[byte])
            {
                ++count;
                first = byte;
            }
        return text + ", " + std::to_string(count) + " differ, the first at byte " + std::to_string(first);
    }
    return {};
}

GroundEditScene& WithPagesAndRules(GroundEditScene& scene)
{
    scene.Tiled().PageOverlayByteCap = kDesktopHeightPages.OverlayByteCap;
    scene.AddWholeTerrainRules();
    return scene;
}

// The bytes of a terrain that bakes `volumes`, and `zone` over kZoneX, kZoneZ, once and whole.
GroundBytes FullBakeOf(const std::vector<GroundVolume>& volumes, const GUID& zone = GUID::Null(),
                       float32 sizeX = kParitySizeX)
{
    GroundEditScene scene(sizeX, kParitySizeZ, kParitySamplesPerMeter);
    if (!zone.IsNull())
        scene.AddZone(zone, kZoneX, kZoneZ);
    WithPagesAndRules(scene).SetVolumes(volumes);
    scene.Settle();
    return BytesOf(scene.Tiled());
}

// A sequence of random edits of the volumes of a scene, the same for the same seed.
class RandomEdits
{
  public:
    explicit RandomEdits(uint32 seed)
        : m_Random(seed)
    {
        for (int32 volume = 0; volume < 8; ++volume)
            m_Volumes.push_back(NewVolume());
    }

    const std::vector<GroundVolume>& Volumes() const { return m_Volumes; }

    // The stroke of the last edit in the sculpt zone, if it made one. Undo keeps the strokes.
    std::optional<ZoneDab> TakeStroke() { return std::exchange(m_Stroke, std::nullopt); }

    // Makes one edit and returns its name.
    std::string Next()
    {
        const uint32 kind = Below(18);
        if (kind == 0 && !m_Undo.empty())
        {
            m_Volumes = m_Undo.back();
            m_Undo.pop_back();
            return "undo";
        }
        m_Undo.push_back(m_Volumes);
        if (kind == 1 || m_Volumes.size() < 4)
        {
            // A save gives every volume its scene id, which can change the order; the new one has none yet.
            for (GroundVolume& volume : m_Volumes)
                volume.HasSceneId = true;
            m_Volumes.push_back(NewVolume());
            m_Volumes.back().HasSceneId = false;
            return "save and add " + std::to_string(m_Volumes.back().Id);
        }
        const std::size_t index = Below(static_cast<uint32>(m_Volumes.size()));
        GroundVolume& volume = m_Volumes[index];
        const std::string id = std::to_string(volume.Id);
        switch (kind)
        {
        case 2:
            m_Volumes.erase(m_Volumes.begin() + static_cast<std::ptrdiff_t>(index));
            return "delete " + id;
        case 3:
            volume.Priority = NewPriority();
            return "reorder " + id;
        case 4:
            volume.Blend = NewBlend(volume);
            volume.OwnPool = Below(3) == 0;
            return "blend " + id;
        case 5:
            volume.Falloff = Between(0.0f, 8.0f);
            volume.PaintLayer = Below(4);
            volume.GrassDensity = Between(0.0f, 1.0f);
            volume.ColorStrength = NewColorStrength();
            return "parameters " + id;
        case 6:
            MoveOnePoint(m_Volumes[Below(static_cast<uint32>(m_Volumes.size()))]);
            MoveOnePoint(volume);
            return "move " + id + " and another";
        case 7:
            m_Stroke = NewStroke();
            return "stroke";
        case 8:
            m_Stroke = NewStroke();
            MoveOnePoint(volume);
            return "stroke and move " + id;
        case 9:
            WidenOnePoint(volume);
            return "radius " + id;
        case 10:
            TurnOneTangent(volume);
            return "tangent " + id;
        case 11:
            InsertOrDeleteAPoint(volume);
            return "points " + id;
        case 12:
            volume.ColorStrength = Between(0.2f, 1.0f);
            return "color " + id;
        case 13:
            volume.GrassDensity = Between(0.0f, 1.0f);
            volume.GroundDarkening = Between(0.0f, 1.0f);
            return "grass " + id;
        default:
            MoveOnePoint(volume);
            return "move " + id;
        }
    }

  private:
    uint32 Below(uint32 count) { return static_cast<uint32>(m_Random() % count); }
    float32 Between(float32 low, float32 high)
    {
        return low + (high - low) * static_cast<float32>(Below(1u << 20u)) / static_cast<float32>(1u << 20u);
    }
    // Few priorities, so volumes share one and overlap in each order.
    float32 NewPriority() { return static_cast<float32>(Below(4)); }
    TerrainModifierBlend NewBlend(const GroundVolume& volume)
    {
        const TerrainModifierBlend inPlace = volume.Offsets ? TerrainModifierBlend::Add : TerrainModifierBlend::Set;
        return Below(3) == 0 ? inPlace : TerrainModifierBlend::Average;
    }

    float32 NewColorStrength() { return Below(2) == 0 ? 0.0f : Between(0.2f, 1.0f); }
    Mathematics::Vector3 NewTangent() { return {Between(-9.0f, 9.0f), Between(-1.0f, 1.0f), Between(-9.0f, 9.0f)}; }
    ZoneDab NewStroke()
    {
        const uint32 size = 1u + Below(12);
        return ZoneDab{static_cast<int32>(Below(kZoneTexelsPerSide - size)), static_cast<int32>(Below(kZoneTexelsPerSide - size)),
                       static_cast<int32>(size), Between(-3.0f, 3.0f)};
    }

    GroundVolume NewVolume()
    {
        GroundVolume volume;
        volume.Id = ++m_LastId;
        volume.Priority = NewPriority();
        volume.Radius = Between(2.0f, 9.0f);
        volume.Falloff = Between(0.0f, 8.0f);
        volume.PaintLayer = Below(4);
        volume.GrassDensity = Between(0.0f, 1.0f);
        volume.ColorStrength = NewColorStrength();
        volume.OwnPool = Below(3) == 0;
        const uint32 kind = Below(8);
        if (kind < 5)
        {
            volume.Shape = TerrainVolumeShape::SplinePath;
            volume.Claims = Below(3) == 0;
            volume.Closed = Below(3) == 0;
            const bool bezier = Below(3) == 0;
            const uint32 points = 3u + Below(12);
            Mathematics::Vector3 at{Between(300.0f, 700.0f), Between(0.0f, 20.0f), Between(150.0f, 350.0f)};
            float32 heading = Between(0.0f, 2.0f * std::numbers::pi_v<float32>);
            for (uint32 point = 0; point < points; ++point)
            {
                volume.Points.push_back(at);
                volume.Radii.push_back(Between(1.0f, 12.0f));
                if (bezier)
                    volume.Tangents.push_back(NewTangent());
                heading += Between(-0.7f, 0.7f);
                const float32 step = Between(2.0f, 25.0f);
                at = at + Mathematics::Vector3(step * std::cos(heading), Between(-2.0f, 2.0f), step * std::sin(heading));
            }
        }
        else if (kind == 5)
        {
            volume.Shape = TerrainVolumeShape::SplineArea;
            const Mathematics::Vector3 center{Between(300.0f, 700.0f), Between(0.0f, 20.0f), Between(150.0f, 350.0f)};
            for (uint32 corner = 0; corner < 5; ++corner)
            {
                const float32 angle = 2.0f * std::numbers::pi_v<float32> * static_cast<float32>(corner) / 5.0f;
                const float32 reach = Between(8.0f, 25.0f);
                volume.Points.push_back(center + Mathematics::Vector3(reach * std::cos(angle), 0.0f, reach * std::sin(angle)));
            }
        }
        else
        {
            volume.X = Between(300.0f, 700.0f);
            volume.Z = Between(150.0f, 350.0f);
            volume.Radius = Between(5.0f, 30.0f);
            volume.Height = Between(-5.0f, 20.0f);
            volume.Offsets = kind == 6;
        }
        volume.Blend = NewBlend(volume);
        return volume;
    }

    void MoveOnePoint(GroundVolume& volume)
    {
        const Mathematics::Vector3 by{Between(-3.0f, 3.0f), Between(-1.0f, 1.0f), Between(-3.0f, 3.0f)};
        if (volume.Points.empty())
        {
            volume.X += by.x;
            volume.Z += by.z;
            return;
        }
        Mathematics::Vector3& point = volume.Points[Below(static_cast<uint32>(volume.Points.size()))];
        point = point + by;
    }

    // The edits of a path move a volume that is none.
    void WidenOnePoint(GroundVolume& volume)
    {
        if (volume.Radii.empty())
            return MoveOnePoint(volume);
        volume.Radii[Below(static_cast<uint32>(volume.Radii.size()))] = Between(1.0f, 12.0f);
    }
    void TurnOneTangent(GroundVolume& volume)
    {
        if (volume.Tangents.empty())
            return MoveOnePoint(volume);
        volume.Tangents[Below(static_cast<uint32>(volume.Tangents.size()))] = NewTangent();
    }
    void InsertOrDeleteAPoint(GroundVolume& volume)
    {
        if (volume.Radii.empty())
            return MoveOnePoint(volume);
        const std::ptrdiff_t at = 1 + Below(static_cast<uint32>(volume.Points.size()) - 1u);
        if (volume.Points.size() > 3 && Below(2) == 0)
        {
            volume.Points.erase(volume.Points.begin() + at);
            volume.Radii.erase(volume.Radii.begin() + at);
            if (!volume.Tangents.empty())
                volume.Tangents.erase(volume.Tangents.begin() + at);
            return;
        }
        const Mathematics::Vector3 between = (volume.Points[at - 1] + volume.Points[at]) * 0.5f;
        volume.Points.insert(volume.Points.begin() + at, between + Mathematics::Vector3(Between(-3.0f, 3.0f), 0.0f, Between(-3.0f, 3.0f)));
        volume.Radii.insert(volume.Radii.begin() + at, Between(1.0f, 12.0f));
        if (!volume.Tangents.empty())
            volume.Tangents.insert(volume.Tangents.begin() + at, NewTangent());
    }

    std::mt19937 m_Random;
    uint32 m_LastId = 0;
    std::vector<GroundVolume> m_Volumes;
    std::vector<std::vector<GroundVolume>> m_Undo;
    std::optional<ZoneDab> m_Stroke;
};

} // namespace

// 200 edits with a fixed seed: moves, radii, tangents, new and deleted points, new volumes, deletes, new orders, blends,
// pools and colors, strokes in a sculpt zone, two edits in one update, and undo. The volumes are open and closed paths,
// areas and circles that overlap. After every tenth edit the ground equals a full bake.
TEST(TerrainGroundEditParity, TheGroundAfterRandomEditsIsTheGroundOfAFullBake)
{
    constexpr uint32 kEdits = 200;
    constexpr uint32 kEditsPerCheck = 10;
    const ScopedGroundServices services;
    RandomEdits edits(20261224u);
    const GUID zone = TerrainTests::MakeFlatZone();
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    scene.AddZone(zone, kZoneX, kZoneZ);
    WithPagesAndRules(scene).SetVolumes(edits.Volumes());
    scene.Settle();
    uint64 mostTexels = 0;
    std::string since;
    for (uint32 edit = 1; edit <= kEdits; ++edit)
    {
        since += edits.Next() + "; ";
        if (const std::optional<ZoneDab> stroke = edits.TakeStroke())
            TerrainTests::DabZone(zone, *stroke);
        scene.SetVolumes(edits.Volumes());
        scene.Update();
        mostTexels = std::max(mostTexels, scene.System().GetLastSplatBakeCountsForTests().Texels);
        if (edit % kEditsPerCheck != 0)
            continue;
        scene.Settle();
        ASSERT_NE(scene.Tiled().PageOverlay, nullptr);
        ASSERT_EQ(FirstDifference(BytesOf(scene.Tiled()), FullBakeOf(edits.Volumes(), zone)), "")
            << "after edit " << edit << "; the edits since the last check: " << since;
        since.clear();
    }
    RecordProperty("mostTexels", std::to_string(mostTexels));
    EXPECT_LT(mostTexels, static_cast<uint64>(kParitySizeX * kParitySizeZ)) << "an edit baked the whole terrain";
}

// A pool applies after its last member. When that member goes, the pool applies before a volume that it was over, on
// the ground of the members that stay.
TEST(TerrainGroundEditParity, APoolWhoseLastMemberGoesTakesItsNewPlaceUnderItsOtherMembers)
{
    const ScopedGroundServices services;
    GroundVolume member = FlattenedCircle(1, 500.0f, 250.0f);
    member.Height = 10.0f;
    member.Blend = TerrainModifierBlend::Average;
    GroundVolume between = FlattenedCircle(2, 506.0f, 250.0f);
    between.Height = 4.0f;
    between.Priority = 1.0f;
    GroundVolume last = FlattenedCircle(3, 700.0f, 250.0f);
    last.Height = 10.0f;
    last.Blend = TerrainModifierBlend::Average;
    last.Priority = 2.0f;

    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({member, between, last});
    scene.Settle();
    const GroundBytes before = BytesOf(scene.Tiled());
    scene.SetVolumes({member, between});
    scene.Settle();
    EXPECT_NE(FirstDifference(before, BytesOf(scene.Tiled())), "");
    EXPECT_EQ(FirstDifference(BytesOf(scene.Tiled()), FullBakeOf({member, between})), "");
}

// The save of a scene gives a new volume its scene id, which moves it in the order of its priority. The next edit, far
// away, bakes that change too.
TEST(TerrainGroundEditParity, ANewOrderOfTwoVolumesReachesTheGroundWithTheNextEdit)
{
    const ScopedGroundServices services;
    std::vector<GroundVolume> volumes = {FlattenedCircle(6, 500.0f, 250.0f), FlattenedCircle(1, 506.0f, 250.0f),
                                         FlattenedCircle(9, 700.0f, 250.0f)};
    volumes[0].Height = 10.0f;
    volumes[0].HasSceneId = false;
    volumes[1].Height = 4.0f;
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes(volumes);
    scene.Settle();
    const GroundBytes before = FullBakeOf(volumes);
    volumes[0].HasSceneId = true;
    ASSERT_NE(FirstDifference(before, FullBakeOf(volumes)), "") << "the scene id did not change the order";
    volumes[2].X += 5.0f;
    scene.SetVolumes(volumes);
    scene.Settle();
    EXPECT_EQ(FirstDifference(BytesOf(scene.Tiled()), FullBakeOf(volumes)), "");
}

namespace
{

// A narrow road in the west tile. Its curve bulges between the points of its sharp bends.
GroundVolume SharpRoad()
{
    GroundVolume road;
    road.Id = 1;
    road.Shape = TerrainVolumeShape::SplinePath;
    road.Radius = 2.4f;
    road.Falloff = 1.4f;
    road.Points = {{400.0f, 10.0f, 200.0f}, {423.0f, 12.0f, 274.0f}, {330.0f, 12.0f, 236.0f},
                   {301.0f, 12.0f, 303.0f}, {368.0f, 12.0f, 275.0f}, {436.0f, 14.0f, 236.0f}};
    return road;
}

// A small paved area in the east tile, with sharp corners.
GroundVolume SharpArea()
{
    GroundVolume area;
    area.Id = 2;
    area.Shape = TerrainVolumeShape::SplineArea;
    area.Radius = 7.3f;
    area.Falloff = 1.0f;
    area.Points = {{688.1f, 10.5f, 314.0f}, {675.0f, 9.5f, 330.7f}, {660.5f, 10.3f, 319.3f},
                   {658.5f, 10.7f, 310.1f}, {676.2f, 10.3f, 299.6f}};
    return area;
}

// A copy of `stack` whose boxes are larger on each side than any band or bulge of its curves. `stack` must outlive it.
std::shared_ptr<const ModifierStack> WithWiderBoxes(const ModifierStack& stack)
{
    constexpr float32 kWider = 20.0f; // meters
    auto wider = std::make_shared<ModifierStack>(stack);
    for (Spline::SplineData& spline : wider->TransformedSplines)
        for (Mathematics::AABB& box : spline.SegmentBounds)
            box.Inflate({kWider, kWider, kWider});
    for (ResolvedModifier& modifier : wider->AppliedModifiers)
    {
        for (std::size_t spline = 0; spline < stack.TransformedSplines.size(); ++spline)
            if (modifier.ResolvedSpline == &stack.TransformedSplines[spline])
                modifier.ResolvedSpline = &wider->TransformedSplines[spline];
        modifier.BoundsMinX -= kWider;
        modifier.BoundsMinZ -= kWider;
        modifier.BoundsMaxX += kWider;
        modifier.BoundsMaxZ += kWider;
    }
    return wider;
}

ComposedTile ComposeFrom(const std::shared_ptr<const ModifierStack>& stack, const TiledTerrainData& tiled, int32 tileX)
{
    ModifierBakeInputs inputs;
    FillModifierBakeInputs(tiled.GetPlacement(), tiled.Config.HeightScale, 0.0f, stack, inputs);
    const TileComposeRequest request{
        .TileWorldOriginX = TileWorldOrigin(inputs.WorldOriginX, tileX, tiled.Config.TileWorldSize),
        .TileWorldOriginZ = inputs.WorldOriginZ};
    ComposedTile tile;
    ComposeTile(inputs, request, tile, nullptr);
    return tile;
}

} // namespace

// The boxes of the volumes and of their segments only save work: a bake with wider boxes tests more segments
// at each sample and gives the same ground. The road is in one tile and the area in the other.
TEST(TerrainGroundEditParity, TheBoxesOfARoadAndAnAreaCutNoGround)
{
    const ScopedGroundServices services;
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({SharpRoad(), SharpArea()});
    scene.Settle();
    const std::shared_ptr<const ModifierStack> stack = scene.Tiled().GatheredModifierStack;
    for (const int32 tileX : {0, 1})
    {
        const ComposedTile boxed = ComposeFrom(stack, scene.Tiled(), tileX);
        const ComposedTile wider = ComposeFrom(WithWiderBoxes(*stack), scene.Tiled(), tileX);
        ASSERT_EQ(boxed.Heightfield.GetSampleCount(), wider.Heightfield.GetSampleCount());
        uint32 different = 0;
        for (std::size_t sample = 0; sample < boxed.Heightfield.GetSampleCount(); ++sample)
            different += boxed.Heightfield.GetRawSamples()[sample] != wider.Heightfield.GetRawSamples()[sample];
        EXPECT_EQ(different, 0u) << "heights of tile " << tileX;
        EXPECT_TRUE(boxed.Splatmap == wider.Splatmap) << "splat of tile " << tileX;
    }
}

// The bake skips a segment by its box. If the box cuts the bulge of a sharp bend, the ground there depends on the box of
// the next segment, and an edit of that segment changes ground that it does not bake.
TEST(TerrainGroundEditParity, AnEditBesideASharpBendLeavesTheGroundOfAFullBake)
{
    const ScopedGroundServices services;
    GroundVolume road = SharpRoad();
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({road});
    scene.Settle();
    road.Points[4] = road.Points[4] + Mathematics::Vector3(26.0f, 0.0f, -15.0f);
    scene.SetVolumes({road});
    scene.Settle();
    EXPECT_EQ(FirstDifference(BytesOf(scene.Tiled()), FullBakeOf({road})), "");
}

// A road turns back beside itself: a narrow arm, and 18 m away a wide one that covers the ground between them. The
// ground nearer to the narrow arm takes that arm's radius, so it changes when the narrow arm moves away.
TEST(TerrainGroundEditParity, AnEditOfANarrowArmBakesTheGroundThatTheWideArmTakes)
{
    const ScopedGroundServices services;
    GroundVolume road;
    road.Shape = TerrainVolumeShape::SplinePath;
    road.Falloff = 1.0f;
    for (const float32 x : {300.0f, 340.0f, 380.0f, 420.0f, 460.0f})
        road.Points.push_back({x, 10.0f, 200.0f});
    for (const float32 x : {460.0f, 420.0f, 380.0f, 340.0f, 300.0f})
        road.Points.push_back({x, 14.0f, 218.0f});
    road.Radii = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 14.0f, 14.0f, 14.0f, 14.0f, 14.0f};
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({road});
    scene.Settle();
    road.Points[2].z -= 8.0f;
    scene.SetVolumes({road});
    scene.Settle();
    EXPECT_EQ(FirstDifference(BytesOf(scene.Tiled()), FullBakeOf({road})), "");
}

namespace
{

constexpr float32 kAtlasSizeX = 9216.0f;

// Gives the atlas-backed `scene` the edited `road`: each of `maps` changes, and all maps are those of a full bake.
void ExpectMapsOfAFullBake(GroundEditScene& scene, const GroundVolume& road, const char* edit,
                           std::initializer_list<const char*> maps)
{
    const GroundBytes before = BytesOf(scene.Tiled());
    scene.SetVolumes({road});
    scene.Settle();
    const GroundBytes edited = BytesOf(scene.Tiled());
    for (const char* map : maps)
        EXPECT_NE(MapOf(before, map), MapOf(edited, map)) << "the edit of the " << edit << " did not reach the " << map;
    EXPECT_EQ(FirstDifference(edited, FullBakeOf({road}, GUID::Null(), kAtlasSizeX)), "") << "edit of the " << edit;
}

} // namespace

// A terrain too large for one texture keeps a grass field and a color map for each tile, and a coarse one of the whole.
TEST(TerrainGroundEditParity, AnEditOfATerrainInAnAtlasLeavesTheMapsOfAFullBake)
{
    const ScopedGroundServices services;
    GroundVolume road = LongCurvedRoad(TerrainModifierBlend::Set);
    for (Mathematics::Vector3& point : road.Points)
        point.z -= 300.0f;
    road.PaintLayer = 0; // the layer that the grass grows on, so the color map shows its soil on the road
    road.GrassDensity = 0.4f;
    road.ColorStrength = 0.6f;
    GroundEditScene scene(kAtlasSizeX, kParitySizeZ, kParitySamplesPerMeter);
    ASSERT_TRUE(TiledRenderExtentUsesAtlas(ComputeTiledRenderExtent(scene.Tiled().Config)));
    WithPagesAndRules(scene).SetVolumes({road});
    scene.Settle();
    // The road crosses the seam of the two tiles. The grass and the color effect each reach the color map alone; a
    // moved point reaches it through both and through the splat.
    road.GrassDensity = 0.9f;
    road.GroundDarkening = 0.3f;
    ExpectMapsOfAFullBake(scene, road, "grass", {"grass of tile 0,0", "grass of tile 1,0", "color of tile 0,0", "color of tile 1,0", "coarse color"});
    road.ColorStrength = 0.9f;
    ExpectMapsOfAFullBake(scene, road, "color", {"color of tile 0,0", "color of tile 1,0", "coarse color"});
    road.Points[49].z += 4.0f;
    ExpectMapsOfAFullBake(scene, road, "path", {"grass of tile 0,0", "color of tile 0,0", "color of tile 1,0"});
}

namespace
{

// A paved area across the seam of the two tiles, on a rim that climbs from west to east.
GroundVolume SlopedArea()
{
    GroundVolume area;
    area.Id = 1;
    area.Shape = TerrainVolumeShape::SplineArea;
    area.Radius = 2.0f;
    area.Points = {{320.0f, 4.0f, 150.0f},  {480.0f, 12.0f, 140.0f}, {640.0f, 30.0f, 155.0f}, {650.0f, 34.0f, 250.0f},
                   {500.0f, 16.0f, 230.0f}, {420.0f, 2.0f, 340.0f},  {310.0f, 8.0f, 260.0f}};
    return area;
}

} // namespace

// The inside of a paved area follows its whole rim, so an edit of one end can change the ground at the other end.
TEST(TerrainGroundEditParity, AnEditThatMakesAnAreaLongerLeavesTheGroundOfAFullBake)
{
    const ScopedGroundServices services;
    GroundVolume area = SlopedArea();
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({area});
    scene.Settle();
    const GroundBytes before = BytesOf(scene.Tiled());
    // Past the box of the old area to the east, by no whole number of samples.
    area.Points[3].x += 37.3f;
    scene.SetVolumes({area});
    scene.Settle();
    const GroundBytes edited = BytesOf(scene.Tiled());
    EXPECT_NE(MapOf(before, "heights of tile 0,0"), MapOf(edited, "heights of tile 0,0"))
        << "the edit in tile 1,0 changed nothing in tile 0,0: the check is void";
    EXPECT_EQ(FirstDifference(edited, FullBakeOf({area})), "");
}

// A paved area that moves by one step of its raster and back shows the bytes from before the move.
TEST(TerrainGroundEditParity, AnAreaThatMovesAndComesBackLeavesItsFirstGround)
{
    const ScopedGroundServices services;
    GroundVolume area = SlopedArea();
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({area});
    scene.Settle();
    const GroundBytes before = BytesOf(scene.Tiled());
    const float32 step = Components::TerrainModifierVolume{}.StationSpacing;
    for (Mathematics::Vector3& point : area.Points)
        point.x += step;
    scene.SetVolumes({area});
    scene.Settle();
    const GroundBytes moved = BytesOf(scene.Tiled());
    EXPECT_NE(FirstDifference(before, moved), "") << "the move changed nothing: the check is void";
    EXPECT_EQ(FirstDifference(moved, FullBakeOf({area})), "");
    for (Mathematics::Vector3& point : area.Points)
        point.x -= step;
    scene.SetVolumes({area});
    scene.Settle();
    EXPECT_EQ(FirstDifference(BytesOf(scene.Tiled()), before), "");
}

// Above kParallelBakeMinTexels a bake goes to the workers, and several of them write rects of one tile at a time.
TEST(TerrainGroundEditParity, AWideEditThatBakesInJobsLeavesTheGroundOfAFullBake)
{
    const ScopedGroundServices services;
    GroundVolume road;
    road.Id = 1;
    road.Shape = TerrainVolumeShape::SplinePath;
    road.Radius = 70.0f;
    road.GrassDensity = 0.5f;
    for (uint32 point = 0; point < 9; ++point)
        road.Points.push_back({110.0f + 100.0f * static_cast<float32>(point), 10.0f + 2.0f * static_cast<float32>(point % 2),
                               220.0f + 30.0f * static_cast<float32>(point % 3)});
    GroundEditScene scene(kParitySizeX, kParitySizeZ, kParitySamplesPerMeter);
    WithPagesAndRules(scene).SetVolumes({road});
    scene.Settle();
    for (Mathematics::Vector3& point : road.Points)
        point.z += 6.0f;
    scene.SetVolumes({road});
    scene.Update();
    const uint64 texels = scene.System().GetLastSplatBakeCountsForTests().Texels;
    EXPECT_GE(texels, kParallelBakeMinTexels) << "the edit bakes on one thread";
    EXPECT_LT(texels, static_cast<uint64>(kParitySizeX * kParitySizeZ)) << "the edit bakes the whole terrain";
    scene.Settle();
    EXPECT_EQ(FirstDifference(BytesOf(scene.Tiled()), FullBakeOf({road})), "");
}
