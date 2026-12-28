#include "DebugServer/MemoryDebugHandlers.h"

#include "Core/Application.h"
#include "Core/Engine.h"
#include "DebugServer/EditorDebugServer.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/GITerrainBlasRings.h"
#include "Engine/Rendering/GITraceSceneService.h"
#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/GIWorldRadianceCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Memory/StatsSnapshot.h"
#include "Platform/Thread.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <cstdio>
#include <unistd.h>
#endif

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

const char* KindName(Memory::StatsKind kind)
{
    switch (kind)
    {
    case Memory::StatsKind::TrackedBytes:
        return "TrackedBytes";
    case Memory::StatsKind::Arena:
        return "Arena";
    case Memory::StatsKind::Scratch:
        return "Scratch";
    case Memory::StatsKind::FrameMemory:
        return "FrameMemory";
    case Memory::StatsKind::ObjectPool:
        return "ObjectPool";
    case Memory::StatsKind::RangeAllocator:
        return "RangeAllocator";
    }
    return "Unknown";
}

// The bytes of this process resident in physical memory now (not the peak).
std::optional<std::uint64_t> ProcessResidentBytes()
{
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return static_cast<std::uint64_t>(counters.WorkingSetSize);
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) ==
        KERN_SUCCESS)
        return static_cast<std::uint64_t>(info.resident_size);
#elif defined(__linux__)
    if (std::FILE* file = std::fopen("/proc/self/statm", "r"))
    {
        unsigned long long totalPages = 0;
        unsigned long long residentPages = 0;
        const int read = std::fscanf(file, "%llu %llu", &totalPages, &residentPages);
        std::fclose(file);
        if (read == 2)
            return static_cast<std::uint64_t>(residentPages) * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
    }
#endif
    return std::nullopt;
}

