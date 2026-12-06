#include <gtest/gtest.h>

#include "TerrainZoneTexelTestAccess.h"
#include "TerrainZoneTiledFixture.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceBakeInputs.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceStore.h"
#include "TerrainECS/TerrainZonePayload.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;

namespace
{

constexpr ZonePayloadFormat kFormats[] = {ZonePayloadFormat::SculptOffsetR32F, ZonePayloadFormat::PaintMaskR8,
                                          ZonePayloadFormat::ColorRGBA32F};

struct ZoneSize
{
    uint32 Width;
    uint32 Height;
};

// Row-major texels where each texel's bytes differ from its neighbors' in every format.
std::vector<uint8> DistinctRows(ZonePayloadFormat format, uint32 width, uint32 height)
{
    const std::size_t texelBytes = ZonePayloadBytesPerTexel(format);
    std::vector<uint8> rows(static_cast<std::size_t>(width) * height * texelBytes);
    for (uint32 z = 0; z < height; ++z)
        for (uint32 x = 0; x < width; ++x)
        {
            uint8* texel = rows.data() + (static_cast<std::size_t>(z) * width + x) * texelBytes;
            if (format == ZonePayloadFormat::PaintMaskR8)
            {
                *texel = static_cast<uint8>(x * 7u + z * 13u + 1u);
                continue;
            }
            for (std::size_t c = 0; c < texelBytes / sizeof(float32); ++c)
            {
                const float32 value = static_cast<float32>(x) * 0.25f + static_cast<float32>(z) * 64.0f
                    + static_cast<float32>(c) * 0.0625f + 0.125f;
                std::memcpy(texel + c * sizeof(float32), &value, sizeof(float32));
            }
        }
    return rows;
}

// The flat sampler the view replaces: texel centers on the UV corners, the far corner clamped in bounds.
float32 FlatSample(const std::vector<uint8>& rows, ZonePayloadFormat format, uint32 width, uint32 height, float32 u,
                   float32 v)
{
    const auto texel = [&](uint32 x, uint32 z) {
        if (format == ZonePayloadFormat::PaintMaskR8)
            return rows[static_cast<std::size_t>(z) * width + x] * (1.0f / 255.0f);
        float32 value = 0.0f;
        std::memcpy(&value, rows.data() + (static_cast<std::size_t>(z) * width + x) * sizeof(float32), sizeof(float32));
        return value;
    };
    const float32 fx = u * static_cast<float32>(width - 1);
    const float32 fz = v * static_cast<float32>(height - 1);
    const uint32 x0 = static_cast<uint32>(fx);
    const uint32 z0 = static_cast<uint32>(fz);
    const uint32 x1 = std::min(x0 + 1, width - 1);
    const uint32 z1 = std::min(z0 + 1, height - 1);
    const float32 tx = fx - static_cast<float32>(x0);
    const float32 tz = fz - static_cast<float32>(z0);
    const float32 s0 = texel(x0, z0) + tx * (texel(x1, z0) - texel(x0, z0));
    const float32 s1 = texel(x0, z1) + tx * (texel(x1, z1) - texel(x0, z1));
    return s0 + tz * (s1 - s0);
}

std::shared_ptr<ZoneChunkTable> TableFromRows(ZonePayloadFormat format, uint32 width, uint32 height,
                                              const std::vector<uint8>& rows)
{
    ZoneChunkTableBuilder builder(format, width, height);
    builder.CopyRows(rows.data());
    return builder.Finish();
}

// A .tzone blob as the format defines it: five uint32 (magic, version, format, width, height), then the rows.
std::vector<uint8> TzoneBlob(ZonePayloadFormat format, uint32 width, uint32 height, const std::vector<uint8>& rows)
{
    const uint32 header[5] = {0x4E4F5A54u, 1u, static_cast<uint32>(format), width, height};
    std::vector<uint8> blob(sizeof(header) + rows.size());
    std::memcpy(blob.data(), header, sizeof(header));
    std::memcpy(blob.data() + sizeof(header), rows.data(), rows.size());
    return blob;
}

struct ScopedZoneStore
{
    ScopedZoneStore()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~ScopedZoneStore() { TerrainService::Shutdown(); }
};

// A 130 x 130 sculpt zone: 9 chunks of 16 rows, the last chunk partial (2 rows).
constexpr uint32 kZoneDim = 130;

TerrainZonePayload SculptPayload()
{
    TerrainZonePayload payload;
    payload.Install(TableFromRows(ZonePayloadFormat::SculptOffsetR32F, kZoneDim, kZoneDim,
                                  DistinctRows(ZonePayloadFormat::SculptOffsetR32F, kZoneDim, kZoneDim)));
    return payload;
}

std::vector<uint8> RowBytes(const ZoneChunkTable& table)
{
    std::vector<uint8> rows(static_cast<std::size_t>(table.Width()) * table.Height() * table.BytesPerTexel());
    table.CopyRowsTo(rows.data());
    return rows;
}

std::vector<uint8> StoreRows(const TerrainService& svc, const GUID& guid)
{
    return RowBytes(*ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid)));
}

