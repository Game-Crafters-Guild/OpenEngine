#include "TerrainECS/TerrainPageFeature.h"

#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Core/CpuProfiler.h"
#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <algorithm>
#include <array>
#include <span>

namespace GameEngine::TerrainECS
{

namespace
{

constexpr std::size_t kPageBytes = static_cast<std::size_t>(PageStreaming::kPageSampleCount) * sizeof(float32);
// A surface upload's bytes start on a 16-byte boundary in the staging: a BC5 copy's buffer offset is a
// multiple of its 16-byte block, and an RG8 plane (33,800 bytes) breaks that alignment for the planes after it.
constexpr std::size_t kSurfaceStagingAlignment = PageStreaming::kBc5BlockBytes;
// The released snapshots a table keeps: the published, latched and committed sets hold the others.
constexpr std::size_t kMaxFreeSnapshots = 2u;

constexpr std::array<const char*, kSurfacePlanes.size()> kPlaneCacheNames = {
    "Terrain.SurfacePageCache.Splat", "Terrain.SurfacePageCache.Normal", "Terrain.SurfacePageCache.GrassControl",
    "Terrain.SurfacePageCache.Color"};

// The feature owns its cache textures: the device frees each one after the frames in flight.
void DestroyValidTextures(Rendering::IDevice& device, std::span<const Rendering::TextureHandle> textures)
{
    for (const Rendering::TextureHandle texture : textures)
        if (texture.IsValid())
            device.DestroyTexture(texture);
}

Rendering::TextureFormat PlaneTextureFormat(PageStreaming::PageFieldFormat format)
{
    switch (format)
    {
    case PageStreaming::PageFieldFormat::Bc5: return Rendering::TextureFormat::BC5_UNORM;
    case PageStreaming::PageFieldFormat::Rg8: return Rendering::TextureFormat::R8G8_UNORM;
    case PageStreaming::PageFieldFormat::Rgba8Srgb: return Rendering::TextureFormat::RGBA8_SRGB;
    default: return Rendering::TextureFormat::RGBA8_UNORM;
    }
}

// Moves `uploads` into `published`. An upload to a slot that `published` holds replaces the older one:
// each upload writes its slot for the slot's owner. `uploadOfSlot` gives each slot's index in `published`.
template <typename Upload>
void PublishNewestOfSlot(std::vector<Upload>& uploads, std::vector<Upload>& published,
                         FlatMap<uint32, uint32>& uploadOfSlot)
{
    for (Upload& upload : uploads)
    {
        if (const uint32* index = uploadOfSlot.Find(upload.Slot))
        {
            published[*index] = std::move(upload);
            continue;
        }
        uploadOfSlot.GetOrInsert(upload.Slot) = static_cast<uint32>(published.size());
        published.push_back(std::move(upload));
    }
    uploads.clear();
}

bool TerrainBelow(const PageChangeRect& a, const PageChangeRect& b)
{
    return a.Terrain < b.Terrain;
}

bool SameTerrain(const PageChangeRect& a, const PageChangeRect& b)
{
    return a.Terrain == b.Terrain;
}

// Makes `changes` one rect over the whole terrain for each terrain they name.
void WidenToWholeTerrains(std::vector<PageChangeRect>& changes)
{
    std::sort(changes.begin(), changes.end(), TerrainBelow);
    changes.erase(std::unique(changes.begin(), changes.end(), SameTerrain), changes.end());
    for (PageChangeRect& change : changes)
        change.UV = PageChangeRect{}.UV;
}

} // namespace

TerrainPageFeature::~TerrainPageFeature()
{
    if (!m_Device)
        return;
    for (const RetiringBuffer& retiring : m_Retiring)
        m_Device->DestroyBuffer(retiring.Buffer);
    m_TableRing.Release(m_Device);
    if (m_Staging.IsValid())
        m_Device->DestroyBuffer(m_Staging);
    std::array<Rendering::TextureHandle, kSurfacePlanes.size() + 1u> textures{m_Cache};
    for (std::size_t plane = 0; plane < kSurfacePlanes.size(); ++plane)
        textures[plane + 1u] = m_Planes[plane].Texture;
    DestroyValidTextures(*m_Device, textures);
}

void TerrainPageFeature::PublishTable(Table& table, const PackedPageTable* source, uint32 planeMask,
                                      bool hasHeightEdits)
{
    if (source == nullptr)
        return;
    table.HasHeightEdits = hasHeightEdits;
    if (table.Snapshot && table.Snapshot->Version() == source->Version())
        return;
    if (!table.Pool)
        table.Pool = std::make_shared<TablePool>();
    std::unique_ptr<PackedPageTable> snapshot;
    {
        std::lock_guard<std::mutex> lock(table.Pool->Mutex);
        if (!table.Pool->Free.empty())
        {
            snapshot = std::move(table.Pool->Free.back());
            table.Pool->Free.pop_back();
        }
    }
    if (!snapshot)
        snapshot = std::make_unique<PackedPageTable>();
    snapshot->CopyFrom(*source);
    table.Snapshot = std::shared_ptr<const PackedPageTable>(
        snapshot.release(), [pool = table.Pool](const PackedPageTable* released) { ReturnSnapshot(pool, released); });
    table.PlaneMask = planeMask;
}

void TerrainPageFeature::ReturnSnapshot(const std::shared_ptr<TablePool>& pool, const PackedPageTable* snapshot)
{
    // Publish made the snapshot non-const; only the published sets see it as const.
    std::unique_ptr<PackedPageTable> owned(const_cast<PackedPageTable*>(snapshot));
    std::lock_guard<std::mutex> lock(pool->Mutex);
    if (pool->Free.size() < kMaxFreeSnapshots)
        pool->Free.push_back(std::move(owned));
}

void TerrainPageFeature::ForgetUnpaged(TableMap& tables, std::span<const uint32> paged)
{
    tables.EraseIf([paged](uint32 terrain, const Table&)
                   { return std::find(paged.begin(), paged.end(), terrain) == paged.end(); });
}

void TerrainPageFeature::Publish(TerrainPages& pages)
{
    pages.PagedTerrains(m_HeightPagedTerrains);
    TerrainSurfacePages& surface = pages.Surface();
    surface.PagedTerrains(m_SurfacePagedTerrains);
    if (m_ReportRequested.exchange(false, std::memory_order_acq_rel))
        PublishTableHashes(pages, m_HeightPagedTerrains);
    GE_CPU_PROFILE_SCOPE("Terrain.PageTable.Publish");
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_CacheDim = pages.Geometry().CacheDim;
    m_SurfaceSlotsPerRow = surface.Geometry().SlotsPerRow;
    PublishNewestOfSlot(pages.Uploads(), m_PublishedUploads, m_PublishedUploadOfSlot);
    PublishNewestOfSlot(surface.Uploads(), m_PublishedSurfaceUploads, m_PublishedSurfaceUploadOfSlot);
    // Rects that no latch took (no view rendered): the terrains they name change as a whole.
    const bool unlatchedChanges = !m_PublishedChanges.empty();
    m_PublishedChanges.insert(m_PublishedChanges.end(), pages.ChangeRects().begin(), pages.ChangeRects().end());
    pages.ChangeRects().clear();
    m_PublishedChanges.insert(m_PublishedChanges.end(), surface.ChangeRects().begin(), surface.ChangeRects().end());
    surface.ChangeRects().clear();
    if (unlatchedChanges)
        WidenToWholeTerrains(m_PublishedChanges);
    ForgetUnpaged(m_PublishedTables.Height, m_HeightPagedTerrains);
    ForgetUnpaged(m_PublishedTables.Surface, m_SurfacePagedTerrains);
    for (uint32 terrain : m_HeightPagedTerrains)
        PublishTable(m_PublishedTables.Height.GetOrInsert(terrain), pages.PackedTable(terrain), 0u,
                     pages.HasHeightEdits(terrain));
    for (uint32 terrain : m_SurfacePagedTerrains)
    {
        uint32 planeMask = 0;
        const PackedPageTable* table = surface.PackedTable(terrain, planeMask);
        PublishTable(m_PublishedTables.Surface.GetOrInsert(terrain), table, planeMask, false);
    }
}

void TerrainPageFeature::Latch(Rendering::IDevice& device, uint64 rgFrame, std::optional<uint32> drawnTerrain)
{
    if (rgFrame == m_LatchedFrame)
        return;
    m_LatchedFrame = rgFrame;
    m_DrawnTerrain = drawnTerrain;
    if (m_Device != &device)
        m_TableRingCeilingBytes = device.GetCapabilities().maxStorageBufferBindingSize;
    m_Device = &device;
    m_CacheReadable = m_Cache.IsValid() && m_CacheCleared;
    for (PlaneCache& plane : m_Planes)
        plane.Readable = plane.Texture.IsValid() && plane.Written;

    const uint64 retireAfter = static_cast<uint64>(device.GetFramesInFlight()) + 1u;
    std::erase_if(m_Retiring, [&](const RetiringBuffer& retiring) {
        if (rgFrame < retiring.Frame + retireAfter)
            return false;
        device.DestroyBuffer(retiring.Buffer);
        return true;
    });

    bool newUploads = false;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        newUploads = !m_PublishedUploads.empty() || !m_PublishedSurfaceUploads.empty();
        for (HeightPageUpload& upload : m_PublishedUploads)
            m_LatchedUploads.push_back(std::move(upload));
        m_PublishedUploads.clear();
        m_PublishedUploadOfSlot.Clear();
        for (SurfacePageUpload& upload : m_PublishedSurfaceUploads)
            m_LatchedSurfaceUploads.push_back(std::move(upload));
        m_PublishedSurfaceUploads.clear();
        m_PublishedSurfaceUploadOfSlot.Clear();
        m_LatchedTables = m_PublishedTables; // one shared pointer per paged terrain and field
        m_LatchedChanges.insert(m_LatchedChanges.end(), m_PublishedChanges.begin(), m_PublishedChanges.end());
        m_PublishedChanges.clear();
        m_LatchedCacheDim = m_CacheDim;
        m_LatchedSurfaceSlotsPerRow = m_SurfaceSlotsPerRow;
    }
    // The field changed its slots (a planet came or went): its tables are empty, so no slot of the
    // old textures is read. The device frees them after the frames in flight.
    for (PlaneCache& plane : m_Planes)
        if (plane.Texture.IsValid() && plane.SlotsPerRow != m_LatchedSurfaceSlotsPerRow)
        {
            DestroyValidTextures(device, std::span(&plane.Texture, 1));
            plane = PlaneCache{};
        }
    if (m_LatchedUploads.empty() && m_LatchedSurfaceUploads.empty())
    {
        CommitTables();
        return;
    }
    if (newUploads || !m_Staging.IsValid())
        StageUploads();
}

