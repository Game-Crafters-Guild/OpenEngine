#include "RawHeightmapDecodes.h"

#include "FileSystem/FileReadQueue.h"
#include "JobSystem/TaskTypes.h"
#include "TerrainECS/RawHeightmap.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <utility>

namespace GameEngine::TerrainECS
{

// One decode, shared by RawHeightmapDecodes and the read's continuation: the read's path, request and
// result stay here until the continuation ends, as FileReadQueue::Submit requires.
struct RawHeightmapDecodes::Job
{
    std::filesystem::path Path;
    std::size_t BytesPerSample = 0;
    uint32 DeclaredWidth = 0;
    uint32 DeclaredHeight = 0;
    FileSystem::FileRead Read;
    FileSystem::FileReadResult Result;
    std::shared_ptr<std::atomic<bool>> Cancel = std::make_shared<std::atomic<bool>>(false);
    // Written by the continuation before Ended; read by the owner after it sees Ended.
    RawHeightmapDecode Decode;
    std::atomic<bool> Ended{false};
    // RawHeightmapDecodes::m_Running: End removes this job from it.
    std::shared_ptr<std::atomic<uint32>> Running;

    // The read's continuation, on the job system: decodes the bytes, frees them, sets Ended and removes the
    // job from Running, also when the decode throws.
    void End();
    // Decodes the read's bytes into Decode.Heightfield. The reason when that gives no heightmap; empty when it does.
    std::string DecodeRead();
    // Frees the read's bytes and the decode's field and range, after a throw.
    void DropStorage();
};

namespace
{

// Why a read that did not complete gives no heightmap, worded as the inspector shows it.
std::string ReadFailure(const FileSystem::FileReadResult& result)
{
    if (result.Status == FileSystem::FileReadStatus::Absent)
        return "the file is not on disk";
    if (result.Status == FileSystem::FileReadStatus::Cancelled)
        return "the read was cancelled";
    return "the file could not be read (" + result.Error + ")";
}

// Why a decode that ran out of memory gives no heightmap, worded as the inspector shows it. `sampleCount` is the
// file's sample count; 0 when the read gave no bytes.
std::string OutOfMemoryFailure(std::size_t sampleCount)
{
    if (sampleCount == 0)
        return "no memory was free to decode it";
    return "the decoded field (" + FormatMebibytes(static_cast<uint64>(sampleCount) * sizeof(float32)) + " for " +
           FormatCount(sampleCount, "sample", "samples") +
           ") does not fit in free memory; use a heightmap with fewer samples, "
           "or free memory and start the program again";
}

// The "terrain.heightmap" gate while `decodes` decodes run: each one reads or decodes now.
SceneLoadTracker::GateReport DecodesGateReport(uint32 decodes)
{
    if (decodes == 0)
        return {};
    return {.State = SceneLoadTracker::GateState::Waiting,
            .Reason = "terrain heightmaps are read and decoded",
            .Pending = decodes,
            .Running = decodes};
}

} // namespace

TerrainHeightRange HeightfieldSampleRange(const Terrain::HeightfieldData& heightfield)
{
    float32 minH = std::numeric_limits<float32>::max();
    float32 maxH = std::numeric_limits<float32>::lowest();
    for (const float32 sample : std::span(heightfield.GetRawSamples(), heightfield.GetSampleCount()))
    {
        if (!std::isfinite(sample))
            continue;
        minH = std::min(minH, sample);
        maxH = std::max(maxH, sample);
    }
    if (minH > maxH)
        return {};
    return {minH, maxH};
}

std::string RawHeightmapDecodes::Job::DecodeRead()
{
    if (Cancel->load(std::memory_order_acquire))
        return "the read was cancelled";
    if (Result.Status != FileSystem::FileReadStatus::Complete)
        return ReadFailure(Result);
    return DecodeRawHeightmap(Result.Bytes, BytesPerSample, DeclaredWidth, DeclaredHeight, Decode.Heightfield);
}

void RawHeightmapDecodes::Job::DropStorage()
{
    Result.Bytes = {};
    Decode = {};
}

void RawHeightmapDecodes::Job::End()
{
    // Read before the bytes go: a decode that runs out of memory names the size of its field.
    const std::size_t sampleCount = BytesPerSample == 0 ? 0 : Result.Bytes.Size() / BytesPerSample;
    // A throw ends as a decode error, so the job still ends below. The storage goes before the reason is
    // made, so the reason has memory.
    try
    {
        Decode.Error = DecodeRead();
    }
    catch (const std::bad_alloc&)
    {
        DropStorage();
        Decode.Error = OutOfMemoryFailure(sampleCount);
    }
    catch (const std::exception& exception)
    {
        DropStorage();
        Decode.Error = std::string("the decode failed (") + exception.what() + ")";
    }
    catch (...)
    {
        DropStorage();
        Decode.Error = "the decode failed with an exception that is not a std::exception";
    }
    Result.Bytes = {};
    if (Decode.Error.empty())
        Decode.NormalizedSampleRange = HeightfieldSampleRange(Decode.Heightfield);
    Ended.store(true, std::memory_order_release);
    Running->fetch_sub(1, std::memory_order_release);
}

RawHeightmapDecodes::~RawHeightmapDecodes()
{
    for (const auto& entry : m_Jobs)
        entry.second->Cancel->store(true, std::memory_order_release);
}

void RawHeightmapDecodes::Start(const GUID& guid, FileSystem::FileReadQueue& reads, const std::filesystem::path& path,
                                std::size_t bytesPerSample, uint32 declaredWidth, uint32 declaredHeight)
{
    if (m_Jobs.Contains(guid))
        return;
    // Load-time storage: the file's bytes (width x height x 2 or 4) live until the decode ends, and the field (width x height floats)
    // lives until its last holder lets go. A dropped decode keeps its bytes until its read ends.
    auto job = std::make_shared<Job>();
    job->Path = path;
    job->BytesPerSample = bytesPerSample;
    job->DeclaredWidth = declaredWidth;
    job->DeclaredHeight = declaredHeight;
    job->Read = {.Path = &job->Path, .Bytes = FileSystem::FileRead::kToEnd};
    job->Running = m_Running;
    // Before Submit: the read and its continuation can end inside it.
    m_Running->fetch_add(1, std::memory_order_relaxed);
    m_Jobs.InsertOrAssign(guid, job);
    reads.Submit(std::span(&job->Read, 1), std::span(&job->Result, 1), ::JobSystem::JobPriority::Normal, job->Cancel,
                 [job] { job->End(); });
}

bool RawHeightmapDecodes::Contains(const GUID& guid) const
{
    return m_Jobs.Contains(guid);
}

std::optional<RawHeightmapDecode> RawHeightmapDecodes::TakeEnded(const GUID& guid)
{
    const std::shared_ptr<Job>* job = m_Jobs.Find(guid);
    if (job == nullptr || !(*job)->Ended.load(std::memory_order_acquire))
        return std::nullopt;
    RawHeightmapDecode decode = std::move((*job)->Decode);
    m_Jobs.Erase(guid);
    return decode;
}

void RawHeightmapDecodes::Drop(const GUID& guid)
{
    if (const std::shared_ptr<Job>* job = m_Jobs.Find(guid))
        (*job)->Cancel->store(true, std::memory_order_release);
    m_Jobs.Erase(guid);
}

void RawHeightmapDecodes::ReportLoadingWork(SceneLoadTracker& tracker)
{
    if (m_ReportsLoadingWork)
        return;
    m_ReportsLoadingWork = true;
    m_LoadCategory = tracker.RegisterCategory({.Id = "terrain.heightmap", .Label = "Loading the terrain heightmaps"});
    m_LoadGate = m_LoadCategory.RegisterGate(
        [running = m_Running] { return DecodesGateReport(running->load(std::memory_order_acquire)); });
}

} // namespace GameEngine::TerrainECS