// A brush dab of one texel, as TerrainBrushTool::ApplyDab writes it: one store write, then the record.
void DabTexel(TerrainService& svc, const GUID& guid, uint32 x, uint32 z)
{
    std::optional<ZoneTexelWriter> writer = svc.EditZoneTexels(guid);
    ASSERT_TRUE(writer.has_value());
    writer->Offset(x, z) += 1.0f;
    svc.NotifyZonePayloadEdited(guid, static_cast<int32>(x), static_cast<int32>(z), static_cast<int32>(x + 1),
                                static_cast<int32>(z + 1));
}

// Seeds and dabs `guid`, takes the gather's view, runs `replace`, and expects the view to read the texels it took.
template <class Replace>
void ExpectReplacementKeepsHeldTexels(TerrainService& svc, const GUID& guid, const char* name, Replace&& replace)
{
    SCOPED_TRACE(name);
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    DabTexel(svc, guid, 3, 3);
    const ZoneTexelView gathered = svc.GetZonePayload(guid)->TexelView();
    const std::vector<uint8> held = RowBytes(*gathered.Table());
    replace();
    EXPECT_EQ(RowBytes(*gathered.Table()), held) << "a whole replacement changed the texels a view holds";
}

// Drops the last reference a job holds on a worker thread, as a job's end does.
void DropOnAWorker(ZoneTexelView view)
{
    std::thread worker([held = std::move(view)]() mutable { held = ZoneTexelView(); });
    worker.join();
}

// A one-tile terrain under a 130 x 130 paint zone over [0, 130] m: a texel a metre, the last chunk partial (2 rows).
// The system has gathered and baked once.
struct PaintZoneTerrain
{
    TestZoneTiled::OneTileTerrain Terrain;
    GUID Guid = GUID::Generate();
    TerrainModifierSystem System;

    PaintZoneTerrain()
    {
        TerrainService::Get().SeedZonePayloadForTests(
            Guid, TestZoneTiled::PayloadOfRows(ZonePayloadFormat::PaintMaskR8, kZoneDim, kZoneDim,
                                               DistinctRows(ZonePayloadFormat::PaintMaskR8, kZoneDim, kZoneDim)));
        Components::TerrainPaintZone zone{};
        zone.ExtentX = 0.5f * kZoneDim;
        zone.ExtentZ = 0.5f * kZoneDim;
        zone.LayerIndex = 2;
        zone.PayloadRef.Set(Guid);
        Terrain.AddZone(zone, 0.5f * kZoneDim, 0.5f * kZoneDim);
        Update();
    }

    void Update() { System.Update(Terrain.World, 1.0f / 60.0f); }

    uint64 SplatKey() const
    {
        return System.SurfaceStoreKey(*Terrain.Tiled, PageStreaming::PageFieldKind::Splat, 0u,
                                      Terrain.Tiled->Config.HeightScale, 0.0f, TerrainColorGroundWrite{});
    }

    // One store write that clears two 5 x 5 texel blocks: one in the first chunk, one across the last full chunk's
    // last row into the partial last chunk. A sample whose four texels are all clear loses the zone's layer, so the
    // dab reaches the splat.
    void Dab()
    {
        TerrainService& svc = TerrainService::Get();
        std::optional<ZoneTexelWriter> writer = svc.EditZoneTexels(Guid);
        ASSERT_TRUE(writer.has_value());
        for (uint32 z = 0; z < 5; ++z)
            for (uint32 x = 0; x < 5; ++x)
            {
                writer->Mask(4 + x, 4 + z) = 0;
                writer->Mask(kZoneDim - 5 + x, kZoneDim - 5 + z) = 0;
            }
        svc.NotifyZonePayloadEdited(Guid, 4, 4, static_cast<int32>(kZoneDim), static_cast<int32>(kZoneDim));
    }

    std::shared_ptr<const TerrainSurfaceBakeInputs> Snapshot() const
    {
        return System.SnapshotSurfaceBake(*Terrain.Tiled, Terrain.Tiled->Config.HeightScale, TerrainColorGroundWrite{});
    }
};