json BuildRaySceneMemoryJson()
{
    uint64_t blasPoolBytes = 0;
    uint32_t liveBlasCount = 0;
    uint64_t tlasBytes = 0;
    uint64_t buildScratchBytes = 0;
    uint64_t meshGeometryTableBytes = 0;
    uint64_t softwareSceneBytes = 0;
    uint64_t terrainBlasBytes = 0;
    uint32_t terrainBlasCount = 0;
    uint64_t terrainStagingBytes = 0;
    uint32_t giStaticCount = 0;
    uint32_t giMoverCount = 0;
    uint32_t giChangeBoxCount = 0;
    uint64_t giMaterialAtlasBytes = 0;
    uint64_t giLightGridBytes = 0;
    uint64_t giRadianceCacheBytes = 0;
    uint64_t giRadianceCachePerWorldBytes = 0;
    uint64_t giWorldCacheTotalBytes = 0;
    const bool giCacheEnabled = Engine::Renderer::GIWorldRadianceCache::IsEnabled();
    const char* giCacheTier = "Inactive";
    uint32_t giCacheCapacity = 0;
    uint32_t giCacheLiveCells = 0;
    uint32_t giCachePendingSplits = 0;
    uint32_t giCacheSiblingCount = 0;
    float giCacheLoadFactor = 0.0f;
    float giCacheUpdatePeriodFrames = 0.0f;

    if (const Engine::Renderer::RenderServices* rs = EngineCore::GetInstance().GetRenderServices())
    {
        const auto* giTraceScene = rs->GetFeature<Engine::Renderer::GITraceSceneService>();
        const auto* giTerrainBlas = rs->GetFeature<Engine::Renderer::GITerrainBlasRings>();
        const auto* ddgi = rs->GetFeature<Engine::Renderer::DDGIProbeFeature>();
        const auto* giLightGrid = rs->GetFeature<Engine::Renderer::GIWorldLightGrid>();
        const auto* giRadianceCache = rs->GetFeature<Engine::Renderer::GIWorldRadianceCache>();
        const Engine::Renderer::SceneAccelerationStructureService* sceneAS =
            (giTraceScene && giTraceScene->GetSceneAS()) ? giTraceScene->GetSceneAS()
                                                         : (ddgi ? ddgi->GetSceneAS() : nullptr);
        if (sceneAS)
        {
            const Engine::Renderer::SceneAccelerationStructureService::RaySceneMemoryStats stats =
                sceneAS->GetMemoryStats();
            blasPoolBytes = stats.BlasPoolBytes;
            liveBlasCount = stats.LiveBlasCount;
            tlasBytes = stats.TlasBytes;
            buildScratchBytes = stats.BuildScratchBytes;
            meshGeometryTableBytes = stats.MeshGeometryTableBytes;
        }
        if (ddgi)
        {
            softwareSceneBytes = ddgi->GetSoftwareSceneMemoryBytes();
            giMaterialAtlasBytes = ddgi->GetMapAtlasMemoryBytes();
        }
        if (giTerrainBlas)
        {
            terrainBlasBytes = giTerrainBlas->GetTotalTerrainBlasBytes();
            terrainBlasCount = giTerrainBlas->GetLiveBlasCount();
            terrainStagingBytes =
                giTerrainBlas->GetStagingBufferBytes() + giTerrainBlas->GetSharedIndexBufferBytes();
        }
        if (giLightGrid)
            giLightGridBytes = giLightGrid->GetTotalGpuBytes();
        if (giRadianceCache)
        {
            giRadianceCacheBytes = giRadianceCache->GetTotalGpuBytes();
            if (giCacheEnabled && giRadianceCache->IsInitialized())
            {
                const Engine::Renderer::GIWorldRadianceCache::Tier tier = giRadianceCache->GetTier();
                if (tier == Engine::Renderer::GIWorldRadianceCache::Tier::T0)
                {
                    giCacheTier = Engine::Renderer::GIWorldRadianceCache::TierName(tier);
                }
                else if (giRadianceCacheBytes > 0u)
                {
                    giCacheTier = Engine::Renderer::GIWorldRadianceCache::TierName(tier);
                    giCacheCapacity = giRadianceCache->GetConfig().Capacity;
                    giRadianceCachePerWorldBytes = giRadianceCache->GetPerWorldGpuBytes();
                }
            }
            const uint64_t worldId = ddgi ? ddgi->GetActiveVolume().WorldId : 0u;
            const Engine::Renderer::GIWorldRadianceCache::TelemetrySnapshot tel =
                giRadianceCache->GetTelemetry(worldId);
            giCacheLiveCells = tel.LiveCells;
            giCachePendingSplits = tel.PendingSplits;
            giCacheSiblingCount = tel.SiblingCount;
            giCacheLoadFactor = tel.LoadFactor;
            giCacheUpdatePeriodFrames = tel.UpdatePeriodFrames;
        }
        giWorldCacheTotalBytes = giMaterialAtlasBytes + giLightGridBytes + giRadianceCacheBytes;
        if (giTraceScene)
        {
            const Engine::Renderer::GIStaticSetTracker& staticSet = giTraceScene->StaticSet();
            giStaticCount = staticSet.StaticInstanceCount();
            giMoverCount = staticSet.MoverInstanceCount();
            giChangeBoxCount = static_cast<uint32_t>(staticSet.RetainedChangeBoxCount());
        }
    }

    return json{
        {"blasPoolBytes", blasPoolBytes},
        {"liveBlasCount", liveBlasCount},
        {"tlasBytes", tlasBytes},
        {"buildScratchBytes", buildScratchBytes},
        {"meshGeometryTableBytes", meshGeometryTableBytes},
        {"softwareSceneBytes", softwareSceneBytes},
        {"terrainBlasBytes", terrainBlasBytes},
        {"terrainBlasCount", terrainBlasCount},
        {"terrainStagingBytes", terrainStagingBytes},
        {"giStaticCount", giStaticCount},
        {"giMoverCount", giMoverCount},
        {"giChangeBoxCount", giChangeBoxCount},
        {"giMaterialAtlasBytes", giMaterialAtlasBytes},
        {"giLightGridBytes", giLightGridBytes},
        {"giRadianceCacheBytes", giRadianceCacheBytes},
        {"giRadianceCachePerWorldBytes", giRadianceCachePerWorldBytes},
        {"giWorldCacheTotalBytes", giWorldCacheTotalBytes},
        {"giWorldCacheBudgetBytes", Engine::Renderer::GIWorldRadianceCache::kTier3MemoryBudgetBytes},
        {"giCacheEnabled", giCacheEnabled},
        {"giCacheTier", giCacheTier},
        {"giCacheCapacity", giCacheCapacity},
        {"giCacheLiveCells", giCacheLiveCells},
        {"giCachePendingSplits", giCachePendingSplits},
        {"giCacheSiblingCount", giCacheSiblingCount},
        {"giCacheLoadFactor", giCacheLoadFactor},
        {"giCacheUpdatePeriodFrames", giCacheUpdatePeriodFrames},
    };
}

