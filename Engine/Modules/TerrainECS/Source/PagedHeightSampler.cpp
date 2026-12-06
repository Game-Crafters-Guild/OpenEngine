#include "TerrainECS/PagedHeightSampler.h"

#include "Mathematics/Interpolation.h"
#include "TerrainECS/PageLevelRule.h"
#include "TerrainECS/PageTable.h"
#include "TerrainECS/TerrainAtlas.h"

#include "PageStreaming/PageCache.h"
#include "PageStreaming/PageTableEntry.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>

namespace GameEngine::TerrainECS
{

using PageStreaming::kNoPage;
using PageStreaming::kPageApronSamples;
using PageStreaming::kPageOwnedSamples;
using PageStreaming::kPageStrideSamples;

PageCacheGeometry MakePageCacheGeometry(uint32 slotCount)
{
    PageCacheGeometry geometry;
    geometry.SlotsPerRow = std::max(1u, static_cast<uint32>(std::ceil(std::sqrt(static_cast<float64>(slotCount)))));
    geometry.CacheDim = geometry.SlotsPerRow * kPageStrideSamples;
    return geometry;
}

void PageAxisUV(uint32 page, uint32 level, uint32 samples, float32& outMin, float32& outMax)
{
    const float32 span = static_cast<float32>(kPageOwnedSamples << level);
    const float32 margin = static_cast<float32>(1u << level);
    const float32 inv = samples > 1u ? 1.0f / static_cast<float32>(samples - 1u) : 0.0f;
    outMin = std::max(0.0f, (static_cast<float32>(page) * span - margin) * inv);
    outMax = std::min(1.0f, (static_cast<float32>(page + 1u) * span + margin) * inv);
}

uint32 UpdatePageTable(const PageStreaming::PageCache& cache, uint32 stream, PageTable& table)
{
    uint32 writes = 0;
    for (const PageStreaming::CachedPage& page : cache.Transitions())
    {
        if (page.Stream != stream)
            continue;
        const uint32 slot = cache.SlotOf(page);
        const bool resident = slot != PageStreaming::kNoResidentSlot;
        const PageStreaming::PageAddress& address = page.Address;
        table.SetEntry(address, resident ? PageStreaming::PackPageEntry(slot, address.Level) : kNoPage);
        if (resident)
            table.SetSlotFade(slot, cache.FadeOf(page));
        ++writes;
    }
    for (const PageStreaming::CachedPage& page : cache.FadeChanges())
    {
        const uint32 slot = cache.SlotOf(page);
        if (page.Stream != stream || slot == PageStreaming::kNoResidentSlot)
            continue;
        table.SetSlotFade(slot, cache.FadeOf(page));
        ++writes;
    }
    return writes;
}

namespace
{

void AppendFootprint(uint32 terrain, const PageStreaming::PageStoreLevel& level0, const PageStreaming::PageAddress& page,
                     std::vector<PageChangeRect>& out)
{
    float32 minU = 0.0f;
    float32 maxU = 0.0f;
    float32 minV = 0.0f;
    float32 maxV = 0.0f;
    PageAxisUV(page.X, page.Level, level0.SamplesX, minU, maxU);
    PageAxisUV(page.Z, page.Level, level0.SamplesZ, minV, maxV);
    out.push_back(PageChangeRect{terrain, Mathematics::Rect::FromEdges(minU, minV, maxU, maxV)});
}

} // namespace

void AppendPageChangeRects(uint32 terrain, uint32 stream, std::span<const PageStreaming::PageStoreLevel> levels,
                           const PageStreaming::PageCache& cache,
                           std::span<const PageStreaming::PageAddress> lateEntries, std::vector<PageChangeRect>& out)
{
    if (levels.empty())
        return;
    const PageStreaming::PageStoreLevel& level0 = levels.front();
    for (const PageStreaming::CachedPage& page : cache.Transitions())
        if (page.Stream == stream)
            AppendFootprint(terrain, level0, page.Address, out);
    for (const PageStreaming::CachedPage& page : cache.FadeChanges())
        if (page.Stream == stream)
            AppendFootprint(terrain, level0, page.Address, out);
    for (const PageStreaming::PageRewrite& rewrite : cache.Rewrites())
        if (rewrite.Page.Stream == stream)
            AppendFootprint(terrain, level0, rewrite.Page.Address, out);
    for (const PageStreaming::PageUploadRequest& upload : cache.Uploads())
        if (upload.Page.Stream == stream)
            AppendFootprint(terrain, level0, upload.Page.Address, out);
    for (const PageStreaming::PageAddress& page : lateEntries)
        AppendFootprint(terrain, level0, page, out);
}

namespace
{

// log2 of a page's owned samples: level-L page p owns level-0 texels from p << (L + kPageOwnedShift).
static_assert(std::has_single_bit(kPageOwnedSamples));
constexpr uint32 kPageOwnedShift = static_cast<uint32>(std::countr_zero(kPageOwnedSamples));

// The page of `level` along an axis of `pages` pages that holds level-0 texel `texel`, and the position of
// texel plus `fraction` inside its stride: cbt_page.glsl CBT_PageIndex and CBT_PageStride.
void PageAndStride(uint32 texel, float32 fraction, uint32 level, uint32 pages, uint32& page, float32& stride)
{
    const uint32 shift = level + kPageOwnedShift;
    page = std::min(texel >> shift, pages - 1u);
    const uint32 past = texel - (page << shift);
    stride = (static_cast<float32>(past) + fraction) / static_cast<float32>(1u << level) +
             static_cast<float32>(kPageApronSamples);
}

// One axis of PagePointAtCoordinate.
void ClampedAxisSplit(float64 coordinate, uint32 samples, uint32& texel, float32& fraction)
{
    const LatticeSplit split = SplitLatticeCoordinate(coordinate);
    assert(split.Texel >= 0 && samples >= 2u && "a planar lattice coordinate below the lattice");
    const int64 last = static_cast<int64>(samples) - 1;
    texel = static_cast<uint32>(std::min(split.Texel, last));
    fraction = split.Texel >= last ? 0.0f : split.Fraction;
}

// One axis of PagePointAtUV: the 32-bit coordinate t x (samples - 1), split.
void UVAxisSplit(float32 t, uint32 samples, uint32& texel, float32& fraction)
{
    const float32 coordinate = Math::Clamp01(t) * static_cast<float32>(samples - 1u);
    texel = static_cast<uint32>(coordinate);
    fraction = coordinate - static_cast<float32>(texel);
}

// The point of terrain UV (u, v), clamped to [0, 1]^2, on the field of the pyramid `levels`: cbt_page.glsl
// CBT_PagePointAtUV, where level-0 sample i sits at i / (samples - 1).
PagePoint PagePointAtUV(std::span<const PageStreaming::PageStoreLevel> levels, float32 u, float32 v)
{
    PagePoint point;
    UVAxisSplit(u, levels.front().SamplesX, point.TexelX, point.FractionX);
    UVAxisSplit(v, levels.front().SamplesZ, point.TexelZ, point.FractionZ);
    return point;
}

} // namespace

LatticeSplit SplitLatticeCoordinate(float64 coordinate)
{
    const float64 texel = std::floor(coordinate);
    LatticeSplit split{static_cast<int64>(texel), static_cast<float32>(coordinate - texel)};
    if (split.Fraction >= 1.0f)
    {
        ++split.Texel;
        split.Fraction = 0.0f;
    }
    return split;
}

PagePoint PagePointAtCoordinate(float64 coordinateX, float64 coordinateZ, uint32 samplesX, uint32 samplesZ)
{
    PagePoint point;
    ClampedAxisSplit(coordinateX, samplesX, point.TexelX, point.FractionX);
    ClampedAxisSplit(coordinateZ, samplesZ, point.TexelZ, point.FractionZ);
    return point;
}

PageTexel LocatePageTexel(std::span<const PageStreaming::PageStoreLevel> levels, uint32 level, const PagePoint& point)
{
    const PageStreaming::PageStoreLevel& shape = levels[level];
    PageTexel texel;
    PageAndStride(point.TexelX, point.FractionX, level, shape.PagesX, texel.PageX, texel.StrideX);
    PageAndStride(point.TexelZ, point.FractionZ, level, shape.PagesZ, texel.PageZ, texel.StrideZ);
    return texel;
}

float32 PagedHeightSampler::SampleResidentPage(const PageTexel& texel, uint32 slot) const
{
    const float32 originX = static_cast<float32>(Geometry.TexelX(slot, 0));
    const float32 originZ = static_cast<float32>(Geometry.TexelZ(slot, 0));
    return SampleGridBilinearTexel(Cache, Geometry.CacheDim, Geometry.CacheDim, originX + texel.StrideX,
                                   originZ + texel.StrideZ);
}

float32 PagedHeightSampler::SampleLevel(float32 u, float32 v, uint32 level, uint32& outLevel) const
{
    return SampleLevelAt(PagePointAtUV(Table->Levels(), u, v), level, outLevel);
}

float32 PagedHeightSampler::SampleLevelAt(const PagePoint& point, uint32 level, uint32& outLevel) const
{
    // A fading page's parent may be fading too: each resident page down the walk takes `fade` of the
    // weight still owed to the levels above, a settled page (or the top level) takes all of it. The
    // order of operations is cbt_page.glsl's CBT_PageSampleLevel, so the two agree bit for bit.
    const uint32 levels = static_cast<uint32>(Table->Levels().size());
    float32 height = 0.0f;
    float32 remaining = 1.0f;
    outLevel = levels;
    for (uint32 walk = level; walk < levels; ++walk)
    {
        const PageTexel texel = LocatePageTexel(Table->Levels(), walk, point);
        const PageStreaming::PageAddress page{0, static_cast<uint8>(walk), texel.PageX, texel.PageZ};
        const uint32 entry = Table->Entry(page);
        if (entry == kNoPage)
            continue; // the fallback walk: the first resident ancestor answers
        const uint32 slot = PageStreaming::PageEntrySlot(entry);
        const float32 own = SampleResidentPage(texel, slot);
        const float32 fade = Table->SlotFades()[slot];
        if (outLevel == levels)
            outLevel = walk;
        if (fade >= 1.0f || walk + 1u >= levels)
            return height + remaining * own;
        height = height + remaining * fade * own;
        remaining = remaining * (1.0f - fade);
    }
    return height;
}

float32 PagedHeightSampler::Sample(float32 u, float32 v, float32 level) const
{
    if (!Table || !Cache || Table->Levels().empty())
        return 0.0f;
    const uint32 top = static_cast<uint32>(Table->Levels().size()) - 1u;
    const float32 clamped = std::clamp(level, 0.0f, static_cast<float32>(top));
    const uint32 base = std::min(static_cast<uint32>(clamped), top);
    const PagePoint point = PagePointAtUV(Table->Levels(), u, v);
    uint32 resolved = 0;
    const float32 own = SampleLevelAt(point, base, resolved);
    const float32 w = base < top ? PageParentBlend(clamped) : 0.0f;
    if (w <= 0.0f || resolved > base)
        return own; // the fallback ancestor answers alone: its own parent is coarser still
    uint32 parentLevel = 0;
    const float32 parent = SampleLevelAt(point, base + 1u, parentLevel);
    return own + (parent - own) * w;
}

} // namespace GameEngine::TerrainECS
