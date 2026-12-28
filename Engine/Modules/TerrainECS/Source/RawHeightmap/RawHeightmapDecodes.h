#pragma once

#include "AssetCore/GUID.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/TerrainHeightFunction/TerrainHeightRange.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace GameEngine::FileSystem
{
class FileReadQueue;
}

namespace GameEngine::TerrainECS
{

/// A raw heightmap (.r16, .r32) decoded from its file: the field and its lowest and highest finite
/// sample, or why it did not decode.
struct RawHeightmapDecode
{
    Terrain::HeightfieldData Heightfield;
    TerrainHeightRange NormalizedSampleRange;
    std::string Error; ///< empty when Heightfield decoded
};

/// The lowest and highest finite sample of `heightfield`, in one pass. A sample that is not finite (NaN or
/// infinity in a .r32 file) is left out; {0, 0} when no sample is finite.
TerrainHeightRange HeightfieldSampleRange(const Terrain::HeightfieldData& heightfield);

/// The raw heightmap decodes, at most one for each asset that a later ask can take. Each reads its file on the engine's file read queue
/// and decodes in the read's continuation on the job system. A dropped decode runs on into its own job. The caller never waits.
/// One caller at a time (TerrainService's rule). TerrainService owns one.
class RawHeightmapDecodes
{
  public:
    RawHeightmapDecodes() = default;
    /// Drops every decode (Drop). Waits for none.
    ~RawHeightmapDecodes();

    RawHeightmapDecodes(const RawHeightmapDecodes&) = delete;
    RawHeightmapDecodes& operator=(const RawHeightmapDecodes&) = delete;

    /// Starts the decode of asset `guid`, the raw heightmap at `path` with `bytesPerSample`-byte samples, on
    /// the grid `declaredWidth` x `declaredHeight` (0 = from the file's size), with its read on `reads`.
    /// Does nothing while a decode of `guid` runs. The read and the decode can end before the call returns.
    void Start(const GUID& guid, FileSystem::FileReadQueue& reads, const std::filesystem::path& path,
               std::size_t bytesPerSample, uint32 declaredWidth, uint32 declaredHeight);
    /// True from Start until TakeEnded returns the decode of `guid` or Drop drops it.
    bool Contains(const GUID& guid) const;
    /// The decode of `guid` when it has ended, which this removes; nullopt while it runs or when none runs.
    std::optional<RawHeightmapDecode> TakeEnded(const GUID& guid);
    /// Forgets the decode of `guid`: a read not started is cancelled, and a decode that runs ends into
    /// storage that its job holds, and nobody reads it.
    void Drop(const GUID& guid);
    /// Registers the "terrain.heightmap" gate on `tracker` at the first call: a scene is not ready to show
    /// while a decode runs, also one that Drop dropped. Later calls do nothing.
    void ReportLoadingWork(SceneLoadTracker& tracker);

  private:
    struct Job;

    FlatMap<GUID, std::shared_ptr<Job>> m_Jobs;
    // The decodes whose read or decode runs: Start adds one, and Job::End removes one on the job system.
    // Shared with each job and the gate, so neither reads this object.
    std::shared_ptr<std::atomic<uint32>> m_Running = std::make_shared<std::atomic<uint32>>(0);
    SceneLoadTracker::Category m_LoadCategory;
    SceneLoadTracker::Gate m_LoadGate;
    bool m_ReportsLoadingWork = false;
};

} // namespace GameEngine::TerrainECS