void TerrainPageFeature::StageUploads()
{
    RetireStaging();
    EnsureCache();
    EnsurePlaneCaches();
    if (!m_LatchedUploads.empty() && !m_Cache.IsValid())
        return;
    std::size_t bytes = m_LatchedUploads.size() * kPageBytes;
    m_SurfaceStagingOffsets.clear();
    for (const SurfacePageUpload& upload : m_LatchedSurfaceUploads)
    {
        bytes = (bytes + kSurfaceStagingAlignment - 1u) / kSurfaceStagingAlignment * kSurfaceStagingAlignment;
        m_SurfaceStagingOffsets.push_back(bytes);
        bytes += upload.Bytes.size();
    }
    m_Staging = m_Device->CreateUploadBuffer(bytes, "Terrain.PageStaging");
    if (!m_Staging.IsValid())
    {
        Logger::Log::Warning("Terrain pages: no staging for {} height and {} surface page uploads ({} bytes); the page "
                             "tables keep their last uploaded state and the uploads retry next frame",
                             m_LatchedUploads.size(), m_LatchedSurfaceUploads.size(), bytes);
        return;
    }
    for (std::size_t i = 0; i < m_LatchedUploads.size(); ++i)
        m_Device->UpdateBuffer(m_Staging, i * kPageBytes, kPageBytes, m_LatchedUploads[i].Bytes.data());
    for (std::size_t i = 0; i < m_LatchedSurfaceUploads.size(); ++i)
    {
        const std::vector<uint8>& payload = m_LatchedSurfaceUploads[i].Bytes;
        m_Device->UpdateBuffer(m_Staging, m_SurfaceStagingOffsets[i], payload.size(), payload.data());
    }
}