// The splat of level-0 pages (0, 0) to (1, 1) baked from `inputs`, each from the tile's heights.
std::vector<uint8> BakeSplatPages(const TerrainSurfaceBakeInputs& inputs, const TestZoneTiled::OneTileTerrain& terrain)
{
    const PageStreaming::PageStoreHeader header =
        MakeSurfaceStoreHeader(terrain.Tiled->Config, PageStreaming::PageFieldKind::Splat, 0u);
    const PageStreaming::PageStoreLevel level0 = PageStreaming::BuildPageStoreLevels(header.SamplesX, header.SamplesZ).front();
    std::vector<uint8> bytes;
    std::vector<uint8> page;
    for (uint32 pz = 0; pz < std::min(2u, level0.PagesZ); ++pz)
        for (uint32 px = 0; px < std::min(2u, level0.PagesX); ++px)
        {
            SurfaceHeightWindow window;
            window.Rect = SurfaceHeightRect(level0, px, pz, PageStreaming::PageFieldFormat::Rgba8,
                                            SurfacePageSpacingMeters(terrain.Tiled->Config, 0u));
            for (uint32 gz = window.Rect.MinZ; gz <= window.Rect.MaxZ; ++gz)
                for (uint32 gx = window.Rect.MinX; gx <= window.Rect.MaxX; ++gx)
                    window.Heights.push_back(terrain.Tile().Heightfield().GetSample(gx, gz));
            if (!TerrainModifierSystem::BakeSurfaceSplatPage(inputs, PageStreaming::PageAddress{0, 0, px, pz}, level0,
                                                             window, page))
                return {};
            bytes.insert(bytes.end(), page.begin(), page.end());
        }
    return bytes;
}

// The same pages baked on a worker thread, as a surface page job bakes them.
std::vector<uint8> BakeOnAWorker(const TerrainSurfaceBakeInputs& inputs, const TestZoneTiled::OneTileTerrain& terrain)
{
    std::vector<uint8> bytes;
    std::thread worker([&] { bytes = BakeSplatPages(inputs, terrain); });
    worker.join();
    return bytes;
}

} // namespace

// Every texel and every bilinear sample read through the chunk view equals the flat row-major read, in each
// format, for heights below, at and above one chunk and two, and widths that are not round.
TEST(TerrainZoneChunkTable, ChunkViewSamplesMatchFlat)
{
    const ZoneSize sizes[] = {{1, 1}, {1, 17}, {7, 15}, {130, 16}, {33, 17}, {130, 31}, {7, 32}, {33, 33}, {130, 70}};
    for (const ZonePayloadFormat format : kFormats)
        for (const ZoneSize size : sizes)
        {
            SCOPED_TRACE(testing::Message() << "format " << static_cast<int>(format) << " size " << size.Width << " x "
                                            << size.Height);
            const std::vector<uint8> rows = DistinctRows(format, size.Width, size.Height);
            const ZoneTexelView view(TableFromRows(format, size.Width, size.Height, rows));
            const std::size_t texelBytes = ZonePayloadBytesPerTexel(format);
            std::size_t texelMismatches = 0;
            for (uint32 z = 0; z < size.Height; ++z)
                for (uint32 x = 0; x < size.Width; ++x)
                    texelMismatches += std::memcmp(view.TexelAt(x, z),
                                                   rows.data() + (static_cast<std::size_t>(z) * size.Width + x) * texelBytes,
                                                   texelBytes) != 0;
            EXPECT_EQ(texelMismatches, 0u) << "a texel read through the chunk table is not the flat texel";

            // One sample between each pair of columns and rows, so every chunk edge is crossed.
            std::size_t sampleMismatches = 0;
            const float32 spanX = static_cast<float32>(std::max(size.Width - 1, 1u));
            const float32 spanZ = static_cast<float32>(std::max(size.Height - 1, 1u));
            for (uint32 z = 0; z < size.Height; ++z)
                for (uint32 x = 0; x < size.Width; ++x)
                {
                    const float32 u = std::min((static_cast<float32>(x) + 0.5f) / spanX, 1.0f);
                    const float32 v = std::min((static_cast<float32>(z) + 0.5f) / spanZ, 1.0f);
                    if (format == ZonePayloadFormat::ColorRGBA32F)
                    {
                        const ZoneBilinearCorners corners = view.BilinearCorners(u, v);
                        const float32 fx = u * static_cast<float32>(size.Width - 1);
                        const float32 fz = v * static_cast<float32>(size.Height - 1);
                        const uint32 x0 = static_cast<uint32>(fx), z0 = static_cast<uint32>(fz);
                        const uint32 xs[4] = {x0, std::min(x0 + 1, size.Width - 1), x0, std::min(x0 + 1, size.Width - 1)};
                        const uint32 zs[4] = {z0, z0, std::min(z0 + 1, size.Height - 1), std::min(z0 + 1, size.Height - 1)};
                        for (uint32 c = 0; c < 4; ++c)
                            sampleMismatches += std::memcmp(corners.Texels[c],
                                                            rows.data() + (static_cast<std::size_t>(zs[c]) * size.Width + xs[c])
                                                                * texelBytes,
                                                            texelBytes) != 0;
                        continue;
                    }
                    const float32 flat = FlatSample(rows, format, size.Width, size.Height, u, v);
                    const float32 chunked = format == ZonePayloadFormat::PaintMaskR8 ? view.SampleMask(u, v)
                                                                                      : view.SampleOffset(u, v);
                    sampleMismatches += flat != chunked;
                }
            EXPECT_EQ(sampleMismatches, 0u) << "a bilinear sample through the chunk view is not the flat sample";
        }
}

