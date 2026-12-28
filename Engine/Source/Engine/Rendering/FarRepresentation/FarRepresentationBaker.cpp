#include "Engine/Rendering/FarRepresentation/FarRepresentationBaker.h"

#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Engine/Rendering/CameraUtils.h"
#include "FarCapturePass.h"
#include "FarFormFinish.h"
#include "FarFormMaterial.h"
#include "FarFrameGrid.h"
#include "FarMatchRun.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/PassBindingContext.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/StickyGeometryBinder.h"
#include "Engine/Rendering/TextureService.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <memory>

namespace GameEngine::Engine::Renderer
{
using ::GameEngine::Rendering::RequestTextureReadbackRG;
using ::GameEngine::Rendering::RGReadbackTicket;
using ::GameEngine::Rendering::ViewReadbackResult;

namespace
{

namespace RG = ::GameEngine::Rendering::RenderGraph;
using ::GameEngine::Rendering::MaterialKeyword;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;
using Clock = std::chrono::steady_clock;

double ToMilliseconds(Clock::duration span)
{
    return std::chrono::duration<double, std::milli>(span).count();
}

// The camera every frame shares: at the origin looking along +Z, orthographic over the model's sphere,
// which each frame's model matrix places at z = 2r. Reverse-Z: the sphere's front (z = r) is depth 1 and
// its back (z = 3r) depth 0.
Rendering::CameraData CaptureCamera(float radius)
{
    Rendering::CameraData camera{};
    camera.view = Matrix4x4::Identity();
    camera.proj = Mathematics::MakeOrthographicLH_ZO_ReverseZ(-radius, radius, -radius, radius, radius, 3.0f * radius);
    camera.viewProj = camera.proj;
    SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(Vector3(0.0f, 0.0f, 0.0f)));
    return camera;
}

// The model matrix of a part in frame (column, row): the model's frame turned so the frame's eye looks
// along +Z, its sphere centered at z = 2r.
Matrix4x4 FrameModelMatrix(const FarFrameAxes& axes, const FarFormLayout& layout, const Matrix4x4& node)
{
    Matrix4x4 basis = Matrix4x4::Identity();
    basis[0] = {axes.Right.x, axes.Up.x, axes.Forward.x, 0.0f};
    basis[1] = {axes.Right.y, axes.Up.y, axes.Forward.y, 0.0f};
    basis[2] = {axes.Right.z, axes.Up.z, axes.Forward.z, 0.0f};
    return Mathematics::MakeTranslation(Vector3(0.0f, 0.0f, 2.0f * layout.SphereRadius)) * basis *
           Mathematics::MakeTranslation(layout.SphereCenter * -1.0f) * node;
}

// What one strip pass records: the bake's request and each part's level, the frame row, the frame side in samples,
// the pass's buffers, and the flag a draw sets when it cannot record from the variant the gate checked.
struct StripPass
{
    FarBakeRequest Request;
    Vector<uint32> PartLevels;
    uint32 Row = 0;
    uint32 FrameSide = 0;
    ResolvedPassResources Resources;
    std::shared_ptr<std::atomic<bool>> RecordFailed;
};

// Records one strip: for each frame of the row, its viewport, then every part of the far form at its level.
void RecordStrip(RenderServices& services, Rendering::ViewId viewId, RG::RGContext& ctx, StripPass& strip)
{
    Rendering::CommandList* cl = ctx.Cmd;
    if (!cl)
    {
        strip.RecordFailed->store(true);
        return;
    }
    MaterialSystem& materials = services.Materials();
    Rendering::MeshGPURegistry& meshes = services.GetMeshGPURegistry();
    const FarBakeRequest& request = strip.Request;
    PassBindingContext pass = materials.Binder().BeginPass(*cl, viewId, ctx, MaterialKeyword::SurfaceCapture,
                                                           std::move(strip.Resources), 0);
    StickyGeometryBinder geometry(*cl);
    for (uint32 column = 0; column < request.Layout.FrameCount; ++column)
    {
        const FarFrameAxes axes = FarFrameAxesFor(FarFrameDirection(column, strip.Row, request.Layout.FrameCount));
        cl->SetViewport(static_cast<float>(column * strip.FrameSide), 0.0f, static_cast<float>(strip.FrameSide),
                        static_cast<float>(strip.FrameSide));
        cl->SetScissor(column * strip.FrameSide, 0, strip.FrameSide, strip.FrameSide);
        for (uint32 partIndex = 0; partIndex < request.Parts.size(); ++partIndex)
        {
            const FarBakePart& part = request.Parts[partIndex];
            const Material* material = materials.Registry().Find(part.Material);
            const Rendering::MeshGPUHandle handle = meshes.FindHandle({request.Model, part.SubmeshIndex});
            const Rendering::MeshGPUEntry* entry = handle.IsValid() ? meshes.Find(handle) : nullptr;
            Rendering::MeshGPUEntryBindings bindings{};
            if (!material || !entry || !meshes.TryGetDrawableBindings(*entry, bindings) ||
                !RecordFarCaptureDraw(services, pass, geometry, ctx, *material, *entry, bindings,
                                      FarCaptureLevelRange(*entry, strip.PartLevels[partIndex]),
                                      FrameModelMatrix(axes, request.Layout, part.NodeTransform),
                                      FarCaptureWinding(services, part.NodeTransform)))
                strip.RecordFailed->store(true);
        }
    }
    materials.Binder().EndPass(pass);
}

} // namespace