void TerrainPageFeature::RetireStaging()
{
    if (m_Staging.IsValid())
        m_Retiring.push_back({m_Staging, m_LatchedFrame});
    m_Staging = {};
}

TerrainPageTableRing::Slot TerrainPageFeature::BindTableRing(uint32 terrain, uint32 generation)
{
    const PackedPageTable* height = FindTable(m_CommittedTables.Height, terrain);
    if (m_Device == nullptr || height == nullptr)
        return {};
    const PackedPageTable* surface = FindTable(m_CommittedTables.Surface, terrain);
    return m_TableRing.Bind(*m_Device, TerrainPageTableRing::Key{terrain, generation}, *height, surface,
                            m_Device->GetFrameIndex());
}

void TerrainPageFeature::RequestTableReport()
{
    m_ReportRequested.store(true, std::memory_order_release);
}

bool TerrainPageFeature::LastTableReport(TableReport& out) const
{
    std::lock_guard<std::mutex> lock(m_ReportMutex);
    if (m_HasReport)
        out = m_LastReport;
    return m_HasReport;
}

void TerrainPageFeature::PublishTableHashes(const TerrainPages& pages, std::span<const uint32> paged)
{
    GE_CPU_PROFILE_SCOPE("Terrain.PageTable.ReportHashes");
    std::vector<PublishedTable> hashes;
    for (const uint32 terrain : paged)
        if (const PackedPageTable* table = pages.PackedTable(terrain))
            hashes.push_back(PublishedTable{terrain, table->Version(), static_cast<uint32>(table->Words().size()),
                                       pages.WholeTableHash(terrain)});
    std::lock_guard<std::mutex> lock(m_ReportMutex);
    m_PublishedTableHashes = std::move(hashes);
    m_TableHashesPublished = true;
}