// BilinearCorners gives the pointers and weights of four TexelAt reads, in each format, on a zone off the chunk size:
// corners in one chunk, across a chunk's last row, and at the zone's clamped last column and row. A chunk holds whole
// rows, so no pair of corners crosses a column edge.
TEST(TerrainZoneChunkTable, BilinearCornersAreFourTexelAtReads)
{
    constexpr uint32 kWidth = 130;
    constexpr uint32 kHeight = 70;
    constexpr uint32 kKindCount = 5;
    const char* const kKinds[kKindCount] = {"one chunk", "across a row edge", "clamped column", "clamped row",
                                            "clamped last texel"};
    for (const ZonePayloadFormat format : kFormats)
    {
        SCOPED_TRACE(testing::Message() << "format " << static_cast<int>(format));
        const ZoneTexelView view(TableFromRows(format, kWidth, kHeight, DistinctRows(format, kWidth, kHeight)));
        std::size_t samples[kKindCount] = {};
        std::size_t mismatches[kKindCount] = {};
        for (uint32 z = 0; z < kHeight; ++z)
            for (uint32 x = 0; x < kWidth; ++x)
            {
                const float32 u = std::min((static_cast<float32>(x) + 0.5f) / static_cast<float32>(kWidth - 1), 1.0f);
                const float32 v = std::min((static_cast<float32>(z) + 0.5f) / static_cast<float32>(kHeight - 1), 1.0f);
                const float32 fx = u * static_cast<float32>(kWidth - 1);
                const float32 fz = v * static_cast<float32>(kHeight - 1);
                const uint32 x0 = static_cast<uint32>(fx), z0 = static_cast<uint32>(fz);
                const uint32 x1 = std::min(x0 + 1, kWidth - 1), z1 = std::min(z0 + 1, kHeight - 1);
                const bool acrossZ = (z0 >> kZoneChunkRowShift) != (z1 >> kZoneChunkRowShift);
                const bool kinds[kKindCount] = {!acrossZ, acrossZ, x1 == x0, z1 == z0, x1 == x0 && z1 == z0};

                const ZoneBilinearCorners c = view.BilinearCorners(u, v);
                const uint8* const expected[4] = {view.TexelAt(x0, z0), view.TexelAt(x1, z0), view.TexelAt(x0, z1),
                                                  view.TexelAt(x1, z1)};
                const bool mismatch = c.Texels[0] != expected[0] || c.Texels[1] != expected[1] || c.Texels[2] != expected[2]
                    || c.Texels[3] != expected[3] || c.Tx != fx - static_cast<float32>(x0)
                    || c.Tz != fz - static_cast<float32>(z0);
                for (uint32 k = 0; k < kKindCount; ++k)
                {
                    samples[k] += kinds[k];
                    mismatches[k] += kinds[k] && mismatch;
                }
            }
        for (uint32 k = 0; k < kKindCount; ++k)
        {
            EXPECT_GT(samples[k], 0u) << "no sample " << kKinds[k];
            EXPECT_EQ(mismatches[k], 0u) << "BilinearCorners is not four TexelAt reads: " << kKinds[k];
        }
    }
}

// A .tzone blob decodes and encodes back to the same bytes: the file stays row-major, padding never reaches it.
TEST(TerrainZoneChunkTable, EncodeDecodeKeepsTzoneBytes)
{
    const ZoneSize sizes[] = {{33, 15}, {130, 16}, {65, 33}};
    for (const ZonePayloadFormat format : kFormats)
        for (const ZoneSize size : sizes)
        {
            SCOPED_TRACE(testing::Message() << "format " << static_cast<int>(format) << " size " << size.Width << " x "
                                            << size.Height);
            const std::vector<uint8> blob =
                TzoneBlob(format, size.Width, size.Height, DistinctRows(format, size.Width, size.Height));
            TerrainZonePayload decoded;
            ASSERT_TRUE(DecodeZonePayload(blob.data(), blob.size(), decoded));
            EXPECT_EQ(EncodeZonePayload(decoded), blob) << "decode then encode changed the .tzone bytes";
        }
}

