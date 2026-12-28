#pragma once

// The far form table (designs/rendering/far-representation.md, 3i): one entry per far form that an admitted placement
// names. An entry keeps only the atlas levels that its switch can show (2f), and leaves when no world names it.

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "FileSystem/FileFacts.h"
#include "Memory/TrackedBytes.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::Engine::Renderer
{

struct FarPlacementResult;

/// The largest diameter in pixels at which the far decision can show the far form of `match`: the smaller of its
/// match size under `preset` and its size at `densityBudget` (triangles per covered pixel). 0 when it matches at no
/// size or the budget is 0.
float FarFormShownSizePx(const FarMatchRecord& match, float densityBudget, FarMatchPreset preset);

/// The density term of the far terms (GPUMesh::farTerms) of a far form that switches at `switchSizePx`, at the
/// half precision that the terms hold: sqrt(triangles / pi) of its parts at the ladder's density budget, in pixels.
float FarDensityTermPx(float switchSizePx);

/// The frame side that a far form baked at `bakedFrameSize` uploads to show every size up to `shownSizePx`: the next
/// power of two at or above it, at least kFarFormSmallestSwitchFrameSize and at most the baked side. 0 when
/// `shownSizePx` is 0.
uint32 FarFormUploadFrameSize(uint32 bakedFrameSize, float shownSizePx);

/// The frame side of map 0 (base color and coverage) in an upload whose other maps have frames of `frameSize`
/// texels: one level finer, at most `bakedFrameSize`. A drawn far pixel reads map 0 two levels finer than its
/// footprint (impostor.glsl), so a part about one pixel wide keeps its peak coverage.
uint32 FarFormMap0FrameSize(uint32 bakedFrameSize, uint32 frameSize);

/// The bytes of every level of every map of `maps` on the GPU: the maps are block-compressed, so the GPU holds the
/// levels' bytes as they are.
uint64 FarFormMapBytes(const FarFormMaps& maps);

/// The memory statistics record (Memory::SnapshotStats) of the GPU bytes of the resident far forms' maps.
inline constexpr std::string_view kFarFormMapsStatsName = "Impostors.Maps";

/// The levels of one far form that the switch can show, for the holder to upload.
struct FarFormUpload
{
    uint64 Identity = 0;
    GUID Model;
    /// The layout of the uploaded levels: FrameSize and MipCount are those of maps 1 to 3 of the upload, not of the
    /// bake. Map 0 holds the levels from FarFormMap0FrameSize down, so it can hold one level more above them.
    FarFormLayout Layout;
    FarFormMaps Maps;
};

/// Every call runs on one thread, the thread that owns the material system. The read jobs write only their own
/// state, so a job that runs inline in Update or after its entry left changes nothing that the table reads.
class FarFormTable
{
  public:
    /// The current file of the far form of `model` drawn with `combination`; none while it is not baked.
    using FileLocator =
        std::function<std::optional<std::filesystem::path>(const GUID& model, const FarCombination& combination)>;

    /// Reads files on jobs of `jobs`; the Log names a far form by the file names that `registry` holds.
    FarFormTable(const AssetRegistry& registry, JobSystem::WorkStealingThreadPool& jobs);
    ~FarFormTable();
    FarFormTable(const FarFormTable&) = delete;
    FarFormTable& operator=(const FarFormTable&) = delete;

    /// The host's files: the editor's bake service, or a packaged game's far form folder. The next Update locates
    /// every entry again.
    void SetFileLocator(FileLocator locator);

    /// The host's files changed (a bake ended, a file went): the next Update locates every entry again; an entry
    /// whose file is in a read is located after the read ends. An entry whose file moved reads its file; a refused
    /// entry reads it only when its size, write time or identity changed. The compare runs on the read job, so this
    /// thread opens no file.
    void FilesChanged();

    /// The far forms that the admitted placements of world `world` name now (FarPlacementResults::All). It replaces
    /// the world's earlier set; an entry that no world names leaves.
    void SetNamedFarForms(uint64 world, std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results);

    /// World `world` draws no more: its names go.
    void ForgetWorld(uint64 world);

    /// Locates the files that the host may now give, starts their reads, and takes the reads that ended.
    /// `densityBudget` is the run-time Triangle Density Limit and `preset` the project's impostor match. An entry whose
    /// levels were chosen at another budget or preset reads its file again when it now shows larger sizes, keeps its
    /// levels when it shows smaller sizes, and releases them when it shows at no size. No change asks for a bake.
    void Update(float densityBudget, FarMatchPreset preset);

    /// The far terms of every mesh row of the far form (GPUMesh::farTerms, packHalf2x16): its density term,
    /// sqrt(triangles / pi) at the anchor of its match record, and its match radius under the preset of the last
    /// Update. None while the holder holds none of its levels.
    std::optional<uint32> FarTerms(uint64 identity) const;

    /// The switch of the resident far form `identity` in a camera view whose density budget is `viewDensityBudget`,
    /// read from the far terms that its rows carry, at their half precision. None while it is not resident.
    std::optional<FarSwitchRadius> SwitchRadiusPx(uint64 identity, float viewDensityBudget) const;

    /// The entries whose levels are read, each once. The holder uploads each, then calls MarkResident or MarkRefused.
    Vector<FarFormUpload> TakeUploads();

    /// The far material of `identity` is registered, its maps are bound, and its variants are warm.
    void MarkResident(uint64 identity, uint64 bytes);

    /// The holder refused the levels of `identity`; `why` ends the sentence of the Log line: the cause, and the fix
    /// where one exists.
    void MarkRefused(uint64 identity, std::string_view why);

    /// The far forms whose levels the holder took and that, since the last call, left the table, were refused, lost
    /// their file, show at no size (a new file, budget or preset), or must read again (ReadUploadedAgain): the holder
    /// releases their far materials.
    Vector<uint64> TakeReleases();

    /// A device rebuild freed the GPU copies of the levels that the holder took: each such entry is released and
    /// reads its file again, so that its next upload makes its far material on the new device.
    void ReadUploadedAgain();

  private:
    enum class EntryState : uint8
    {
        NoFile,    // the host gives no file for it yet: it is not baked
        Reading,   // its file is read on a job
        Uploading, // its levels wait for the holder, or the holder makes its far material
        Resident,  // its far material is registered, its maps are bound, and its variants are warm
        NotShown,  // the switch shows it at no size, so it uploads nothing
        Refused,   // its file or its far material was refused; it waits for a new file
    };

    enum class ReadMode : uint8
    {
        Full,              // the job reads the content of the file
        CompareFactsFirst, // the entry is refused at its file: the job reads the content only when the file changed
    };

    struct ReadJob;
    struct Entry
    {
        GUID Model;
        FarCombination Combination;
        EntryState State = EntryState::NoFile;
        uint32 Worlds = 0;
        std::filesystem::path File;
        // The facts of the file at its last read; none when no regular file was there.
        std::optional<FileSystem::FileFacts> Facts;
        std::shared_ptr<ReadJob> Read;
        // The read's result, kept for a change of the budget or the preset: the match record and the baked frame side.
        FarMatchRecord Match;
        uint32 BakedFrameSize = 0;
        uint32 FrameSize = 0;
        // The density budget and the preset that its levels were chosen for.
        float CheckedBudget = 0.0f;
        FarMatchPreset CheckedPreset = FarMatchPreset::Default;
        uint64 ResidentBytes = 0;
        // The holder took its levels, so it may hold a far material.
        bool HandedOut = false;
        bool NeedsLocate = true;
    };

    // The far terms of `entry` under the preset of the last Update, packed as GPUMesh::farTerms.
    uint32 PackFarTerms(const Entry& entry) const;
    // The job's half: reads and checks the file, then keeps only the levels that the switch can show.
    static void RunRead(ReadJob& job);
    void Add(uint64 identity, const FarPlacementResult& result);
    void Remove(uint64 identity);
    void Locate(uint64 identity, Entry& entry);
    // Fits the levels of the entry to the sizes that the current budget and preset show.
    void CheckShownSize(uint64 identity, Entry& entry);
    void StartRead(Entry& entry, ReadMode mode);
    void FinishRead(uint64 identity, Entry& entry);
    void Refuse(uint64 identity, Entry& entry, std::string_view why);
    // Takes the uploaded levels from the entry: the holder releases them when it took them.
    void Drop(uint64 identity, Entry& entry);

    const AssetRegistry& m_Registry;
    JobSystem::WorkStealingThreadPool& m_Jobs;
    FileLocator m_Locator;
    FlatMap<uint64, Entry> m_Entries;
    // Per world, the identities that it names, sorted.
    FlatMap<uint64, Vector<uint64>> m_Worlds;
    Vector<uint64> m_Releases;
    // At most kMaxFarFormsPerModel far forms per model whose Impostor switch is on, each FarFormMapBytes of its upload.
    Memory::TrackedBytes m_ResidentBytes{kFarFormMapsStatsName, Memory::Residency::Gpu};
    // The budget and the preset of the last Update; every read starts in an Update or after one.
    float m_DensityBudget = 0.0f;
    FarMatchPreset m_Preset = FarMatchPreset::Default;
};

} // namespace GameEngine::Engine::Renderer