void TerrainPageFeature::DeclareTableReport(Rendering::RenderGraph::RGFrame& frame)
{
    if (m_Device == nullptr)
        return;
    CompleteTableReport();
    if (m_ReportCopy.Step != ReportCopy::Stage::None)
        return;
    {
        std::lock_guard<std::mutex> lock(m_ReportMutex);
        if (!m_TableHashesPublished)
            return;
        m_ReportCopy.Tables = std::move(m_PublishedTableHashes);
        m_PublishedTableHashes.clear();
        m_TableHashesPublished = false;
    }
    m_ReportCopy.Step = ReportCopy::Stage::Declared;
    m_ReportCopy.FrameKey = &frame;
    m_ReportCopy.Frame = frame.FrameIndex();
    // The copy reads the slot that this frame binds; the slot's state is taken at the submit (SealSlotCopy).
    frame.AddPass(
        "Terrain.PageTableRing.Report", static_cast<int32_t>(Rendering::PassPhase::kFinalize),
        [](Rendering::RenderGraph::RGPassBuilder& p) { p.PreventCulling(); },
        [this](Rendering::RenderGraph::RGContext& ctx)
        {
            if (ctx.Cmd != nullptr)
                m_ReportCopy.Recorded = m_TableRing.RecordSlotCopy(*m_Device, *ctx.Cmd, m_Device->GetFrameIndex());
        });
}

void TerrainPageFeature::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                            const Rendering::IDevice::GpuSyncToken& token)
{
    if (m_ReportCopy.Step != ReportCopy::Stage::Declared || m_ReportCopy.FrameKey != &frame)
        return;
    // A frame begun again before its submit never recorded the copy.
    if (m_ReportCopy.Frame != frame.FrameIndex() || !m_ReportCopy.Recorded || !m_TableRing.SealSlotCopy())
    {
        m_ReportCopy = {};
        return;
    }
    m_ReportCopy.Token = token;
    m_ReportCopy.Step = ReportCopy::Stage::Sealed;
}

void TerrainPageFeature::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    if (m_ReportCopy.Step == ReportCopy::Stage::Declared && m_ReportCopy.FrameKey == &frame)
        m_ReportCopy = {};
}

void TerrainPageFeature::CompleteTableReport()
{
    if (m_ReportCopy.Step != ReportCopy::Stage::Sealed ||
        m_Device->QueryGpuSyncToken(m_ReportCopy.Token) != Rendering::IDevice::GpuSyncStatus::Complete)
        return;
    GE_CPU_PROFILE_SCOPE("Terrain.PageTable.ReportRead");
    TableReport report;
    report.Frame = m_ReportCopy.Frame;
    report.Tables = std::move(m_ReportCopy.Tables);
    const bool read = m_TableRing.ReadSlotCopy(*m_Device, report.Slot);
    m_ReportCopy = {};
    if (!read)
        return;
    std::lock_guard<std::mutex> lock(m_ReportMutex);
    m_LastReport = std::move(report);
    m_HasReport = true;
}

