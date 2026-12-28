#include "TerrainECS/HeightPageStoreLoader.h"

#include "TerrainECS/RawHeightmap.h"
#include "PageStreaming/Height/HeightPageCooker.h"
#include "PageStreaming/Height/HeightStoreCache.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "PageStreaming/TerrainPageContainer.h"
#include "Core/Engine.h"
#include "Assets/AssetManager.h"
#include "FileSystem/Content/ContentSources.h"
#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <system_error>

namespace GameEngine::TerrainECS
{

namespace
{

// How many cooks run at once: each cook already spreads its pyramid over every worker of the pool.
constexpr uint32 kCooksAtOnce = 1;

// What a cook job needs, resolved on the main thread.
struct CookJob
{
    GUID Asset;
    uint64 ContentVersion = 0;
    std::filesystem::path Source;
    uint32 SamplesX = 0;
    uint32 SamplesZ = 0;
    std::filesystem::path CacheDirectory;
};

// Cooks (or finds) the store of `job`, opens it and hands it over; a cook that fails hands over no reader. Logs the
// start and the end with the store's size and the time taken; reports its rows to `progress`.
void CookStore(const CookJob& job, const std::shared_ptr<std::atomic<bool>>& cancel,
               const std::shared_ptr<std::mutex>& mutex,
               const std::shared_ptr<std::vector<HeightPageStoreLoader::Cooked>>& out,
               const std::shared_ptr<PageStreaming::HeightCookProgress>& progress)
{
    const std::string name = PathToNativeUtf8(job.Source.filename());
    Logger::Log::Info("Terrain pages: preparing the height store of {} ({} x {} samples)", name, job.SamplesX,
                      job.SamplesZ);
    const auto start = std::chrono::steady_clock::now();
    const PageStreaming::HeightStoreCache cache(job.CacheDirectory);
    const PageStreaming::HeightStoreCache::Result result =
        cache.Ensure(job.Asset, job.Source, job.SamplesX, job.SamplesZ, &EngineCore::GetInstance().GetJobSystem(),
                     nullptr, cancel.get(), progress.get());
    const float64 seconds = std::chrono::duration<float64>(std::chrono::steady_clock::now() - start).count();
    if (cancel->load())
        return;
    auto reader = std::make_shared<PageStreaming::PageStoreReader>();
    if (const std::string error = result.Error.empty()
                                      ? reader->Open(result.Store, PageStreaming::PageFieldKind::Height)
                                      : result.Error;
        !error.empty())
    {
        Logger::Log::Warning("Terrain pages: {} has no height store, so the terrain draws from pages of its decoded heightmap: {}",
                             name, error);
        std::lock_guard<std::mutex> lock(*mutex);
        out->push_back({job.Asset, job.ContentVersion, nullptr});
        return;
    }
    std::error_code ec;
    const uintmax_t bytes = std::filesystem::file_size(result.Store, ec);
    Logger::Log::Info("Terrain pages: the height store of {} is ready ({} in {:.1f} s, {:.1f} MiB)", name,
                      result.Cooked ? "cooked" : "found", seconds,
                      ec ? 0.0 : static_cast<float64>(bytes) / (1024.0 * 1024.0));
    std::lock_guard<std::mutex> lock(*mutex);
    out->push_back({job.Asset, job.ContentVersion, std::move(reader)});
}

// The heightmap file and its decode grid, as the terrain decodes it (raw files only: a PNG
// heightmap is a texture asset and pages its decoded samples). Empty source when it has none.
CookJob ResolveCookJob(const GUID& asset, uint64 contentVersion)
{
    CookJob job;
    job.Asset = asset;
    job.ContentVersion = contentVersion;
    auto& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return job;
    AssetMetadata meta{};
    const AssetRegistry& registry = engine.GetAssetManager().GetRegistry();
    if (!registry.TryGetAssetMetadata(asset, meta) || meta.Path.empty())
        return job;
    const std::string ext = LowerCaseExtension(meta.Path);
    if (ext != ".r16" && ext != ".r32")
        return job;
    RawHeightmapLayout declared;
    RawHeightmapLayout grid;
    if (!ResolveDeclaredRawHeightmapLayout(ReadRawHeightmapSettings(registry, meta.Path), declared).empty() ||
        !ResolveRawHeightmapFileLayout(meta.Path, declared.Width, declared.Height, grid).empty())
        return job;
    job.Source = meta.Path;
    job.SamplesX = grid.Width;
    job.SamplesZ = grid.Height;
    return job;
}

} // namespace

HeightPageStoreLoader::HeightPageStoreLoader() = default;

HeightPageStoreLoader::~HeightPageStoreLoader()
{
    StopCooks();
}

void HeightPageStoreLoader::StopCooks()
{
    for (auto& [asset, entry] : m_Entries)
        StopCook(entry);
    m_Entries.Clear();
    std::lock_guard<std::mutex> lock(*m_CookedMutex);
    m_Cooked->clear();
}

void HeightPageStoreLoader::SetLocation(HeightPageStoreLocation location)
{
    StopCooks();
    m_Location = std::move(location);
}

void HeightPageStoreLoader::StartCook(const GUID& asset, Entry& entry)
{
    CookJob job = ResolveCookJob(asset, entry.ContentVersion);
    if (job.Source.empty())
    {
        entry.Failed = true;
        return;
    }
    job.CacheDirectory = m_Location.CacheDirectory;
    entry.Progress = std::make_shared<PageStreaming::HeightCookProgress>();
    if (!m_CookChannel)
        m_CookChannel = std::make_unique<JobSystem::JobChannel>(
            EngineCore::GetInstance().GetJobSystem(),
            JobSystem::JobChannelDesc{.Name = "Terrain height cook", .MaxRunning = kCooksAtOnce});
    entry.Cook = m_CookChannel->Submit(
        [job = std::move(job), cancel = entry.Cancel, mutex = m_CookedMutex, out = m_Cooked,
         progress = entry.Progress] { CookStore(job, cancel, mutex, out, progress); });
}

void HeightPageStoreLoader::StopCook(Entry& entry)
{
    // A queued cook never starts; a running one sees its cancel flag and ends.
    entry.Cancel->store(true);
    if (!entry.Cook.IsValid())
        return;
    entry.Cook.Cancel();
    entry.Cook.Wait();
}

void HeightPageStoreLoader::OpenPackaged(const GUID& asset, Entry& entry) const
{
    // The export names the file by the GUID of the manifest. A scene from before a rename has another one.
    EngineCore& engine = EngineCore::GetInstance();
    const GUID shipped =
        engine.IsInitialized() ? engine.GetAssetManager().GetRegistry().ResolveGuid(asset) : asset;
    const std::filesystem::path container = m_Location.PackagedDirectory / (shipped.ToString() + ".geterrain");
    if (!FileSystem::ContentOrDiskHasFile(container))
    {
        entry.Failed = true;
        Logger::Log::Info("Terrain pages: no packaged height store for {}, so the terrain draws from pages of its decoded heightmap",
                          asset.ToString());
        return;
    }
    auto reader = std::make_shared<PageStreaming::PageStoreReader>();
    if (const std::string error =
            PageStreaming::OpenTerrainContainerField(container, PageStreaming::PageFieldKind::Height, *reader);
        !error.empty())
    {
        entry.Failed = true;
        Logger::Log::Warning("Terrain pages: {} cannot be read, so the terrain draws from pages of its decoded heightmap: {}",
                             PathToNativeUtf8(container), error);
        return;
    }
    entry.Reader = std::move(reader);
}

void HeightPageStoreLoader::AdoptCooked()
{
    std::lock_guard<std::mutex> lock(*m_CookedMutex);
    for (Cooked& cooked : *m_Cooked)
    {
        Entry* entry = m_Entries.Find(cooked.Asset);
        if (!entry || entry->ContentVersion != cooked.ContentVersion)
            continue;
        entry->Failed = cooked.Reader == nullptr;
        entry->Reader = std::move(cooked.Reader);
    }
    m_Cooked->clear();
}

std::shared_ptr<const PageStreaming::PageStoreReader> HeightPageStoreLoader::Store(const GUID& asset,
                                                                                    uint64 contentVersion,
                                                                                    std::string_view terrain)
{
    AdoptCooked();
    const std::size_t entriesBefore = m_Entries.Size();
    Entry& entry = m_Entries.GetOrInsert(asset);
    bool inserted = m_Entries.Size() != entriesBefore;
    if (!inserted && entry.ContentVersion != contentVersion)
    {
        // The heightmap changed: drop its store and prepare the new one.
        StopCook(entry); // one cook per asset at a time (HeightStoreCache)
        entry = Entry{};
        inserted = true;
    }
    if (inserted)
    {
        entry.ContentVersion = contentVersion;
        entry.Terrain = terrain;
        if (!m_Location.PackagedDirectory.empty())
            OpenPackaged(asset, entry);
        else if (!m_Location.CacheDirectory.empty())
            StartCook(asset, entry);
        else
            entry.Failed = true;
    }
    return entry.Reader;
}

bool HeightPageStoreLoader::NeverOpensStore(const GUID& asset) const
{
    const Entry* entry = m_Entries.Find(asset);
    return entry && entry->Failed;
}

bool HeightPageStoreLoader::IsCooking(const GUID& asset) const
{
    const Entry* entry = m_Entries.Find(asset);
    return entry && entry->Cook.IsValid() && !entry->Cook.IsDone();
}

void HeightPageStoreLoader::CookStatuses(std::vector<CookStatus>& out) const
{
    out.clear();
    for (const auto& [asset, entry] : m_Entries)
    {
        if (!entry.Cook.IsValid() || entry.Cook.IsDone())
            continue;
        const uint64 total = entry.Progress->RowsTotal.load();
        const float32 fraction =
            total == 0 ? 0.0f : static_cast<float32>(entry.Progress->RowsDone.load()) / static_cast<float32>(total);
        out.push_back({entry.Terrain, std::min(fraction, 1.0f)});
    }
    std::sort(out.begin(), out.end(),
              [](const CookStatus& a, const CookStatus& b) { return a.Terrain < b.Terrain; });
}

} // namespace GameEngine::TerrainECS