struct FarRepresentationBaker::Entry
{
    FarBakeRequest Request;
    FarBakeState State = FarBakeState::Queued;
    std::string Failure;
    FarBakeTimings Timings;
    FarMatchRecord Match;
    Clock::time_point Accepted;
};

// The pixels of one strip that a job adds to the finish, whether the finish took them, and the job's time.
struct FarStripPixels
{
    uint32 Row = 0;
    Vector<uint8> Color;
    Vector<uint8> NormalDepth;
    Vector<uint8> Surface;
    bool Added = false;
    Clock::duration ResolveTime{};
};

// The bake in flight: the strips drawn so far, their readbacks and the jobs that add them, and the finish.
struct FarBakeJob
{
    // Where a frame row is, as the frame thread sees it.
    enum class RowState : uint8
    {
        NotDrawn,
        InFlight, ///< drawn, and its readback or its job is not done
        Added,
    };

    struct Strip
    {
        uint32 Row = 0;
        std::shared_ptr<RGReadbackTicket> Color;
        std::shared_ptr<RGReadbackTicket> NormalDepth;
        std::shared_ptr<RGReadbackTicket> Surface;
        // Set by the record worker when a draw could not record from the variant the gate checked.
        std::shared_ptr<std::atomic<bool>> RecordFailed;
        // Set once the readbacks resolve: the pixels and the job that adds them to the finish.
        std::shared_ptr<FarStripPixels> Pixels;
        JobSystem::TaskHandle AddTask;
        Clock::time_point Declared;
    };

    uint64 Identity = 0;
    FarBakeRequest Request;
    // Each part's level at the switch (FarSwitchLevel), found once the meshes are resident; the strips and the check
    // draw these levels.
    Vector<uint32> PartLevels;
    // Shared with the strip jobs, so a job that outlives a restarted bake writes into its own finish.
    std::shared_ptr<FarFormFinish> Finish;
    uint32 NextRow = 0;
    Vector<RowState> Rows;
    Vector<Strip> Pending;
    uint32 Frames = 0;
    // The bake's timeline on the frame thread: the request's acceptance, its turn, its first strip, and the
    // frame that saw every row added and started the finish.
    Clock::time_point Accepted;
    Clock::time_point Turn;
    Clock::time_point FirstStrip;
    Clock::time_point RowsAdded;
    Clock::duration ReadbackTime{};
    Clock::duration ResolveTime{};
    JobSystem::TaskHandle FinishTask;
    // Written by the finish job; read once FinishTask is done. The file's maps feed the check, then the write.
    bool FinishOk = false;
    std::string FinishError;
    FarFormFile File;
    Vector<uint32> EmptyFrames;
    Clock::time_point FinishStarted;
    Clock::time_point FinishEnded;
    Clock::duration EncodeTime{};
    // The match check, from the frame that sees the finish done to the frame that sees the record.
    std::unique_ptr<FarMatchRun> Check;
    Clock::time_point CheckStarted;
    Clock::time_point CheckEnded;
    uint32 CheckPasses = 0;
    // Written by the write job; read once WriteTask is done.
    JobSystem::TaskHandle WriteTask;
    bool WriteOk = false;
    Clock::time_point WriteStarted;
    Clock::time_point WriteEnded;
    uint64 FileBytes = 0;
};

