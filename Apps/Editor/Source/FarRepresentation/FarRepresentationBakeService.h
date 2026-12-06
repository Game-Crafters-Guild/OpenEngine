#pragma once

// The editor's owner of the far form bake: it holds the FarRepresentationBaker, drives it from the render
// graph tick, turns a request by model and combination into a bake request with its key and its file, and
// keeps the far form index: each far form a placement asks for, what it reads, and its state.

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"
#include "FarRepresentation/FarFormPreviews.h"
#include "JobSystem/TaskHandle.h"
#include "Types/FlatMap.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace GameEngine
{
class AssetManager;
class ModelAsset;
class UIManager;
namespace Engine::Renderer
{
class RenderServices;
struct ModelRenderResources;
} // namespace Engine::Renderer

namespace Editor
{

/// A far form a placement or the build asks for, as the inspector shows it.
struct FarFormSummary
{
    GUID Model;
    FarCombination Combination;
    Engine::Renderer::FarBakeState State = Engine::Renderer::FarBakeState::None;
    /// Why the far form failed; set only when State is Failed.
    std::string Failure;
    /// The submesh whose part the failure names, when it names one.
    std::optional<uint32> FailedSubmesh;
    /// Where the far form takes over from its mesh, and its frame side; zeros until its request is keyed.
    FarFormSwitch Switch;
    /// The sphere that every frame is fitted to, in the model's frame; zeros until its request is keyed.
    Mathematics::Vector3 SphereCenter;
    float SphereRadius = 0.0f;
    /// What the match check of its file measured; empty until it is baked.
    FarMatchRecord Match;
    /// Its current file; set only when State is Baked.
    std::filesystem::path File;
    /// The size of the far form's last baked file, which stays on disk while a new file bakes and after a bake fails;
    /// 0 before the first file is baked.
    uint64 FileBytes = 0;
    /// The atlas's color and coverage, once AskPreview asked for it and it is made from a baked file; its name is empty
    /// before. While a new file bakes, the preview of the last file stays.
    FarFormPreview Preview;
    /// True when Preview shows a file that is not the current baked one: while the far form bakes again, after its
    /// bake failed, and until the preview of a new file is made.
    bool PreviewIsEarlier = false;
};

/// A far form whose bake waits, so a need can still move it: keyed, with no current file, not failed, not baked yet.
struct WaitingFarForm
{
    uint64 Identity = 0;
    /// The sphere that every frame is fitted to, in the model's frame (FarFormLayout).
    Mathematics::Vector3 SphereCenter;
    float SphereRadius = 0.0f;
    /// FarFormSwitch::SizePx.
    float SwitchSizePx = 0.0f;
};

/// Owned by FarRepresentationEditorService, which drives it from the render graph tick (the frame thread).
class FarRepresentationBakeService
{
  public:
    struct RequestResult
    {
        bool Accepted = false;
        bool Cached = false; ///< the far form's current file exists; nothing is baked
        /// The request failed on a state that clears by itself (a material or a submesh still loading).
        bool Retry = false;
        std::string Error;
        /// The submesh whose part the error names, when it names one.
        std::optional<uint32> FailedSubmesh;
        FarCombination Combination;
        /// Where the far form takes over from its mesh; set once the request is keyed.
        FarFormSwitch Switch;
        /// The match record of the current file; set when Cached.
        FarMatchRecord Match;
        std::filesystem::path File;
    };

    /// A request between the frame thread's checks and its finish; the key and the file's hit test run on a
    /// job in between.
    struct KeyedBake;

    /// The time that a change of the project's LOD settings holds before the far forms are asked for again, so a
    /// dragged slider asks once.
    static constexpr std::chrono::seconds kSettingsSettleInterval{1};

    FarRepresentationBakeService(Engine::Renderer::RenderServices& services, AssetManager& assets);
    ~FarRepresentationBakeService();
    FarRepresentationBakeService(const FarRepresentationBakeService&) = delete;
    FarRepresentationBakeService& operator=(const FarRepresentationBakeService&) = delete;

    /// The debug port's tool, never a frame path: asks for the far form of `model` drawn with `materials` (one per
    /// submesh, null not drawn; empty: the embedded ones) at `frameSize` (a power of two from 4 to 256; none: the
    /// switch's). It loads the model, waits for it and keys on the calling thread.
    RequestResult RequestBake(const GUID& model, std::span<const GUID> materials, std::optional<uint32> frameSize);

    /// The combination RequestBake forms for `model` and `materials`.
    FarCombination CombinationFor(const GUID& model, std::span<const GUID> materials);

    /// The baker; null once the renderer is released.
    const Engine::Renderer::FarRepresentationBaker* Baker() const { return m_Baker.get(); }

    /// A placement asks for the far form of `model` drawn with `combination`, whose parts are resolved, so
    /// the model is resident. Keys it on a job; on a miss of the current file, holds its bake (WaitingToBeSeenFar)
    /// until SetNeed or BakeNow sends it. Does nothing while the far form's request stands; an asset change that
    /// reaches the far form asks again on the next tick.
    void Ask(const GUID& model, const FarCombination& combination);

    /// The build asks for the far form of `model` drawn with `combination`, whose model and materials are
    /// registered. Keyed on a job and held, as a placement's request; KeepOnly keeps it until ReleaseBuild.
    void AskForBuild(const GUID& model, const FarCombination& combination);

    /// Gives the far form `identity` (ComputeFarIdentityHash) the need that the views give it now (FarBakeRequest::Need,
    /// 0 when no view is near). A first need above 0 sends a held bake. A sent bake stays queued and takes the need as
    /// its rank, at least kFarBakeFullNeed after BakeNow. Does nothing for a far form that nobody asked for.
    void SetNeed(uint64 identity, float need);

    /// The build or a person waits for the far form `identity`: sends its bake at kFarBakeFullNeed, and no need of a
    /// view ranks it lower until it bakes or fails. Does nothing for a far form that nobody asked for.
    void BakeNow(uint64 identity);

    /// Fills `waiting` with the far forms whose bake waits, in the order of their identities. It keeps the vector's
    /// capacity, so a caller that keeps the vector allocates only when more far forms wait.
    void WaitingFarForms(Vector<WaitingFarForm>& waiting) const;

    /// The build holds no far form any more: forgets each one that only the build asked for.
    void ReleaseBuild();

    /// Forgets every far form whose identity (ComputeFarIdentityHash) is not in `identities` and that the build
    /// does not hold: no placement asks for it now. Its file stays in the cache.
    void KeepOnly(std::span<const uint64> identities);

    /// The far form of `model` drawn with `combination`; State None when no placement and no build asked for it.
    FarFormSummary Summary(const GUID& model, const FarCombination& combination) const;

    /// The inspector shows the far form of `model` drawn with `combination`: its preview is made in memory once its
    /// file is baked (FarFormSummary::Preview), until no placement asks for the far form.
    void AskPreview(const GUID& model, const FarCombination& combination);

    /// The far forms of `model` that placements or the build ask for, in the order of their identities.
    Vector<FarFormSummary> SummariesOf(const GUID& model) const;

    /// Frame thread, once per frame while the frame is declared: asks again for the far forms an asset change
    /// reached and for those whose request waits on a loading asset, removes the files that each newly baked far
    /// form supersedes (RemoveSupersededFarFormFiles), makes the asked previews, and declares the baker's pass
    /// (FarRepresentationBaker::DeclareFrame).
    void DeclareFrame(Rendering::RenderGraph::RGFrame& frame);

    /// Frame thread, once per frame of each editor window: binds the previews to `ui`, the UI of window `windowId`.
    void BindPreviews(uint64 windowId, UIManager& ui);

    /// Drops the baker's renderer resources, before the renderer is torn down. Every later call bakes nothing.
    void ReleaseRenderer();

    /// Moves each time a far form is asked for or forgotten, or its state or its preview changes.
    uint64 GetVersion() const { return m_Version; }

  private:
    struct Record;
    struct FileTurn;

    void Update();
    // The file turn of the far form `identity`, shared by its records and their jobs (FileTurn).
    std::shared_ptr<FileTurn> TurnOf(uint64 identity);
    // The frame thread's half of a request: the model, the materials and their capture programs.
    bool PrepareBake(const GUID& model, std::span<const GUID> materials, std::optional<uint32> frameSize,
                     KeyedBake& bake);
    // Checks a keyed request's result; with `send`, hands the request to the baker on a miss of its file.
    RequestResult FinishBake(KeyedBake& bake, bool send);
    void CollectKey(Record& record);
    // The queue rank of the record's bake: its views' need, at least kFarBakeFullNeed while it is urgent.
    static float RankOf(const Record& record);
    // Sends the held bake of `record` at its rank, or moves its queued bake to that rank.
    void SendAtRank(Record& record);

    // Each drawn material of the combination: registered, with no texture slot that names a missing
    // texture (3e), and the content key of its capture program, in submesh order (3d, the Shader row).
    bool CheckMaterials(const Engine::Renderer::ModelRenderResources& resources, const FarCombination& combination,
                        Vector<std::string>& programKeys, RequestResult& result) const;

    void SendRequest(Record& record);
    Engine::Renderer::FarBakeState StateOf(const Record& record) const;
    FarFormSummary Summarize(const Record& record) const;
    // Once per current file of a baked far form: its size, and a job that removes the files it supersedes.
    void SettleFile(Record& record);
    // Moves the record's running jobs to the orphans, which end before the service does.
    void KeepJobs(Record& record);
    // KeepOnly's test for one record: true, with its jobs kept, when `identity` is not among `kept`.
    bool ForgetIfNotKept(std::span<const uint64> kept, uint64 identity, Record& record);

    // Invalidation (3d): an asset a far form reads changed; its request is sent again on the next Update.
    void OnMaterialReloaded(const GUID& material);
    void OnTextureReloaded(const GUID& texture);
    void OnModelReloaded(const GUID& model);
    void MarkStale(const GUID& model, const GUID& material);
    // Once the project's level inputs (FarLevelReferenceOf) have held one value for kSettingsSettleInterval at `now`,
    // marks stale each far form whose request was sent under other inputs; it checks once per held value.
    void FollowLevelSettings(std::chrono::steady_clock::time_point now);

    Engine::Renderer::RenderServices& m_Services;
    AssetManager& m_Assets;
    std::unique_ptr<Engine::Renderer::FarRepresentationBaker> m_Baker;
    // The far form index: by identity, each far form a placement or the build asks for.
    FlatMap<uint64, std::unique_ptr<Record>> m_Records;
    // The identities that the last KeepOnly kept: the far forms that placements ask for.
    Vector<uint64> m_KeptByPlacements;
    // By identity, the file turn of each far form that a record or a job still holds; it outlives a forgotten record.
    FlatMap<uint64, std::shared_ptr<FileTurn>> m_FileTurns;
    FarFormPreviews m_Previews;
    // The key jobs of forgotten far forms and the removal jobs, until they end.
    Vector<JobSystem::TaskHandle> m_OrphanJobs;
    AssetReloadInvalidator m_MaterialReloads;
    AssetReloadInvalidator m_TextureReloads;
    AssetReloadInvalidator m_ModelReloads;
    // The project's level inputs as the last update saw them, since when, and whether the far forms were checked
    // against them after they held.
    FarLevelReference m_SeenLevels;
    std::chrono::steady_clock::time_point m_SeenLevelsSince;
    bool m_SeenLevelsChecked = false;
    uint64 m_Version = 0;
};

} // namespace Editor
} // namespace GameEngine
