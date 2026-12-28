#pragma once

// The bake of a far form (designs/rendering/far-representation.md, 3b to 3e, 2f): each part at its switch level,
// drawn with one combination of materials from every frame of the octahedral grid in the surface capture shape,
// finished on the CPU, checked against the same levels, and written into a .gefar file.

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace GameEngine
{
class TextureCookWorkers;
}

namespace GameEngine::Rendering
{
class IDevice;
namespace RenderGraph
{
class RGFrame;
}
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

class RenderServices;
struct FarBakeJob;
struct ModelRenderResources;

/// The combination a model is drawn with when its parts follow it: each submesh's slot material
/// (ModelMaterialState::FollowMaterials). Empty when `resources` holds no material state.
FarCombination DefaultFarCombination(const ModelRenderResources& resources);

/// The project's level inputs that `services` draws a Game view with now, at the LOD reference height
/// (RenderServices::ComputeClassSseScales). A bake request carries them.
FarLevelReference FarLevelReferenceOf(const RenderServices& services);

/// The need of a far form that a view shows at its switch size, and of a bake that a person waits for.
inline constexpr float kFarBakeFullNeed = 1.0f;

/// One part the bake draws: a registered LOD0 mesh, the material it is drawn with, and where the model
/// places it (its node transform, in the model's frame).
struct FarBakePart
{
    uint32 SubmeshIndex = 0;
    GUID Material;
    Mathematics::Matrix4x4 NodeTransform = Mathematics::Matrix4x4::Identity();
};

/// A far form to bake: the model and its combination, the parts the combination draws, the layout
/// (FrameCount, FrameSize and the model's sphere), the switch size that anchors the match check, the key and the
/// file to write.
struct FarBakeRequest
{
    GUID Model;
    FarCombination Combination;
    Vector<FarBakePart> Parts;
    FarFormLayout Layout;
    /// The High tier's switch size in pixels (FarFormSwitch::SizePx); 0 checks nothing.
    float SwitchSizePx = 0.0f;
    /// The project's level inputs that pick the mesh level of each part at the switch; the Config row holds them.
    FarLevelReference Levels;
    FarFormKey Key;
    std::filesystem::path Output;
    /// How soon a view shows the far form, from 0 to 1 (kFarBakeFullNeed): the queue starts the largest need first.
    float Need = kFarBakeFullNeed;
};

enum class FarBakeState : uint8
{
    None,               ///< never requested, or cancelled
    WaitingToBeSeenFar, ///< no file, and no placement is near its switch size in a view yet: the editor holds its bake
    Queued,             ///< waiting for its turn
    WaitingForVariants, ///< a capture pipeline variant is compiling or building
    WaitingForTextures, ///< a material's textures are not bound yet
    WaitingForMeshes,   ///< a submesh is not resident on the GPU yet
    Baking,             ///< frames are being drawn and read back
    Finishing,          ///< the CPU finish runs on a job
    Checking,           ///< the far form is drawn against the mesh levels of the switch at each size, then written
    Baked,              ///< the file is written
    Failed,             ///< see GetFailure
};

/// What a bake took, in wall milliseconds. TotalMs = QueueMs + GateMs + StripsMs + FinishMs + CheckMs + WriteMs +
/// HandOffMs, and FinishMs = AssembleMs + EncodeMs.
struct FarBakeTimings
{
    uint32 Frames = 0;       ///< strip passes declared, a strip drawn again included
    uint32 CheckPasses = 0;  ///< passes of the match check declared, a pass drawn again included
    double QueueMs = 0.0;    ///< from the latest request's acceptance to its turn, while earlier bakes run
    double GateMs = 0.0;     ///< from its turn to its first strip: variants, textures and meshes not ready
    double StripsMs = 0.0;   ///< from its first strip to its last row added, gate waits between strips included
    double ReadbackMs = 0.0; ///< sum over strips, overlapped in StripsMs: from the strip's pass to its readbacks
    double ResolveMs = 0.0;  ///< sum over strips, overlapped in StripsMs: the strip job's resolve and mip chains
    double FinishMs = 0.0;   ///< the finish job
    double AssembleMs = 0.0; ///< the finish job but its encode: mostly the atlas assembly
    double EncodeMs = 0.0;   ///< the BC7 encode of both maps' levels
    double CheckMs = 0.0;    ///< the match check: its far material, its passes and their scoring jobs
    double WriteMs = 0.0;    ///< the write job
    double HandOffMs = 0.0;  ///< the waits of the finish and write jobs for a worker, and for the frames that see them
    double TotalMs = 0.0;    ///< from the latest request's acceptance to the frame that records the result
    uint64 FileBytes = 0;
};

/// Bakes the far forms asked for. Request, GetState and DeclareFrame run on the thread that builds the
/// frame's render graph, which only collects readbacks: each strip's CPU finish and the final encode run as
/// jobs of the job system, and the frame thread waits on none of them.
class FarRepresentationBaker
{
  public:
    /// `workers`, when not null, take bands of the final encode (the asset manager's texture cook workers);
    /// they must outlive the baker. Null encodes on the finish job's thread.
    FarRepresentationBaker(RenderServices& services, TextureCookWorkers* workers);
    ~FarRepresentationBaker();
    FarRepresentationBaker(const FarRepresentationBaker&) = delete;
    FarRepresentationBaker& operator=(const FarRepresentationBaker&) = delete;