namespace
{

// Adds the pixels of one strip to the finish; runs as a job.
void AddStripPixels(FarFormFinish& finish, FarStripPixels& pixels)
{
    GE_CPU_PROFILE_SCOPE("FarBake.Resolve");
    const Clock::time_point start = Clock::now();
    pixels.Added = finish.AddStrip(pixels.Row, pixels.Color, pixels.NormalDepth, pixels.Surface);
    pixels.Color = {};
    pixels.NormalDepth = {};
    pixels.Surface = {};
    pixels.ResolveTime = Clock::now() - start;
}

// Assembles and encodes the far form once every row is added; runs as a job. The encode spreads across
// `workers` when given. It waits only on bands that started, never on a queued job, so it may run on a worker
// of the pool that the helpers use.
void RunFinish(FarBakeJob& job, TextureCookWorkers* workers)
{
    GE_CPU_PROFILE_SCOPE("FarBake.Finish");
    job.FinishStarted = Clock::now();
    job.File.Model = job.Request.Model;
    job.File.Combination = job.Request.Combination;
    job.File.Key = job.Request.Key;
    job.File.Layout = job.Request.Layout;
    job.FinishOk = job.Finish->Finish(workers, job.File.Maps, job.EmptyFrames, job.EncodeTime, job.FinishError);
    job.FinishEnded = Clock::now();
}

// Writes the checked far form once; runs as a job.
void RunWrite(FarBakeJob& job)
{
    GE_CPU_PROFILE_SCOPE("FarBake.Write");
    job.WriteStarted = Clock::now();
    job.WriteOk = WriteFarFormFile(job.Request.Output, job.File);
    if (job.WriteOk)
    {
        std::error_code ec;
        job.FileBytes = std::filesystem::file_size(job.Request.Output, ec);
    }
    job.WriteEnded = Clock::now();
}

// The record of a written bake that the frame thread collects at `collected`. Each phase is the span between
// two of the bake's time points, so the phases add up to TotalMs.
FarBakeTimings BuildRecord(const FarBakeJob& job, Clock::time_point collected)
{
    FarBakeTimings record;
    record.Frames = job.Frames;
    record.CheckPasses = job.CheckPasses;
    record.QueueMs = ToMilliseconds(job.Turn - job.Accepted);
    record.GateMs = ToMilliseconds(job.FirstStrip - job.Turn);
    record.StripsMs = ToMilliseconds(job.RowsAdded - job.FirstStrip);
    record.ReadbackMs = ToMilliseconds(job.ReadbackTime);
    record.ResolveMs = ToMilliseconds(job.ResolveTime);
    record.FinishMs = ToMilliseconds(job.FinishEnded - job.FinishStarted);
    record.EncodeMs = ToMilliseconds(job.EncodeTime);
    record.AssembleMs = ToMilliseconds(job.FinishEnded - job.FinishStarted - job.EncodeTime);
    record.CheckMs = ToMilliseconds(job.CheckEnded - job.CheckStarted);
    record.WriteMs = ToMilliseconds(job.WriteEnded - job.WriteStarted);
    record.HandOffMs = ToMilliseconds((job.FinishStarted - job.RowsAdded) + (job.CheckStarted - job.FinishEnded) +
                                      (job.WriteStarted - job.CheckEnded) + (collected - job.WriteEnded));
    record.TotalMs = ToMilliseconds(collected - job.Accepted);
    record.FileBytes = job.FileBytes;
    return record;
}

bool IsEveryRowAdded(const FarBakeJob& job)
{
    return std::all_of(job.Rows.begin(), job.Rows.end(),
                       [](FarBakeJob::RowState state) { return state == FarBakeJob::RowState::Added; });
}

// Waits for the jobs a bake handed its strips to. Never called on a worker of the job system.
void WaitForStripJobs(FarBakeJob& job)
{
    for (FarBakeJob::Strip& strip : job.Pending)
        if (strip.AddTask.IsValid())
            strip.AddTask.Wait();
}

// Each part's level at the switch. Every part's mesh is resident (CheckReadiness).
Vector<uint32> FindPartLevels(Rendering::MeshGPURegistry& meshes, const FarBakeRequest& request)
{
    Vector<uint32> levels;
    levels.reserve(request.Parts.size());
    for (const FarBakePart& part : request.Parts)
    {
        const Rendering::MeshGPUEntry* entry = meshes.Find(meshes.FindHandle({request.Model, part.SubmeshIndex}));
        levels.push_back(entry ? FarSwitchLevel(*entry, request.Layout, part.NodeTransform, request.SwitchSizePx,
                                                request.Levels)
                               : 0u);
    }
    return levels;
}

} // namespace

