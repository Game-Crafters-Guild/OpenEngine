#include "PageStreaming/PageStore/PageStorePatcher.h"

#include "PageCodec.h"
#include "PageFieldFilter.h"
#include "PageStreaming/PageStore/PageStoreWriter.h"

#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/ByteBuffer.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cstring>
#include <tuple>
#include <vector>

namespace GameEngine::PageStreaming
{
namespace
{

// An inclusive span of samples or pages along one axis.
struct Span
{
    uint32 First = 0;
    uint32 Last = 0;

    uint32 Count() const { return Last - First + 1u; }
};

// The pages of a level whose stored samples hold a sample in `samples`. Page p stores the samples
// 128p - apron to 128p + 127 + apron.
Span PagesHolding(Span samples, uint32 pages, uint32 apron)
{
    const int64 low = static_cast<int64>(samples.First) - (kPageOwnedSamples - 1u) - apron;
    const uint32 first = low <= 0 ? 0u : static_cast<uint32>((low + kPageOwnedSamples - 1u) / kPageOwnedSamples);
    const uint32 last = std::min((samples.Last + apron) / kPageOwnedSamples, pages - 1u);
    return {first, last};
}

// The coarser samples that read a finer sample in `finer`: coarser sample j reads 2j - 1 to 2j + 1.
Span CoarserSamples(Span finer, uint32 coarserSamples)
{
    return {finer.First / 2u, std::min((finer.Last + 1u) / 2u, coarserSamples - 1u)};
}

// The finer samples that the stored samples of coarser page `page` read, clamped to the finer level.
Span FinerSamplesRead(uint32 page, uint32 apron, uint32 finerSamples)
{
    const int64 first = static_cast<int64>(page) * kPageOwnedSamples - apron;
    const int64 last = static_cast<int64>(page) * kPageOwnedSamples + kPageOwnedSamples - 1 + apron;
    return {ClampIndex(2 * first - 1, finerSamples), ClampIndex(2 * last + 1, finerSamples)};
}

// The pages that own the samples of `samples`.
Span OwningPages(Span samples)
{
    return {samples.First / kPageOwnedSamples, samples.Last / kPageOwnedSamples};
}

// The finer level's samples that one coarser page reads, copied from the owned samples of its stored pages.
struct FinerWindow
{
    Span X;
    Span Z;
    Span PagesX;
    Span PagesZ;
    uint32 TexelBytes = 0;
    std::vector<uint8> Texels;    // row-major over X by Z
    std::vector<uint8> PageReady; // one a page of PagesX by PagesZ: its samples are in Texels

    uint8* Texel(uint32 x, uint32 z)
    {
        return Texels.data() + (static_cast<std::size_t>(z - Z.First) * X.Count() + (x - X.First)) * TexelBytes;
    }
    const uint8* Texel(uint32 x, uint32 z) const { return const_cast<FinerWindow*>(this)->Texel(x, z); }

    bool PageIsReady(uint32 px, uint32 pz) const
    {
        return PageReady[static_cast<std::size_t>(pz - PagesZ.First) * PagesX.Count() + (px - PagesX.First)] != 0;
    }

    bool Ready(Span pagesX, Span pagesZ) const
    {
        for (uint32 pz = pagesZ.First; pz <= pagesZ.Last; ++pz)
            for (uint32 px = pagesX.First; px <= pagesX.Last; ++px)
                if (!PageIsReady(px, pz))
                    return false;
        return true;
    }