void TerrainPageFeature::CommitLatch()
{
    if (!m_Staging.IsValid())
        return;
    CommitTables();
}

void TerrainPageFeature::CommitTables()
{
    m_CommittedTables = m_LatchedTables;
    ReserveTableRing();
    CommitChanges();
}

uint32 TerrainPageFeature::RingWords(uint32 terrain) const
{
    const PackedPageTable* height = FindTable(m_CommittedTables.Height, terrain);
    if (height == nullptr)
        return 0u;
    const PackedPageTable* surface = FindTable(m_CommittedTables.Surface, terrain);
    return static_cast<uint32>(height->Words().size() + (surface != nullptr ? surface->Words().size() : 0u));
}

void TerrainPageFeature::ReserveTableRing()
{
    // Only the drawn terrain binds a slot, so no other terrain's tables size the ring.
    const uint32 words = m_DrawnTerrain ? RingWords(*m_DrawnTerrain) : 0u;
    if (words == 0u || m_TableRing.Holds(words))
    {
        m_RingRefusal = {};
        return;
    }
    const bool sameRefusal = m_RingRefusal.Words == words && m_RingRefusal.CeilingBytes == m_TableRingCeilingBytes;
    if (sameRefusal && m_LatchedFrame - m_RingRefusal.Frame < kRingRetryFrames)
        return;
    Rendering::BufferHandle retired;
    const bool reserved = m_TableRing.Reserve(*m_Device, words, m_TableRingCeilingBytes, retired);
    if (retired.IsValid())
        m_Retiring.push_back({retired, m_LatchedFrame});
    m_RingRefusal = reserved ? RingRefusal{} : RingRefusal{words, m_TableRingCeilingBytes, m_LatchedFrame};
}

void TerrainPageFeature::CommitChanges()
{
    if (m_LatchedChanges.empty())
        return;
    ++m_ChangeSerial;
    for (const PageChangeRect& rect : m_LatchedChanges)
    {
        std::vector<uint64>& grid = m_ChangeGrids.GetOrInsert(rect.Terrain);
        grid.resize(static_cast<std::size_t>(kChangeGridCells) * kChangeGridCells, 0u);
        const Mathematics::RectInt cells = rect.UV.UnitGridCells(kChangeGridCells);
        for (int32_t z = cells.Y; z < cells.Bottom(); ++z)
        {
            const int32_t row = z * static_cast<int32_t>(kChangeGridCells);
            std::fill_n(grid.begin() + row + cells.X, cells.Width, m_ChangeSerial);
        }
    }
    m_LatchedChanges.clear();
}

uint64 TerrainPageFeature::ChangeSerialOver(uint32 terrain, const Mathematics::Rect& uv) const
{
    const std::vector<uint64>* grid = m_ChangeGrids.Find(terrain);
    if (grid == nullptr)
        return 0u;
    const Mathematics::RectInt cells = uv.UnitGridCells(kChangeGridCells);
    uint64 latest = 0;
    for (int32_t z = cells.Y; z < cells.Bottom(); ++z)
    {
        const int32_t row = z * static_cast<int32_t>(kChangeGridCells);
        for (int32_t x = cells.X; x < cells.Right(); ++x)
            latest = std::max(latest, (*grid)[static_cast<std::size_t>(row + x)]);
    }
    return latest;
}

void TerrainPageFeature::EnsureCache()
{
    if (m_Cache.IsValid() || m_LatchedCacheDim == 0)
        return;
    m_Cache = CreateCacheTexture(m_LatchedCacheDim, Rendering::TextureFormat::R32_FLOAT, "Terrain.HeightPageCache");
    m_CacheCleared = false;
    m_CacheReadable = false;
}