// A dab after another holder took the table writes a new table: the holder keeps the texels it took, the new
// table shares every chunk the dab did not write, and a second dab with no holder between writes in place.
TEST(TerrainZoneChunkTable, DabCopiesAChunkAnotherHolderKeeps)
{
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    const std::vector<uint8> seeded = StoreRows(svc, guid);

    // (a) The last gather's view.
    const ZoneTexelView gathered = svc.GetZonePayload(guid)->TexelView();
    DabTexel(svc, guid, 5, 5);
    const ZoneChunkTable* written = ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid));
    EXPECT_EQ(RowBytes(*gathered.Table()), seeded) << "a dab wrote the texels the gather's view holds";
    EXPECT_NE(written, gathered.Table()) << "a dab wrote a table the gather's view shares";
    EXPECT_EQ(written->TexelAt(0, 2 * kZoneChunkRows), gathered.Table()->TexelAt(0, 2 * kZoneChunkRows))
        << "a dab copied a chunk it did not write";
    EXPECT_NE(written->TexelAt(0, 0), gathered.Table()->TexelAt(0, 0));
    DabTexel(svc, guid, 6, 5);
    EXPECT_EQ(ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid)), written) << "a second dab with no holder between made a new table";

    // (b) The undo's before-state, a payload copy.
    const TerrainZonePayload undoBefore = *svc.GetZonePayload(guid);
    const std::vector<uint8> beforeStroke = StoreRows(svc, guid);
    DabTexel(svc, guid, 70, 70);
    EXPECT_EQ(RowBytes(*ZoneTexelTestAccess::Table(undoBefore)), beforeStroke) << "a dab wrote the texels the undo's copy holds";

    // (c) The Play snapshot: a dab in Play, then Play exit.
    const std::vector<uint8> beforePlay = StoreRows(svc, guid);
    svc.SnapshotZonePayloadsForPlay();
    DabTexel(svc, guid, kZoneDim - 1, kZoneDim - 1);
    EXPECT_NE(StoreRows(svc, guid), beforePlay);
    svc.RestoreZonePayloadsFromPlaySnapshot();
    EXPECT_EQ(StoreRows(svc, guid), beforePlay) << "a dab in Play wrote the texels the Play snapshot holds";
}

// A copy of the payload after one dab keeps only the dab's chunk in memory beside the copy from before the dab, as
// the undo step of a stroke does. Beside a payload with no table, it keeps every chunk.
TEST(TerrainZoneChunkTable, ACopyAfterADabHoldsOnlyTheWrittenChunkBesideTheCopyBefore)
{
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    const TerrainZonePayload before = *svc.GetZonePayload(guid);
    DabTexel(svc, guid, 5, 5);
    const TerrainZonePayload after = *svc.GetZonePayload(guid);

    const std::size_t chunkBytes = static_cast<std::size_t>(kZoneChunkRows) * kZoneDim * sizeof(float32);
    const std::size_t chunks = (kZoneDim + kZoneChunkRows - 1u) / kZoneChunkRows;
    EXPECT_EQ(after.TexelBytesApartFrom(before), chunkBytes) << "the dab's copy is not one chunk";
    EXPECT_EQ(after.TexelBytesApartFrom(after), 0u);
    EXPECT_EQ(after.TexelBytesApartFrom(TerrainZonePayload{}), chunks * chunkBytes);
}

// Two strokes with no gather between, then undo and redo of the second: each restores its own bytes.
TEST(TerrainZoneChunkTable, RedoAfterSecondStrokeRestoresFirstStroke)
{
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, SculptPayload());

    // A stroke keeps a copy of the payload before its first dab and after its last (TerrainBrushTool).
    const TerrainZonePayload beforeFirst = *svc.GetZonePayload(guid);
    DabTexel(svc, guid, 5, 5);
    const TerrainZonePayload afterFirst = *svc.GetZonePayload(guid);
    const std::vector<uint8> firstStroke = RowBytes(*ZoneTexelTestAccess::Table(afterFirst));

    const TerrainZonePayload beforeSecond = *svc.GetZonePayload(guid);
    DabTexel(svc, guid, 6, 5);
    const TerrainZonePayload afterSecond = *svc.GetZonePayload(guid);
    const std::vector<uint8> secondStroke = RowBytes(*ZoneTexelTestAccess::Table(afterSecond));
    ASSERT_NE(firstStroke, secondStroke);

    svc.SetZonePayload(guid, beforeSecond);
    EXPECT_EQ(StoreRows(svc, guid), firstStroke) << "the undo of the second stroke did not restore the first stroke";
    svc.SetZonePayload(guid, afterSecond);
    EXPECT_EQ(StoreRows(svc, guid), secondStroke) << "the redo did not restore the second stroke";
    svc.SetZonePayload(guid, beforeFirst);
    EXPECT_EQ(StoreRows(svc, guid), RowBytes(*ZoneTexelTestAccess::Table(beforeFirst)));
}