json HandleMemoryStats(const Application& app)
{
    const std::vector<Memory::StatsEntry> entries = Memory::SnapshotStats();
    json list = json::array();
    std::uint64_t scratchThreads = 0;
    std::uint64_t scratchBytes = 0;
    std::uint64_t scratchReserved = 0;
    std::uint64_t scratchOutOfOrder = 0;
    std::uint64_t scratchShrinks = 0;
    for (const Memory::StatsEntry& entry : entries)
    {
        json item = {
            {"name", entry.Name},
            {"kind", KindName(entry.Kind)},
            {"residency", entry.Residency == Memory::Residency::Gpu ? "Gpu" : "Cpu"},
            {"bytes", entry.Bytes},
        };
        if (entry.Kind != Memory::StatsKind::TrackedBytes)
        {
            item["reservedBytes"] = entry.ReservedBytes;
            item["highWaterBytes"] = entry.HighWaterBytes;
            item["blocks"] = entry.Blocks;
        }
        if (entry.Kind == Memory::StatsKind::Scratch)
        {
            item["threadId"] = entry.ThreadId;
            item["threadName"] = Platform::GetThreadName(entry.ThreadId);
            item["outOfOrder"] = entry.OutOfOrder;
            item["shrinks"] = entry.Shrinks;
            ++scratchThreads;
            scratchBytes += entry.Bytes;
            scratchReserved += entry.ReservedBytes;
            scratchOutOfOrder += entry.OutOfOrder;
            scratchShrinks += entry.Shrinks;
        }
        if (entry.Kind == Memory::StatsKind::FrameMemory)
        {
            item["threadId"] = entry.ThreadId;
            item["threadName"] = Platform::GetThreadName(entry.ThreadId);
            item["shrinks"] = entry.Shrinks;
        }
        list.push_back(std::move(item));
    }

    json reply = {
        {"frame", app.GetFrameCount()},
        {"entries", std::move(list)},
        {"scratch",
         {{"threads", scratchThreads},
          {"bytes", scratchBytes},
          {"reservedBytes", scratchReserved},
          {"outOfOrder", scratchOutOfOrder},
          {"shrinks", scratchShrinks}}},
    };
    if (const std::optional<std::uint64_t> resident = ProcessResidentBytes())
        reply["processResidentBytes"] = *resident;
    reply["rayScene"] = BuildRaySceneMemoryJson();
    return reply;
}

} // namespace

void RegisterMemoryDebugHandlers(EditorDebugServer& server, const Application& app)
{
    // get_memory_stats — the Memory module's stats registry right now (Memory::SnapshotStats).
    // No parameters. Reply:
    //   frame: the editor's frame count when read.
    //   entries[]: {name, kind, residency, bytes} per registered record, newest first; kind is
    //     "TrackedBytes" (bytes: what its owner reported), "Arena", "Scratch", "FrameMemory", "ObjectPool"
    //     or "RangeAllocator"
    //     (bytes in use, plus reservedBytes, highWaterBytes, blocks; an "ObjectPool" counts slot
    //     bytes as of its last block acquisition); a "Scratch" entry is one thread's
    //     ScratchScope arena and adds threadId (the OS id), threadName (empty when the thread
    //     has none), outOfOrder (allocations through a scope that was not the innermost,
    //     served from the heap) and shrinks (retained blocks released by the hysteresis); a
    //     "FrameMemory" entry is one of a thread's two FrameMemory arenas and adds threadId,
    //     threadName and shrinks, written at each rewind of that arena.
    //   scratch: {threads, bytes, reservedBytes, outOfOrder, shrinks} summed over the scratch
    //     entries. A thread writes its scratch counts when it acquires a block and at every
    //     64th outermost close, so bytes lags what is open now.
    //   processResidentBytes: the process's resident size now, where the platform reports it.
    //   rayScene: {blasPoolBytes, liveBlasCount, tlasBytes, buildScratchBytes,
    //     meshGeometryTableBytes, softwareSceneBytes, terrainBlasBytes, terrainBlasCount,
    //     terrainStagingBytes, giStaticCount, giMoverCount, giChangeBoxCount,
    //     giMaterialAtlasBytes, giLightGridBytes, giRadianceCacheBytes,
    //     giRadianceCachePerWorldBytes, giWorldCacheTotalBytes, giWorldCacheBudgetBytes,
    //     giCacheEnabled, giCacheTier, giCacheCapacity, giCacheLiveCells, giCachePendingSplits,
    //     giCacheSiblingCount, giCacheLoadFactor, giCacheUpdatePeriodFrames} -- ray-query
    //     BLAS/TLAS/scratch/mesh-geometry/terrain bytes, software GI scene bytes, GI
    //     static-set/mover/change-box counts, and L2 radiance-cache state/tier/bytes/stats
    //     (giRadianceCacheBytes includes the (framesInFlight + 2) x 128 B telemetry readback ring;
    //     giCacheTier is "T3"/"T2"/"T1"/"T0"/"Inactive" and numeric fields read 0 when inactive).
    server.RegisterHandler("get_memory_stats",
                           [&app](const EditorDebugServer::RequestContext&) -> json { return HandleMemoryStats(app); });
}

} // namespace GameEngine