    /// Queues a bake. A request for a far form that is queued or baking replaces it, so repeated requests
    /// give one bake; a request that comes while the far form finishes is baked after that finish. The next bake to
    /// start is the queued one with the largest need; equal needs start in the order of their requests.
    void Request(FarBakeRequest request);

    /// Sets the need of the far form of `model` with `combination` (FarBakeRequest::Need); does nothing when the
    /// baker holds no request of it. A bake that runs goes on.
    void SetNeed(const GUID& model, const FarCombination& combination, float need);

    /// Drops the bake of the far form of `model` with `combination`: a queued or drawing bake stops and writes no
    /// file, and the far form's state becomes None. Returns true when its finish already started (IsFinishing): a
    /// bake whose write already runs still writes its file; a bake in its finish or its check stops and writes none.
    bool Withdraw(const GUID& model, const FarCombination& combination);

    /// True from the start of the finish of the far form of `model` with `combination`, through its match check and
    /// its write, until the bake ends or stops; a withdrawn bake too.
    bool IsFinishing(const GUID& model, const FarCombination& combination) const;

    /// The state of the far form of `model` with `combination`.
    FarBakeState GetState(const GUID& model, const FarCombination& combination) const;
    /// The reason a far form failed; empty unless its state is Failed.
    std::string GetFailure(const GUID& model, const FarCombination& combination) const;
    /// The record of a baked far form; zeros unless its state is Baked.
    FarBakeTimings GetTimings(const GUID& model, const FarCombination& combination) const;
    /// The match check's record of a far form this baker baked; empty unless its state is Baked.
    FarMatchRecord GetMatch(const GUID& model, const FarCombination& combination) const;

    /// The content key of the impostor surface's capture program that the match check of the far form of `model`
    /// with identity `identity` draws its card with: the Shader row's last input. False with `error` empty while
    /// the card is not resident yet, and with `error` set when the program does not compose. The thread that
    /// declares the frame.
    bool ComputeImpostorProgramKey(const GUID& model, uint64 identity, std::string& key, std::string& error);

    /// Render thread, while the frame is declared: collects finished readbacks, starts the CPU finish of a
    /// complete bake, runs the match check of a finished one (one pass per frame), writes a checked one on a job,
    /// and declares at most one strip pass of the bake at the head of the queue once its readiness gate (3e)
    /// holds. Declares nothing when no bake is pending. The readbacks resolve once the frame's owner stamps them
    /// after its submit (OnFrameSubmittedReadbacksRG).
    void DeclareFrame(Rendering::RenderGraph::RGFrame& frame);

  private:
    struct Entry;

    Entry* FindEntry(uint64 identity);
    const Entry* FindEntry(uint64 identity) const;
    void StartNext();
    FarBakeState CheckReadiness(FarBakeJob& job, std::string& failure);
    bool DeclareStrip(Rendering::RenderGraph::RGFrame& frame, FarBakeJob& job);
    void CollectReadbacks(FarBakeJob& job);
    void StartFinish();
    void CompleteFinish();
    void AdvanceCheck(Rendering::RenderGraph::RGFrame& frame);
    void CompleteWrite();
    // Puts the active bake back in the queue when a newer request replaced it; true when it did.
    bool RequeueIfSuperseded();
    void Fail(const std::string& failure);
    void EnsureView();

    RenderServices& m_Services;
    std::weak_ptr<std::atomic<bool>> m_ServicesAlive;
    TextureCookWorkers* m_Workers = nullptr;
    FlatMap<uint64, std::unique_ptr<Entry>> m_Entries;
    Vector<uint64> m_Queue;
    std::unique_ptr<FarBakeJob> m_Active;
    Rendering::CameraId m_CameraId = 0;
    Rendering::ViewId m_ViewId = 0;
    // The card that the match check draws every far form on, registered for the baker's life.
    GUID m_Card;
};

} // namespace GameEngine::Engine::Renderer