// A job holds the gathered table past the next gather and drops it on a worker. The table stays marked, so the
// next dab makes a new table: no write reads how many holders are left.
TEST(TerrainZoneChunkTable, StackDroppedOnAWorkerThenDabCopies)
{
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    const ZoneChunkTable* gatheredTable = ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid));

    // The job's view is the last holder besides the store when it drops.
    DropOnAWorker(svc.GetZonePayload(guid)->TexelView());
    EXPECT_TRUE(ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid))->IsShared());

    const float32 before = *reinterpret_cast<const float32*>(gatheredTable->TexelAt(5, 5));
    DabTexel(svc, guid, 5, 5);
    EXPECT_NE(ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid)), gatheredTable) << "a dab wrote in place a table a job shared";
    EXPECT_EQ(*reinterpret_cast<const float32*>(ZoneTexelTestAccess::Table(*svc.GetZonePayload(guid))->TexelAt(5, 5)), before + 1.0f);
}

// Each whole replacement installs a new table; the view the last gather took keeps reading its own texels.
TEST(TerrainZoneChunkTable, WholeReplacementFreesNothingTheLastGatherHolds)
{
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    ExpectReplacementKeepsHeldTexels(svc, guid, "set (regrow, undo, redo, re-key)", [&] { svc.SetZonePayload(guid, SculptPayload()); });
    ExpectReplacementKeepsHeldTexels(svc, guid, "ensure on a held GUID",
                     [&] { svc.EnsureZonePayload(guid, ZonePayloadFormat::SculptOffsetR32F, kZoneDim, kZoneDim); });
    ExpectReplacementKeepsHeldTexels(svc, guid, "clear", [&] { svc.ClearZonePayloads(); });
    ExpectReplacementKeepsHeldTexels(svc, guid, "evict", [&] { svc.EvictZonePayload(guid); });

    // Play: enter marks T0, a dab in Play makes T1, a job holds T1, exit puts T0 back, the job drops T1 late on a
    // worker, then a dab makes T2 from T0 and leaves T0's holders their texels.
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    const std::vector<uint8> enterRows = StoreRows(svc, guid);
    svc.SnapshotZonePayloadsForPlay();
    DabTexel(svc, guid, 3, 3);
    ZoneTexelView playJob = svc.GetZonePayload(guid)->TexelView();
    const std::vector<uint8> playRows = RowBytes(*playJob.Table());
    svc.RestoreZonePayloadsFromPlaySnapshot();
    const ZoneTexelView afterExit = svc.GetZonePayload(guid)->TexelView();
    EXPECT_EQ(RowBytes(*playJob.Table()), playRows) << "Play exit changed the texels a job holds";
    DropOnAWorker(std::move(playJob));
    EXPECT_EQ(StoreRows(svc, guid), enterRows);
    DabTexel(svc, guid, 4, 4);
    EXPECT_EQ(RowBytes(*afterExit.Table()), enterRows) << "a dab after Play exit wrote the restored table in place";
}

// Two zones with equal in-bounds texels and different padding write one .tzone and give one surface store key.
// The zone's last chunk holds one row and 15 padding rows.
TEST(TerrainZoneChunkTable, PartialChunkPaddingChangesNoKeyNorFile)
{
    constexpr uint32 kWidth = 33;
    constexpr uint32 kHeight = 33;
    for (const ZonePayloadFormat format : kFormats)
    {
        SCOPED_TRACE(testing::Message() << "format " << static_cast<int>(format));
        const std::vector<uint8> rows = DistinctRows(format, kWidth, kHeight);
        ZoneChunkTableBuilder padded(format, kWidth, kHeight);
        padded.CopyRows(rows.data());
        ZoneTexelTestAccess::FillPadding(padded, 0xAB);
        TerrainZonePayload clean;
        TerrainZonePayload dirty;
        clean.Install(TableFromRows(format, kWidth, kHeight, rows));
        dirty.Install(padded.Finish());
        EXPECT_EQ(EncodeZonePayload(dirty), EncodeZonePayload(clean)) << "padding reached the .tzone bytes";
        const ZoneTexelView cleanView = clean.TexelView();
        const ZoneTexelView dirtyView = dirty.TexelView();
        EXPECT_EQ(dirtyView.Table()->ContentHash(), cleanView.Table()->ContentHash()) << "padding reached the surface key";
    }
}