void TerrainPageFeature::EnsurePlaneCaches()
{
    uint32 planes = 0;
    for (const SurfacePageUpload& upload : m_LatchedSurfaceUploads)
        planes |= upload.PlaneMask;
    const uint32 slotsPerRow = m_LatchedSurfaceSlotsPerRow;
    for (std::size_t plane = 0; plane < kSurfacePlanes.size(); ++plane)
    {
        if (m_Planes[plane].Texture.IsValid() || ((planes >> plane) & 1u) == 0u || slotsPerRow == 0)
            continue;
        const PageStreaming::PageFieldFormat format = SurfacePlaneFormat(kSurfacePlanes[plane]);
        const uint32 dim = slotsPerRow * PageStreaming::PageStrideTexels(format);
        m_Planes[plane] =
            PlaneCache{CreateCacheTexture(dim, PlaneTextureFormat(format), kPlaneCacheNames[plane]), slotsPerRow};
        if (!m_Planes[plane].Texture.IsValid())
            Logger::Log::Warning("Terrain pages: the {} surface page cache ({} x {}) was not created; the plane's "
                                 "pages do not upload",
                                 SurfacePlaneName(kSurfacePlanes[plane]), dim, dim);
    }
}

Rendering::TextureHandle TerrainPageFeature::CreateCacheTexture(uint32 dim, Rendering::TextureFormat format,
                                                                const char* name)
{
    Rendering::TextureDesc desc{};
    desc.width = dim;
    desc.height = dim;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource) |
                 static_cast<uint32_t>(Rendering::TextureUsage::TransferDst);
    desc.persistent = true;
    desc.debugName = name;
    return m_Device->CreateTexture(desc);
}

void TerrainPageFeature::EndCopies(Rendering::CommandList& cl, Rendering::TextureHandle texture)
{
    cl.Barrier(Rendering::ResourceBarrier::CreateTextureBarrier(texture, Rendering::ResourceState::CopyDest,
                                                                Rendering::ResourceState::ShaderResource));
}

void TerrainPageFeature::FlushSurfaceUploads(Rendering::CommandList& cl)
{
    const uint32 slotsPerRow = m_LatchedSurfaceSlotsPerRow;
    std::array<bool, kSurfacePlanes.size()> copied{};
    for (std::size_t i = 0; i < m_LatchedSurfaceUploads.size(); ++i)
    {
        const SurfacePageUpload& upload = m_LatchedSurfaceUploads[i];
        std::size_t offset = m_SurfaceStagingOffsets[i];
        for (std::size_t plane = 0; plane < kSurfacePlanes.size(); ++plane)
        {
            if (((upload.PlaneMask >> plane) & 1u) == 0u)
                continue;
            const PageStreaming::PageFieldFormat format = SurfacePlaneFormat(kSurfacePlanes[plane]);
            const uint32 stride = PageStreaming::PageStrideTexels(format);
            const PlaneCache& cache = m_Planes[plane];
            if (cache.Texture.IsValid())
            {
                // The first copy into a new texture discards it: no slot is read before its own upload.
                const Rendering::ResourceState resting =
                    cache.Written ? Rendering::ResourceState::ShaderResource : Rendering::ResourceState::Undefined;
                cl.CopyBufferToTextureSubresource(m_Staging, cache.Texture, 0, 0, stride, stride, offset, 0, 1, 0,
                                                  (upload.Slot % slotsPerRow) * stride,
                                                  (upload.Slot / slotsPerRow) * stride, resting);
                copied[plane] = true;
            }
            offset += PageStreaming::PagePayloadBytes(format);
        }
    }
    for (std::size_t plane = 0; plane < kSurfacePlanes.size(); ++plane)
    {
        if (!copied[plane])
            continue;
        EndCopies(cl, m_Planes[plane].Texture);
        m_Planes[plane].Written = true;
    }
    m_LatchedSurfaceUploads.clear();
    m_SurfaceStagingOffsets.clear();
}