    bool AnyReady(Span pagesX, Span pagesZ) const
    {
        for (uint32 pz = pagesZ.First; pz <= pagesZ.Last; ++pz)
            for (uint32 px = pagesX.First; px <= pagesX.Last; ++px)
                if (PageIsReady(px, pz))
                    return true;
        return false;
    }
};

// The samples page `address` owns, clamped to its level.
PageSampleRect OwnedSamples(const PageAddress& address, const PageStoreLevel& shape)
{
    const int64 firstX = static_cast<int64>(address.X) * kPageOwnedSamples;
    const int64 firstZ = static_cast<int64>(address.Z) * kPageOwnedSamples;
    return {ClampIndex(firstX, shape.SamplesX), ClampIndex(firstZ, shape.SamplesZ),
            ClampIndex(firstX + kPageOwnedSamples - 1, shape.SamplesX),
            ClampIndex(firstZ + kPageOwnedSamples - 1, shape.SamplesZ)};
}

// `samples` grown by `apron` on each side, clamped to the level.
PageSampleRect GrownSamples(const PageSampleRect& samples, uint32 apron, const PageStoreLevel& shape)
{
    return {ClampIndex(static_cast<int64>(samples.MinX) - apron, shape.SamplesX),
            ClampIndex(static_cast<int64>(samples.MinZ) - apron, shape.SamplesZ),
            ClampIndex(static_cast<int64>(samples.MaxX) + apron, shape.SamplesX),
            ClampIndex(static_cast<int64>(samples.MaxZ) + apron, shape.SamplesZ)};
}

// The samples page `address` stores, clamped to its level.
PageSampleRect StoredSamples(const PageAddress& address, uint32 apron, const PageStoreLevel& shape)
{
    const int64 firstX = static_cast<int64>(address.X) * kPageOwnedSamples - apron;
    const int64 firstZ = static_cast<int64>(address.Z) * kPageOwnedSamples - apron;
    const int64 extent = kPageOwnedSamples - 1 + 2 * static_cast<int64>(apron);
    return {ClampIndex(firstX, shape.SamplesX), ClampIndex(firstZ, shape.SamplesZ),
            ClampIndex(firstX + extent, shape.SamplesX), ClampIndex(firstZ + extent, shape.SamplesZ)};
}

// The centered `toStride` square of a page's `fromStride` samples.
void CropSamples(std::span<const uint8> from, uint32 fromStride, uint32 toStride, uint32 texelBytes,
                 std::vector<uint8>& out)
{
    const uint32 inset = (fromStride - toStride) / 2u;
    const std::size_t rowBytes = static_cast<std::size_t>(toStride) * texelBytes;
    out.resize(rowBytes * toStride);
    for (uint32 r = 0; r < toStride; ++r)
        std::memcpy(out.data() + r * rowBytes,
                    from.data() + (static_cast<std::size_t>(r + inset) * fromStride + inset) * texelBytes, rowBytes);
}

enum class PageRemake : uint8
{
    Waiting,   // a page it reads is not written yet
    Unchanged, // the store holds these bytes
    Changed,
};

// The finer pages that the remade pages of one level read, each decoded once: the owned samples of each
// page (kPageOwnedSamples rows of kPageOwnedSamples texels), empty when the store does not hold the page.
using GatheredFinerPages = FlatMap<PageAddress, std::vector<uint8>>;

// Decodes the owned samples of `address` from `source`, a store whose pages have `sourceApron` samples
// of apron. False when the store does not hold the page.
bool GatherFinerPage(PageStoreWriter& source, const PageCodec& codec, const PageAddress& address, uint32 sourceApron,
                     uint32 texelBytes, std::vector<uint8>& outOwned)
{
    PageIndexEntry entry;
    ByteBuffer stored;
    if (!source.ReadPage(address, stored, entry))
        return false;
    const uint32 sourceStride = kPageOwnedSamples + 2u * sourceApron;
    std::vector<uint8> samples(static_cast<std::size_t>(sourceStride) * sourceStride * texelBytes);
    codec.Decode(address.Level, entry, stored, samples);
    const std::size_t rowBytes = static_cast<std::size_t>(kPageOwnedSamples) * texelBytes;
    outOwned.resize(rowBytes * kPageOwnedSamples);
    for (uint32 row = 0; row < kPageOwnedSamples; ++row)
        std::memcpy(outOwned.data() + row * rowBytes,
                    samples.data() + (static_cast<std::size_t>(row + sourceApron) * sourceStride + sourceApron) * texelBytes,
                    rowBytes);
    return true;
}

// Fills `window` with the finer samples that coarser page `address` reads, from the gathered pages.
void FillFinerWindow(const GatheredFinerPages& gathered, const PageAddress& address, uint32 apron,
                     const PageStoreLevel& finer, uint32 texelBytes, FinerWindow& window)
{
    window.TexelBytes = texelBytes;
    window.X = FinerSamplesRead(address.X, apron, finer.SamplesX);
    window.Z = FinerSamplesRead(address.Z, apron, finer.SamplesZ);
    window.PagesX = OwningPages(window.X);
    window.PagesZ = OwningPages(window.Z);
    window.Texels.resize(static_cast<std::size_t>(window.X.Count()) * window.Z.Count() * texelBytes);
    window.PageReady.assign(static_cast<std::size_t>(window.PagesX.Count()) * window.PagesZ.Count(), 0u);
    const uint8 finerLevel = static_cast<uint8>(address.Level - 1u);
    for (uint32 pz = window.PagesZ.First; pz <= window.PagesZ.Last; ++pz)
        for (uint32 px = window.PagesX.First; px <= window.PagesX.Last; ++px)
        {
            const std::vector<uint8>* gatheredPage = gathered.Find(PageAddress{0, finerLevel, px, pz});
            if (!gatheredPage || gatheredPage->empty())
                continue;
            const uint8* owned = gatheredPage->data();
            window.PageReady[static_cast<std::size_t>(pz - window.PagesZ.First) * window.PagesX.Count() +
                             (px - window.PagesX.First)] = 1u;
            const uint32 x0 = std::max(px * kPageOwnedSamples, window.X.First);
            const uint32 x1 = std::min(px * kPageOwnedSamples + kPageOwnedSamples - 1u, window.X.Last);
            const uint32 z0 = std::max(pz * kPageOwnedSamples, window.Z.First);
            const uint32 z1 = std::min(pz * kPageOwnedSamples + kPageOwnedSamples - 1u, window.Z.Last);
            for (uint32 z = z0; z <= z1; ++z)
            {
                const std::size_t from = (static_cast<std::size_t>(z - pz * kPageOwnedSamples) * kPageOwnedSamples +
                                          (x0 - px * kPageOwnedSamples)) *
                                         texelBytes;
                std::memcpy(window.Texel(x0, z), owned + from, static_cast<std::size_t>(x1 - x0 + 1u) * texelBytes);
            }
        }
}

// Row by row, then column by column: the order the remade pages of a level are written in.
bool RowMajorBefore(const PageAddress& a, const PageAddress& b)
{
    return std::tie(a.Z, a.X) < std::tie(b.Z, b.X);
}

// The pages of `level` that hold a sample of a rect of `changed`, and the pages of `written`: each once,
// row by row.
std::vector<PageAddress> PagesToRemake(uint32 level, const PageStoreLevel& shape, uint32 apron,
                                       std::span<const PageSampleRect> changed, std::span<const PageAddress> written)
{
    std::vector<PageAddress> pages(written.begin(), written.end());
    for (const PageSampleRect& rect : changed)
    {
        const Span x = PagesHolding({rect.MinX, rect.MaxX}, shape.PagesX, apron);
        const Span z = PagesHolding({rect.MinZ, rect.MaxZ}, shape.PagesZ, apron);
        for (uint32 pz = z.First; pz <= z.Last; ++pz)
            for (uint32 px = x.First; px <= x.Last; ++px)
                pages.push_back(PageAddress{0, static_cast<uint8>(level), px, pz});
    }
    std::ranges::sort(pages, RowMajorBefore);
    pages.erase(std::ranges::unique(pages).begin(), pages.end());
    return pages;
}

// The finer pages that the pages of `remade` read: sorted, each once.
std::vector<PageAddress> FinerPagesOf(std::span<const PageAddress> remade, uint32 apron, const PageStoreLevel& finer)
{
    std::vector<PageAddress> pages;
    for (const PageAddress& address : remade)
    {
        const Span x = OwningPages(FinerSamplesRead(address.X, apron, finer.SamplesX));
        const Span z = OwningPages(FinerSamplesRead(address.Z, apron, finer.SamplesZ));
        for (uint32 pz = z.First; pz <= z.Last; ++pz)
            for (uint32 px = x.First; px <= x.Last; ++px)
                pages.push_back(PageAddress{0, static_cast<uint8>(address.Level - 1u), px, pz});
    }
    std::ranges::sort(pages);
    pages.erase(std::ranges::unique(pages).begin(), pages.end());
    return pages;
}

// The finer pages that the 3 x 3 taps of coarser sample `sample` read.
Span TapPages(int64 sample, uint32 finerSamples)
{
    return OwningPages({ClampIndex(2 * sample - 1, finerSamples), ClampIndex(2 * sample + 1, finerSamples)});
}

// The stride samples of page (px, pz) of `level` of `layout`. A sample whose taps read only ready
// pages of `window` is their filter; another sample keeps its value in `inOutSamples`, the stored
// page. With `everyTapReady`, every sample is the filter and `inOutSamples` needs no value.
void FilterCoarserPage(const PageStoreLayout& layout, uint32 level, uint32 px, uint32 pz, const FinerWindow& window,
                       bool everyTapReady, std::vector<uint8>& inOutSamples)
{
    const uint32 stride = PageStrideTexels(layout.Header.Format);
    const uint32 apron = (stride - kPageOwnedSamples) / 2u;
    const PageStoreLevel& finer = layout.Levels[level - 1u];
    const PageStoreLevel& shape = layout.Levels[level];
    inOutSamples.resize(static_cast<std::size_t>(stride) * stride * window.TexelBytes);
    for (uint32 r = 0; r < stride; ++r)
    {
        const int64 sampleZ = ClampIndex(static_cast<int64>(pz) * kPageOwnedSamples - apron + r, shape.SamplesZ);
        const Span tapPagesZ = everyTapReady ? Span{} : TapPages(sampleZ, finer.SamplesZ);
        for (uint32 c = 0; c < stride; ++c)
        {
            const int64 sampleX = ClampIndex(static_cast<int64>(px) * kPageOwnedSamples - apron + c, shape.SamplesX);
            if (!everyTapReady && !window.Ready(TapPages(sampleX, finer.SamplesX), tapPagesZ))
                continue;
            FilterTaps taps{};
            for (uint32 dz = 0; dz < 3u; ++dz)
                for (uint32 dx = 0; dx < 3u; ++dx)
                    taps[dz * 3u + dx] = window.Texel(ClampIndex(2 * sampleX - 1 + dx, finer.SamplesX),
                                                      ClampIndex(2 * sampleZ - 1 + dz, finer.SamplesZ));
            FilterCoarserTexel(layout.Header.Filter, taps, window.TexelBytes,
                               inOutSamples.data() + (static_cast<std::size_t>(r) * stride + c) * window.TexelBytes);
        }
    }
}

// How many of the finer pages that a coarser page reads are ready in the window.
enum class FinerCoverage : uint8
{
    None, // or the coarser page is absent: no sample of it can change
    Some,
    All,
};

FinerCoverage CoverageOf(const PageStoreLayout& layout, const PageAddress& address, const FinerWindow& window)
{
    const uint32 apron = (PageStrideTexels(layout.Header.Format) - kPageOwnedSamples) / 2u;
    const PageStoreLevel& finer = layout.Levels[address.Level - 1u];
    const Span pagesX = OwningPages(FinerSamplesRead(address.X, apron, finer.SamplesX));
    const Span pagesZ = OwningPages(FinerSamplesRead(address.Z, apron, finer.SamplesZ));
    if (!layout.FindPresent(address) || !window.AnyReady(pagesX, pagesZ))
        return FinerCoverage::None;
    return window.Ready(pagesX, pagesZ) ? FinerCoverage::All : FinerCoverage::Some;
}

} // namespace

PageStorePatcher::PageStorePatcher(PageStoreWriter& writer, JobSystem::WorkStealingThreadPool* pool)
    : m_Writer(writer)
    , m_Pool(pool)
    , m_Codec(MakePageCodec(writer.Layout().Header))
    , m_Written(writer.Layout().Levels.size())
{
}

PageStorePatcher::PageStorePatcher(PageStoreWriter& writer, PageStoreWriter& unencoded,
                                   JobSystem::WorkStealingThreadPool* pool)
    : m_Writer(writer)
    , m_Pool(pool)
    , m_Codec(MakePageCodec(writer.Layout().Header))
    , m_Unencoded(&unencoded)
    , m_UnencodedCodec(MakePageCodec(unencoded.Layout().Header))
    , m_Written(writer.Layout().Levels.size())
{
}

PageStorePatcher::~PageStorePatcher() = default;

bool PageStorePatcher::CanPatch() const
{
    const PageStoreHeader& header = m_Writer.Layout().Header;
    if (!m_Codec)
        return false;
    if (!m_Unencoded)
        return header.Format == PageFieldFormat::Rgba8 || header.Format == PageFieldFormat::Rgba8Srgb ||
               header.Format == PageFieldFormat::Rg8;
    const PageStoreHeader& samples = m_Unencoded->Layout().Header;
    return header.Format == PageFieldFormat::Bc5 && m_UnencodedCodec && samples.Format == PageFieldFormat::Rg8 &&
           samples.Filter == header.Filter && samples.SamplesX == header.SamplesX && samples.SamplesZ == header.SamplesZ;
}

void PageStorePatcher::EncodePage(uint32 level, std::span<const uint8> samples, EncodedPage& outEncoded,
                                  EncodedPage& outUnencoded) const
{
    m_Codec->Encode(level, samples, PageFootprint{}, outEncoded);
    if (!m_Unencoded)
        return;
    std::vector<uint8> cropped;
    CropSamples(samples, PageStrideTexels(PageFieldFormat::Bc5), PageStrideTexels(PageFieldFormat::Rg8),
                PageTexelBytes(PageFieldFormat::Rg8), cropped);
    m_UnencodedCodec->Encode(level, cropped, PageFootprint{}, outUnencoded);
}

bool PageStorePatcher::ReadStoredSamples(const PageAddress& address, std::vector<uint8>& outSamples) const
{
    const PageFieldFormat format = m_Writer.Layout().Header.Format;
    const uint32 stride = PageStrideTexels(format);
    const uint32 texelBytes = PageTexelBytes(format);
    PageIndexEntry entry;
    ByteBuffer stored;
    if (!m_Writer.ReadPage(address, stored, entry))
        return false;
    outSamples.resize(static_cast<std::size_t>(stride) * stride * texelBytes);
    m_Codec->Decode(address.Level, entry, stored, outSamples);
    if (!m_Unencoded)
        return true;
    // The unencoded store holds the exact samples inside the Bc5 page's outer block ring.
    if (!m_Unencoded->ReadPage(address, stored, entry))
        return false;
    const uint32 exactStride = PageStrideTexels(m_Unencoded->Layout().Header.Format);
    std::vector<uint8> exact(static_cast<std::size_t>(exactStride) * exactStride * texelBytes);
    m_UnencodedCodec->Decode(address.Level, entry, stored, exact);
    const uint32 inset = (stride - exactStride) / 2u;
    const std::size_t rowBytes = static_cast<std::size_t>(exactStride) * texelBytes;
    for (uint32 r = 0; r < exactStride; ++r)
        std::memcpy(outSamples.data() + (static_cast<std::size_t>(r + inset) * stride + inset) * texelBytes,
                    exact.data() + r * rowBytes, rowBytes);
    return true;
}

bool PageStorePatcher::HoldsPage(const PageAddress& address, const EncodedPage& encoded,
                                 const EncodedPage& unencoded) const
{
    const PageIndexEntry* entry = m_Writer.Layout().FindPresent(address);
    if (!entry || entry->Offset == 0 || entry->Hash != encoded.Hash)
        return false;
    if (!m_Unencoded)
        return true;
    const PageIndexEntry* samples = m_Unencoded->Layout().FindPresent(address);
    return samples && samples->Offset != 0 && samples->Hash == unencoded.Hash;
}

bool PageStorePatcher::StorePage(const PageAddress& address, const EncodedPage& encoded, const EncodedPage& unencoded)
{
    return m_Writer.WritePage(address, encoded) && (!m_Unencoded || m_Unencoded->WritePage(address, unencoded));
}

bool PageStorePatcher::WritePage(const PageAddress& address, std::span<const uint8> samples)
{
    if (!CanPatch())
        return false;
    const PageFieldFormat format = m_Writer.Layout().Header.Format;
    const uint32 stride = PageStrideTexels(format);
    if (samples.size() != static_cast<std::size_t>(stride) * stride * PageTexelBytes(format))
        return false;
    if (!m_Writer.Layout().FindPresent(address) || (m_Unencoded && !m_Unencoded->Layout().FindPresent(address)))
        return false;
    EncodedPage encoded;
    EncodedPage unencoded;
    EncodePage(address.Level, samples, encoded, unencoded);
    if (HoldsPage(address, encoded, unencoded))
    {
        m_PagesUnchanged.fetch_add(1);
        return true;
    }
    if (!StorePage(address, encoded, unencoded))
        return false;
    m_PagesWritten.fetch_add(1);
    if (address.Level > 0u)
    {
        std::lock_guard lock(m_WrittenMutex);
        m_Written[address.Level].push_back(address);
    }
    return true;
}

bool PageStorePatcher::RefilterAncestors(std::span<const PageSampleRect> level0Rects)
{
    if (!CanPatch())
        return false;
    const PageStoreLevel& level0 = m_Writer.Layout().Levels.front();
    std::vector<PageSampleRect> changed;
    changed.reserve(level0Rects.size());
    for (const PageSampleRect& rect : level0Rects)
        changed.push_back(PageSampleRect{std::min(rect.MinX, level0.SamplesX - 1u), std::min(rect.MinZ, level0.SamplesZ - 1u),
                                         std::min(rect.MaxX, level0.SamplesX - 1u), std::min(rect.MaxZ, level0.SamplesZ - 1u)});
    std::vector<std::vector<PageAddress>> written(m_Written.size());
    {
        std::lock_guard lock(m_WrittenMutex);
        written.swap(m_Written);
    }
    std::vector<PageSampleRect> coarser;
    for (uint32 level = 1; level < m_Writer.Layout().Levels.size(); ++level)
    {
        const PageStoreLevel& shape = m_Writer.Layout().Levels[level];
        coarser.clear();
        for (const PageSampleRect& rect : changed)
        {
            const Span x = CoarserSamples({rect.MinX, rect.MaxX}, shape.SamplesX);
            const Span z = CoarserSamples({rect.MinZ, rect.MaxZ}, shape.SamplesZ);
            coarser.push_back(PageSampleRect{x.First, z.First, x.Last, z.Last});
        }
        if (!RefilterLevel(level, coarser, written[level], changed))
            return false;
    }
    return true;
}

bool PageStorePatcher::RefilterLevel(uint32 level, std::span<const PageSampleRect> changed,
                                     std::span<const PageAddress> written, std::vector<PageSampleRect>& outChanged)
{
    outChanged.clear();
    if (changed.empty() && written.empty())
        return true;
    const PageStoreLayout& layout = m_Writer.Layout();
    const PageFieldFormat format = layout.Header.Format;
    const uint32 stride = PageStrideTexels(format);
    const uint32 apron = (stride - kPageOwnedSamples) / 2u;
    const uint32 texelBytes = PageTexelBytes(format);
    const PageStoreLevel& finer = layout.Levels[level - 1u];
    const PageStoreLevel& shape = layout.Levels[level];
    const std::vector<PageAddress> remade = PagesToRemake(level, shape, apron, changed, written);

    // The finer samples the remade pages read, each finer page decoded once: a Bc5 store's from its
    // unencoded store.
    PageStoreWriter& source = m_Unencoded ? *m_Unencoded : m_Writer;
    const PageCodec& sourceCodec = m_Unencoded ? *m_UnencodedCodec : *m_Codec;
    const uint32 sourceStride = PageStrideTexels(source.Layout().Header.Format);
    const uint32 sourceApron = (sourceStride - kPageOwnedSamples) / 2u;
    // The addresses arrive sorted, so each insert lands at the end of the map.
    GatheredFinerPages gathered;
    for (const PageAddress& address : FinerPagesOf(remade, apron, finer))
        gathered.InsertOrAssign(address, {});
    JobSystem::ParallelFor(m_Pool, gathered.Size(), [&](std::size_t i) {
        auto& [address, owned] = *(gathered.begin() + static_cast<std::ptrdiff_t>(i));
        if (!GatherFinerPage(source, sourceCodec, address, sourceApron, texelBytes, owned))
            owned.clear();
    });

    std::vector<EncodedPage> encoded(remade.size());
    std::vector<EncodedPage> unencoded(remade.size());
    std::vector<PageRemake> remake(remade.size(), PageRemake::Waiting);
    JobSystem::ParallelFor(m_Pool, remade.size(), [&](std::size_t i) {
        const PageAddress& address = remade[i];
        FinerWindow window;
        FillFinerWindow(gathered, address, apron, finer, texelBytes, window);
        const FinerCoverage coverage = CoverageOf(layout, address, window);
        std::vector<uint8> samples;
        if (coverage == FinerCoverage::None || (coverage == FinerCoverage::Some && !ReadStoredSamples(address, samples)))
            return;
        FilterCoarserPage(layout, level, address.X, address.Z, window, coverage == FinerCoverage::All, samples);
        EncodePage(level, samples, encoded[i], unencoded[i]);
        remake[i] = HoldsPage(address, encoded[i], unencoded[i]) ? PageRemake::Unchanged : PageRemake::Changed;
    });

    // A page WritePage wrote is a new input to the level above, whatever this call made of it.
    for (const PageAddress& address : written)
        outChanged.push_back(GrownSamples(OwnedSamples(address, shape), apron, shape));
    // Written row by row, so the store's bytes do not depend on the workers.
    for (std::size_t i = 0; i < remade.size(); ++i)
    {
        if (remake[i] == PageRemake::Unchanged)
            m_PagesUnchanged.fetch_add(1);
        if (remake[i] != PageRemake::Changed)
            continue;
        if (!StorePage(remade[i], encoded[i], unencoded[i]))
            return false;
        m_PagesWritten.fetch_add(1);
        outChanged.push_back(StoredSamples(remade[i], apron, shape));
    }
    return true;
}

} // namespace GameEngine::PageStreaming