// The surface store key follows the zone's texels: a changed texel changes it, a table copy with no texel changed
// keeps it, and a key after a dab hashes only the cell the dab wrote.
TEST(TerrainZoneChunkTable, SurfaceKeyFollowsChunkContent)
{
    {
        ScopedZoneStore scoped;
        TerrainService& svc = TerrainService::Get();
        const GUID guid = GUID::Generate();
        svc.SeedZonePayloadForTests(guid, SculptPayload());
        const ZoneTexelView seeded = svc.GetZonePayload(guid)->TexelView();
        const uint64 seededKey = seeded.Table()->ContentHash();
        const ZoneTexelView apart(TableFromRows(ZonePayloadFormat::SculptOffsetR32F, kZoneDim, kZoneDim,
                                                DistinctRows(ZonePayloadFormat::SculptOffsetR32F, kZoneDim, kZoneDim)));
        EXPECT_EQ(apart.Table()->ContentHash(), seededKey) << "the key reads more than the texels";

        DabTexel(svc, guid, 70, 70);
        const ZoneTexelView dabbed = svc.GetZonePayload(guid)->TexelView();
        EXPECT_EQ(ZoneTexelTestAccess::UnhashedCells(*dabbed.Table()), 1u) << "a key after a dab hashes cells the dab did not write";
        const uint64 dabbedKey = dabbed.Table()->ContentHash();
        EXPECT_NE(dabbedKey, seededKey) << "a changed texel kept the key";

        // A write of a texel's own value: a new table, the same texels.
        {
            std::optional<ZoneTexelWriter> writer = svc.EditZoneTexels(guid);
            ASSERT_TRUE(writer.has_value());
            const float32 value = writer->Offset(5, 5);
            writer->Offset(5, 5) = value;
        }
        const ZoneTexelView copied = svc.GetZonePayload(guid)->TexelView();
        ASSERT_NE(copied.Table(), dabbed.Table());
        EXPECT_EQ(copied.Table()->ContentHash(), dabbedKey) << "a table copy with no texel changed changed the key";
    }

    // The fold reaches the surface store key; an update with no edit keeps it.
    PaintZoneTerrain terrain;
    const uint64 key = terrain.SplatKey();
    terrain.Update();
    EXPECT_EQ(terrain.SplatKey(), key) << "an update with no edit changed the surface store key";
    terrain.Dab();
    terrain.Update();
    EXPECT_NE(terrain.SplatKey(), key) << "a dab kept the surface store key";
}

// A table that reached its texels by writes gives the key of a table built whole with the same texels. The writes
// go to two cells of one chunk in one writer, and to the last cell of the partial last chunk (2 columns, 2 rows).
TEST(TerrainZoneChunkTable, DabbedKeyEqualsWholeBuiltKey)
{
    for (const ZonePayloadFormat format : kFormats)
    {
        SCOPED_TRACE(testing::Message() << "format " << static_cast<int>(format));
        std::shared_ptr<ZoneChunkTable> table =
            TableFromRows(format, kZoneDim, kZoneDim, DistinctRows(format, kZoneDim, kZoneDim));
        const uint64 seededKey = ZoneTexelView(table).Table()->ContentHash();
        table = table->MakeWritableSuccessor();
        {
            ZoneTexelWriter writer = ZoneTexelTestAccess::MakeWriter(*table);
            ++*writer.Texel(5, 5);
            ++*writer.Texel(70, 5);
            ++*writer.Texel(kZoneDim - 1, kZoneDim - 1);
        }
        const ZoneTexelView dabbed(table);
        EXPECT_EQ(ZoneTexelTestAccess::UnhashedCells(*dabbed.Table()), 3u) << "the next key does not hash the 3 written cells only";
        const uint64 dabbedKey = dabbed.Table()->ContentHash();
        EXPECT_NE(dabbedKey, seededKey) << "the writes kept the key";
        const ZoneTexelView whole(TableFromRows(format, kZoneDim, kZoneDim, RowBytes(*dabbed.Table())));
        EXPECT_EQ(dabbedKey, whole.Table()->ContentHash()) << "a table that reached its texels by writes has another key";
    }
}

// A page bake from a snapshot gives the bytes it gave when taken, after later dabs and after a whole replacement:
// the snapshot's views keep their texels. The frame makes the key, so the table's hashes, while a job bakes from it.
TEST(TerrainZoneChunkTable, OffFrameBakeMatchesInlineBytes)
{
    PaintZoneTerrain terrain;
    ASSERT_TRUE(terrain.Terrain.Tiled->ResidentSplatsBaked);
    const std::shared_ptr<const TerrainSurfaceBakeInputs> held = terrain.Snapshot();
    std::vector<uint8> taken;
    std::thread job([&] { taken = BakeSplatPages(*held, terrain.Terrain); });
    const uint64 key = terrain.SplatKey();
    job.join();
    ASSERT_FALSE(taken.empty());

    terrain.Dab();
    terrain.Update();
    ASSERT_NE(BakeSplatPages(*terrain.Snapshot(), terrain.Terrain), taken)
        << "the dab does not reach the baked pages: the checks below are void";
    EXPECT_NE(terrain.SplatKey(), key);
    EXPECT_EQ(BakeOnAWorker(*held, terrain.Terrain), taken) << "a dab changed what a held snapshot bakes";

    TerrainService::Get().SetZonePayload(
        terrain.Guid, TestZoneTiled::PayloadOfRows(ZonePayloadFormat::PaintMaskR8, kZoneDim, kZoneDim,
                                                   std::vector<uint8>(static_cast<std::size_t>(kZoneDim) * kZoneDim)));
    terrain.Update();
    EXPECT_EQ(BakeOnAWorker(*held, terrain.Terrain), taken) << "a whole replacement changed what a held snapshot bakes";
}