void TerrainPageFeature::FlushUploads(Rendering::CommandList& cl)
{
    if (!m_Staging.IsValid())
        return;
    FlushSurfaceUploads(cl);
    if (!m_Cache.IsValid() || m_LatchedUploads.empty())
    {
        RetireStaging();
        return;
    }
    Rendering::ResourceState resting = Rendering::ResourceState::ShaderResource;
    if (!m_CacheCleared)
    {
        cl.ClearColorImageSubresource(m_Cache, 0, 0, ColorLinear(0.0f, 0.0f, 0.0f, 0.0f));
        resting = Rendering::ResourceState::CopyDest;
        m_CacheCleared = true;
    }

    const uint32 slotsPerRow = m_LatchedCacheDim / PageStreaming::kPageStrideSamples;
    for (std::size_t i = 0; i < m_LatchedUploads.size(); ++i)
    {
        const uint32 slot = m_LatchedUploads[i].Slot;
        cl.CopyBufferToTextureSubresource(m_Staging, m_Cache, 0, 0, PageStreaming::kPageStrideSamples,
                                          PageStreaming::kPageStrideSamples, i * kPageBytes,
                                          PageStreaming::kPageStrideSamples * sizeof(float32), 1, 0,
                                          (slot % slotsPerRow) * PageStreaming::kPageStrideSamples,
                                          (slot / slotsPerRow) * PageStreaming::kPageStrideSamples, resting);
        resting = Rendering::ResourceState::CopyDest;
    }
    EndCopies(cl, m_Cache);
    RetireStaging();
    m_LatchedUploads.clear();
}

const PackedPageTable* TerrainPageFeature::FindTable(const TableMap& tables, uint32 terrain)
{
    const Table* table = tables.Find(terrain);
    if (table == nullptr || !table->Snapshot || table->Snapshot->Words().empty())
        return nullptr;
    return table->Snapshot.get();
}

bool TerrainPageFeature::LatchedTable(uint32 terrain, std::span<const uint32>& words, uint64& version) const
{
    const PackedPageTable* table = FindTable(m_CommittedTables.Height, terrain);
    if (table == nullptr || !m_TableRing.Holds(RingWords(terrain)))
        return false;
    words = table->Words();
    version = table->Version();
    return true;
}

bool TerrainPageFeature::HasCommittedHeightEdits(uint32 terrain) const
{
    const Table* table = m_CommittedTables.Height.Find(terrain);
    if (table == nullptr || !table->Snapshot || table->Snapshot->Words().empty() ||
        !m_TableRing.Holds(RingWords(terrain)))
        return false;
    return table->HasHeightEdits;
}

bool TerrainPageFeature::LatchedSurfaceTable(uint32 terrain, std::span<const uint32>& words, uint64& version) const
{
    const PackedPageTable* table = FindTable(m_CommittedTables.Surface, terrain);
    if (table == nullptr || !m_TableRing.Holds(RingWords(terrain)))
        return false;
    words = table->Words();
    version = table->Version();
    return true;
}

Rendering::TextureHandle TerrainPageFeature::SurfacePlaneTexture(uint32 terrain,
                                                                 PageStreaming::PageFieldKind plane) const
{
    const Table* table = m_CommittedTables.Surface.Find(terrain);
    if (table == nullptr)
        return {};
    for (std::size_t index = 0; index < kSurfacePlanes.size(); ++index)
    {
        if (kSurfacePlanes[index] != plane)
            continue;
        const bool terrainHasPlane = ((table->PlaneMask >> index) & 1u) != 0u;
        return terrainHasPlane && m_Planes[index].Readable ? m_Planes[index].Texture : Rendering::TextureHandle{};
    }
    return {};
}

void TerrainPageFeature::OnDeviceRebuilt(Rendering::IDevice* device)
{
    // Every handle died with the old device: forget them without destroying them.
    m_Device = device;
    m_TableRingCeilingBytes = device != nullptr ? device->GetCapabilities().maxStorageBufferBindingSize : 0u;
    m_RingRefusal = {};
    m_Cache = {};
    m_CacheCleared = false;
    m_CacheReadable = false;
    m_Staging = {};
    m_Retiring.clear();
    m_TableRing.Release(nullptr);
    m_ReportCopy = {};
    m_Planes = {};
    m_LatchedUploads.clear();
    m_LatchedSurfaceUploads.clear();
    m_SurfaceStagingOffsets.clear();
    m_LatchedTables = {};
    m_CommittedTables = {};
    m_LatchedChanges.clear();
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_PublishedUploads.clear();
        m_PublishedUploadOfSlot.Clear();
        m_PublishedSurfaceUploads.clear();
        m_PublishedSurfaceUploadOfSlot.Clear();
        m_PublishedChanges.clear();
    }
    m_DeviceEpoch.fetch_add(1, std::memory_order_acq_rel);
}

} // namespace GameEngine::TerrainECS