FarCombination DefaultFarCombination(const ModelRenderResources& resources)
{
    FarCombination combination;
    if (resources.materialState)
        combination.Materials.assign(resources.materialState->FollowMaterials.begin(),
                                     resources.materialState->FollowMaterials.end());
    return combination;
}

FarLevelReference FarLevelReferenceOf(const RenderServices& services)
{
    // The Game class, which a built game draws with, at the reference height.
    const ViewSseScales sse =
        services.ComputeClassSseScales(Rendering::ViewPurpose::Game, Rendering::kLodSseFallbackViewportH);
    FarLevelReference levels;
    levels.Mode = services.GetMeshGPURegistry().GetLodSelectionMode();
    levels.SseToCoverage = sse.Default;
    levels.SseToCoverageTight = sse.Tight;
    levels.DensityBudget = sse.DensityBudget;
    return levels;
}

FarRepresentationBaker::FarRepresentationBaker(RenderServices& services, TextureCookWorkers* workers)
    : m_Services(services), m_ServicesAlive(services.LifetimeToken()), m_Workers(workers), m_Card(GUID::Generate())
{
    m_Services.GetMeshGPURegistry().RegisterSubmesh({m_Card, 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv());
}

FarRepresentationBaker::~FarRepresentationBaker()
{
    if (m_Active)
    {
        WaitForStripJobs(*m_Active);
        if (m_Active->FinishTask.IsValid())
            m_Active->FinishTask.Wait();
        if (m_Active->WriteTask.IsValid())
            m_Active->WriteTask.Wait();
        m_Active.reset();
    }
    if (RenderServices::IsAlive(m_ServicesAlive))
    {
        m_Services.GetMeshGPURegistry().UnregisterSubmesh({m_Card, 0u});
        if (m_ViewId != 0)
            m_Services.Views().ReleaseView(m_ViewId);
        if (m_CameraId != 0)
            m_Services.Views().ReleaseCamera(m_CameraId);
    }
}

FarRepresentationBaker::Entry* FarRepresentationBaker::FindEntry(uint64 identity)
{
    std::unique_ptr<Entry>* entry = m_Entries.Find(identity);
    return entry ? entry->get() : nullptr;
}

const FarRepresentationBaker::Entry* FarRepresentationBaker::FindEntry(uint64 identity) const
{
    const std::unique_ptr<Entry>* entry = m_Entries.Find(identity);
    return entry ? entry->get() : nullptr;
}

void FarRepresentationBaker::Request(FarBakeRequest request)
{
    const uint64 identity = ComputeFarIdentityHash(request.Model, request.Combination);
    // A newer request of the far form in flight restarts it from its first strip. Its strip jobs, if any,
    // finish into the finish they share and are dropped with it.
    if (m_Active && m_Active->Identity == identity && !m_Active->FinishTask.IsValid())
        m_Active.reset();
    auto entry = std::make_unique<Entry>();
    entry->Request = std::move(request);
    entry->Accepted = Clock::now();
    m_Entries.InsertOrAssign(identity, std::move(entry));
    if (std::find(m_Queue.begin(), m_Queue.end(), identity) == m_Queue.end() &&
        !(m_Active && m_Active->Identity == identity))
        m_Queue.push_back(identity);
}

void FarRepresentationBaker::SetNeed(const GUID& model, const FarCombination& combination, float need)
{
    if (Entry* entry = FindEntry(ComputeFarIdentityHash(model, combination)))
        entry->Request.Need = need;
}

bool FarRepresentationBaker::Withdraw(const GUID& model, const FarCombination& combination)
{
    const uint64 identity = ComputeFarIdentityHash(model, combination);
    m_Entries.Erase(identity);
    std::erase(m_Queue, identity);
    if (!m_Active || m_Active->Identity != identity)
        return false;
    if (m_Active->FinishTask.IsValid())
        return true;
    // Its strip jobs finish into the finish they share and are dropped with it.
    m_Active.reset();
    return false;
}

bool FarRepresentationBaker::IsFinishing(const GUID& model, const FarCombination& combination) const
{
    return m_Active && m_Active->Identity == ComputeFarIdentityHash(model, combination) &&
           m_Active->FinishTask.IsValid();
}

FarBakeState FarRepresentationBaker::GetState(const GUID& model, const FarCombination& combination) const
{
    const Entry* entry = FindEntry(ComputeFarIdentityHash(model, combination));
    return entry ? entry->State : FarBakeState::None;
}

std::string FarRepresentationBaker::GetFailure(const GUID& model, const FarCombination& combination) const
{
    const Entry* entry = FindEntry(ComputeFarIdentityHash(model, combination));
    return entry && entry->State == FarBakeState::Failed ? entry->Failure : std::string{};
}

FarBakeTimings FarRepresentationBaker::GetTimings(const GUID& model, const FarCombination& combination) const
{
    const Entry* entry = FindEntry(ComputeFarIdentityHash(model, combination));
    return entry && entry->State == FarBakeState::Baked ? entry->Timings : FarBakeTimings{};
}

FarMatchRecord FarRepresentationBaker::GetMatch(const GUID& model, const FarCombination& combination) const
{
    const Entry* entry = FindEntry(ComputeFarIdentityHash(model, combination));
    return entry && entry->State == FarBakeState::Baked ? entry->Match : FarMatchRecord{};
}

bool FarRepresentationBaker::ComputeImpostorProgramKey(const GUID& model, uint64 identity, std::string& key,
                                                       std::string& error)
{
    Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    const Rendering::MeshGPUHandle handle = meshes.FindHandle({m_Card, 0u});
    const Rendering::MeshGPUEntry* card = handle.IsValid() ? meshes.Find(handle) : nullptr;
    Rendering::MeshGPUEntryBindings bindings{};
    if (!card || !meshes.TryGetDrawableBindings(*card, bindings))
    {
        error.clear();
        return false;
    }
    return FarFormMaterial::ComputeCaptureProgramKey(m_Services, model, identity, FarFormMaterialUse::Check, *card,
                                                     bindings, key, error);
}

void FarRepresentationBaker::EnsureView()
{
    if (m_CameraId == 0)
        m_CameraId = m_Services.Views().AllocateCamera("FarBake.Camera");
    if (m_ViewId == 0)
        m_ViewId = m_Services.Views().AllocateView("FarBake.View", m_CameraId, Rendering::ViewPurpose::UtilityCapture,
                                                    Rendering::ViewParticipation::OnDemand);
}

void FarRepresentationBaker::StartNext()
{
    std::erase_if(m_Queue, [this](uint64 identity) { return !FindEntry(identity); });
    if (m_Queue.empty() || m_Active)
        return;
    // The first of the largest need: the queue holds the requests in their order.
    const auto next = std::max_element(m_Queue.begin(), m_Queue.end(), [this](uint64 left, uint64 right)
                                       { return FindEntry(left)->Request.Need < FindEntry(right)->Request.Need; });
    const uint64 identity = *next;
    m_Queue.erase(next);
    const Entry& entry = *FindEntry(identity);
    auto job = std::make_unique<FarBakeJob>();
    job->Identity = identity;
    job->Request = entry.Request;
    job->Finish = std::make_shared<FarFormFinish>(job->Request.Layout);
    job->Rows.assign(job->Request.Layout.FrameCount, FarBakeJob::RowState::NotDrawn);
    job->Accepted = entry.Accepted;
    job->Turn = Clock::now();
    m_Active = std::move(job);
}

FarBakeState FarRepresentationBaker::CheckReadiness(FarBakeJob& job, std::string& failure)
{
    GE_CPU_PROFILE_SCOPE("FarBake.CheckReadiness");
    MaterialSystem& materials = m_Services.Materials();
    Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    FarBakeState state = FarBakeState::Baking;
    for (const FarBakePart& part : job.Request.Parts)
    {
        const Material* material = materials.Registry().Find(part.Material);
        if (!material || !material->GetGraphicsPipelineId().IsValid())
            return FarBakeState::WaitingForVariants;
        if (!m_Services.Textures().IsMaterialTextureBindingComplete(part.Material))
            state = FarBakeState::WaitingForTextures;
        const Rendering::MeshGPUHandle handle = meshes.FindHandle({job.Request.Model, part.SubmeshIndex});
        const Rendering::MeshGPUEntry* entry = handle.IsValid() ? meshes.Find(handle) : nullptr;
        Rendering::MeshGPUEntryBindings bindings{};
        if (!entry || !meshes.IsFlushResident(*entry) || !meshes.TryGetDrawableBindings(*entry, bindings))
            return FarBakeState::WaitingForMeshes;
        if (Rendering::IsSkinned(entry->vertexFlags))
        {
            failure = std::format("submesh {} is skinned; an impostor bakes static meshes only", part.SubmeshIndex);
            return FarBakeState::Failed;
        }
        if (!IsFarCaptureVariantReady(m_Services, *material, *entry, bindings,
                                      FarCaptureWinding(m_Services, part.NodeTransform)))
            return FarBakeState::WaitingForVariants;
    }
    return state;
}

bool FarRepresentationBaker::DeclareStrip(RG::RGFrame& frame, FarBakeJob& job)
{
    GE_CPU_PROFILE_SCOPE("FarBake.DeclareStrip");
    EnsureView();
    const FarFormLayout& layout = job.Request.Layout;
    const uint32 frameSide = layout.FrameSize * FarFormFinish::kSupersample;
    const uint32 row = job.NextRow;
    const std::string stem = std::format("FarBake:{}:", job.Request.Model.ToString());
    const FarCaptureTargets targets = CreateFarCaptureTargets(frame, stem, layout.FrameCount * frameSide, frameSide);
    if (!targets.IsValid())
        return false;

    const Rendering::CameraData camera = CaptureCamera(layout.SphereRadius);
    const float nearPlane = layout.SphereRadius;
    const float farPlane = 3.0f * layout.SphereRadius;
    m_Services.Views().SetCameraData(m_CameraId, camera, {nearPlane, farPlane});
    ResolvedPassResources resources;
    if (!BuildFarCaptureResources(frame, m_Services, camera, nearPlane, farPlane, frameSide, resources))
        return false;

    const std::string passName = stem + std::format("Row{}", row);
    StripPass strip{job.Request, job.PartLevels, row, frameSide, std::move(resources),
                    std::make_shared<std::atomic<bool>>(false)};
    const std::shared_ptr<std::atomic<bool>> recordFailed = strip.RecordFailed;
    AddFarCapturePass(frame, passName, targets,
                      [&services = m_Services, viewId = m_ViewId, strip = std::move(strip)](RG::RGContext& ctx) mutable
                      { RecordStrip(services, viewId, ctx, strip); });

    Rendering::IDevice* device = m_Services.GetDevice();
    FarBakeJob::Strip pending;
    pending.Row = row;
    pending.RecordFailed = recordFailed;
    pending.Declared = Clock::now();
    pending.Color = RequestTextureReadbackRG(device, frame, targets.Color, (stem + "ColorReadback").c_str());
    pending.NormalDepth =
        RequestTextureReadbackRG(device, frame, targets.NormalDepth, (stem + "NormalDepthReadback").c_str());
    pending.Surface = RequestTextureReadbackRG(device, frame, targets.Surface, (stem + "ExtraReadback").c_str());
    if (!pending.Color || !pending.NormalDepth || !pending.Surface)
        return false;
    job.Pending.push_back(std::move(pending));
    return true;
}

void FarRepresentationBaker::CollectReadbacks(FarBakeJob& job)
{
    GE_CPU_PROFILE_SCOPE("FarBake.CollectReadbacks");
    for (auto it = job.Pending.begin(); it != job.Pending.end();)
    {
        FarBakeJob::Strip& strip = *it;
        if (strip.AddTask.IsValid())
        {
            if (!strip.AddTask.IsDone())
            {
                ++it;
                continue;
            }
            job.ResolveTime += strip.Pixels->ResolveTime;
            job.Rows[strip.Row] = strip.Pixels->Added ? FarBakeJob::RowState::Added : FarBakeJob::RowState::NotDrawn;
            if (!strip.Pixels->Added)
                job.NextRow = std::min(job.NextRow, strip.Row); // a capture of the wrong size: draw it again
            it = job.Pending.erase(it);
            continue;
        }
        // The three readbacks of a strip ride one submission, so they resolve together.
        ViewReadbackResult color, normalDepth, surface;
        if (!strip.Color->TryGet(color) && !strip.Color->IsConsumed())
        {
            ++it; // not submitted, or the GPU has not finished the copy
            continue;
        }
        const bool got = !color.pixels.empty() && strip.NormalDepth->TryGet(normalDepth) && strip.Surface->TryGet(surface);
        if (!got || strip.RecordFailed->load())
        {
            job.Rows[strip.Row] = FarBakeJob::RowState::NotDrawn;
            job.NextRow = std::min(job.NextRow, strip.Row); // draw the strip again
            it = job.Pending.erase(it);
            continue;
        }
        job.ReadbackTime += Clock::now() - strip.Declared;
        // The frame thread only hands the bytes over: the resolve, the dilation and both chains run on a job.
        strip.Pixels = std::make_shared<FarStripPixels>();
        strip.Pixels->Row = strip.Row;
        strip.Pixels->Color = std::move(color.pixels);
        strip.Pixels->NormalDepth = std::move(normalDepth.pixels);
        strip.Pixels->Surface = std::move(surface.pixels);
        strip.AddTask = EngineCore::GetInstance().GetJobSystem().Submit(
            [finish = job.Finish, pixels = strip.Pixels] { AddStripPixels(*finish, *pixels); });
        ++it;
    }
}

void FarRepresentationBaker::StartFinish()
{
    FarBakeJob* job = m_Active.get();
    FindEntry(job->Identity)->State = FarBakeState::Finishing;
    job->RowsAdded = Clock::now();
    job->FinishTask =
        EngineCore::GetInstance().GetJobSystem().Submit([job, workers = m_Workers] { RunFinish(*job, workers); });
}

bool FarRepresentationBaker::RequeueIfSuperseded()
{
    FarBakeJob& job = *m_Active;
    Entry* entry = FindEntry(job.Identity);
    if (entry && entry->Request.Key == job.Request.Key)
        return false;
    // A newer request came while this one finished or was checked: bake it next.
    if (entry && std::find(m_Queue.begin(), m_Queue.end(), job.Identity) == m_Queue.end())
        m_Queue.push_back(job.Identity);
    m_Active.reset();
    return true;
}

void FarRepresentationBaker::Fail(const std::string& failure)
{
    if (Entry* entry = FindEntry(m_Active->Identity))
    {
        entry->State = FarBakeState::Failed;
        entry->Failure = failure;
    }
    Logger::Log::Warning("Impostor of model {} failed: {}", m_Active->Request.Model.ToString(), failure);
    m_Active.reset();
}

void FarRepresentationBaker::CompleteFinish()
{
    if (RequeueIfSuperseded())
        return;
    FarBakeJob& job = *m_Active;
    if (!job.FinishOk)
    {
        Fail(job.FinishError);
        return;
    }
    FindEntry(job.Identity)->State = FarBakeState::Checking;
    job.CheckStarted = Clock::now();
    job.Check = std::make_unique<FarMatchRun>(job.Request, job.PartLevels, m_Card, job.File.Maps);
}

void FarRepresentationBaker::AdvanceCheck(RG::RGFrame& frame)
{
    if (RequeueIfSuperseded())
        return;
    EnsureView();
    FarBakeJob& job = *m_Active;
    std::string failure;
    const FarMatchRun::Step step = job.Check->Advance(frame, m_Services, m_ViewId, m_CameraId, failure);
    job.CheckPasses = job.Check->PassesDeclared();
    if (step == FarMatchRun::Step::Failed)
    {
        Fail(failure);
        return;
    }
    if (step != FarMatchRun::Step::Done)
        return;
    job.CheckEnded = Clock::now();
    job.File.Match = job.Check->Record();
    job.Check.reset();
    job.WriteTask = EngineCore::GetInstance().GetJobSystem().Submit([&job] { RunWrite(job); });
}

void FarRepresentationBaker::CompleteWrite()
{
    if (RequeueIfSuperseded())
        return;
    FarBakeJob& job = *m_Active;
    if (!job.WriteOk)
    {
        Fail(std::format("cannot write '{}'", PathToUtf8(job.Request.Output)));
        return;
    }
    Entry* entry = FindEntry(job.Identity);
    entry->State = FarBakeState::Baked;
    entry->Failure.clear();
    entry->Timings = BuildRecord(job, Clock::now());
    entry->Match = job.File.Match;
    const std::string modelName = job.Request.Model.ToString();
    for (uint32 frame : job.EmptyFrames)
    {
        const Vector3 direction = FarFrameDirection(frame % job.Request.Layout.FrameCount,
                                                    frame / job.Request.Layout.FrameCount,
                                                    job.Request.Layout.FrameCount);
        Logger::Log::Warning("Impostor of model {}: frame {} (direction {:.3f}, {:.3f}, {:.3f}) shows nothing",
                             modelName, frame, direction.x, direction.y, direction.z);
    }
    m_Active.reset();
}

void FarRepresentationBaker::DeclareFrame(RG::RGFrame& frame)
{
    if (m_Active && m_Active->WriteTask.IsValid())
    {
        if (!m_Active->WriteTask.IsDone())
            return;
        CompleteWrite();
    }
    else if (m_Active && m_Active->FinishTask.IsValid() && !m_Active->Check)
    {
        if (!m_Active->FinishTask.IsDone())
            return;
        CompleteFinish();
    }
    if (m_Active && m_Active->Check)
    {
        AdvanceCheck(frame);
        return;
    }
    if (m_Active && m_Active->WriteTask.IsValid())
        return;
    if (!m_Active)
        StartNext();
    if (!m_Active)
        return;

    FarBakeJob& job = *m_Active;
    Entry* entry = FindEntry(job.Identity);
    CollectReadbacks(job);
    if (job.Pending.empty() && IsEveryRowAdded(job))
    {
        StartFinish();
        return;
    }
    if (job.NextRow >= job.Request.Layout.FrameCount)
        return; // waiting for the last readbacks and strip jobs

    std::string failure;
    const FarBakeState readiness = CheckReadiness(job, failure);
    if (readiness == FarBakeState::Failed)
    {
        entry->State = FarBakeState::Failed;
        entry->Failure = failure;
        Logger::Log::Warning("Impostor of model {} failed: {}", job.Request.Model.ToString(), failure);
        m_Active.reset();
        return;
    }
    entry->State = readiness;
    if (readiness != FarBakeState::Baking)
        return;
    if (job.PartLevels.empty())
        job.PartLevels = FindPartLevels(m_Services.GetMeshGPURegistry(), job.Request);
    if (job.Frames == 0)
        job.FirstStrip = Clock::now();
    if (DeclareStrip(frame, job))
    {
        job.Rows[job.NextRow] = FarBakeJob::RowState::InFlight;
        ++job.Frames;
        ++job.NextRow;
        while (job.NextRow < job.Request.Layout.FrameCount && job.Rows[job.NextRow] != FarBakeJob::RowState::NotDrawn)
            ++job.NextRow;
    }
}

} // namespace GameEngine::Engine::Renderer