// A Release bench, run by hand (--gtest_also_run_disabled_tests): on a marked zero table, one dab 64 texels across through
// the writer, then the next surface key, timed. Prints the median of 5 a format and square zone side, and the bytes hashed.
TEST(TerrainZoneChunkTable, DISABLED_BenchKeyAfterDab)
{
    constexpr int32 kRadius = 32;
    constexpr int kRuns = 5;
    // The bytes the next ContentHash reads: whole cells, the side a multiple of the cell's columns.
    const auto unhashedBytes = [](const ZoneChunkTable& table) {
        return static_cast<std::size_t>(ZoneTexelTestAccess::UnhashedCells(table)) * kZoneChunkRows * kZoneCellColumns
            * table.BytesPerTexel();
    };
    uint64 sink = 0;
    for (const uint32 side : {1024u, 2048u, 8192u})
        for (const ZonePayloadFormat format : kFormats)
        {
            std::shared_ptr<ZoneChunkTable> table = ZoneChunkTableBuilder(format, side, side).Finish();
            sink ^= ZoneTexelView(table).Table()->ContentHash();
            // The dab's center is a texel corner: 64 texels across, 5 chunks of rows, 2 groups of 64 columns.
            const int32 centerX = static_cast<int32>(side / 2 + 20);
            const int32 centerZ = static_cast<int32>(side / 2 + 8);
            std::vector<double> ms;
            std::size_t bytes = 0;
            for (int run = 0; run < kRuns; ++run)
            {
                table = table->MakeWritableSuccessor();
                {
                    ZoneTexelWriter writer = ZoneTexelTestAccess::MakeWriter(*table);
                    for (int32 dz = -kRadius; dz < kRadius; ++dz)
                        for (int32 dx = -kRadius; dx < kRadius; ++dx)
                            if ((2 * dx + 1) * (2 * dx + 1) + (2 * dz + 1) * (2 * dz + 1) <= 4 * kRadius * kRadius)
                                ++*writer.Texel(static_cast<uint32>(centerX + dx), static_cast<uint32>(centerZ + dz));
                }
                const ZoneTexelView view(table);
                bytes = unhashedBytes(*view.Table());
                const auto start = std::chrono::steady_clock::now();
                sink ^= view.Table()->ContentHash();
                ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            }
            std::sort(ms.begin(), ms.end());
            RecordProperty(std::format("bench_key_format{}_side{}", static_cast<int>(format), side),
                           std::format("bytes {} median_ms {:.4f} min {:.4f} max {:.4f}", bytes, ms[kRuns / 2],
                                       ms.front(), ms.back()));
        }
    RecordProperty("bench_key_sink", std::to_string(sink));
}

// A holder taken from the store's payload marks the table: a later dab goes to a new table and the holder keeps its texels.
// The view is the only holder the payload gives: `auto t = payload->Texels;` does not compile, as the table is private.
TEST(TerrainZoneChunkTable, AHolderTakenFromTheStoreMarksTheTable)
{
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    const std::vector<uint8> seeded = StoreRows(svc, guid);
    const ZoneTexelView held = svc.GetZonePayload(guid)->TexelView();
    EXPECT_TRUE(held.Table()->IsShared());
    DabTexel(svc, guid, 5, 5);
    EXPECT_EQ(RowBytes(*held.Table()), seeded) << "a dab wrote the texels a holder of the payload's table reads";
}

// A writer kept past a gather would write in place a table the gather marked: its next write fails an assert.
TEST(TerrainZoneChunkTableDeathTest, AWriterKeptPastAGatherFails)
{
#ifdef NDEBUG
    GTEST_SKIP() << "the writer-kept-past-a-gather check is an assert, which this configuration compiles out; "
                    "Debug and DebugFast check it";
#else
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    ScopedZoneStore scoped;
    TerrainService& svc = TerrainService::Get();
    const GUID guid = GUID::Generate();
    svc.SeedZonePayloadForTests(guid, SculptPayload());
    std::optional<ZoneTexelWriter> writer = svc.EditZoneTexels(guid);
    ASSERT_TRUE(writer.has_value());
    const ZoneTexelView gathered = svc.GetZonePayload(guid)->TexelView();
    EXPECT_DEATH(writer->Offset(5, 5) = 1.0f, "a writer kept past a gather");
#endif
}
