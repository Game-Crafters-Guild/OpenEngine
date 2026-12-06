#include "FarMatchRun.h"

#include "AssetCore/PathNormalization.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Engine/Rendering/FarRepresentation/FarMatchCheck.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "FarFormMaterial.h"
#include "FarMatchMeasures.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

namespace
{

namespace RG = ::GameEngine::Rendering::RenderGraph;
using ::GameEngine::Rendering::RequestTextureReadbackRG;
using ::GameEngine::Rendering::RGReadbackTicket;
using ::GameEngine::Rendering::ViewReadbackResult;

// What one pass's scoring job reads and writes: the targets read back (color only away from the anchor), and one
// score per direction.
struct FarMatchPassScores
{
    Vector<uint8> Color;
    Vector<uint8> NormalDepth;
    Vector<uint8> Surface;
    uint32 Width = 0;
    uint32 Tile = 0;
    uint32 SizePx = 0;
    Vector<FarFrameAxes> Axes;
    Vector<FarMatchScore> Scores;
};

// Resolves and scores each direction's two tiles; runs as a job.
void ScorePass(FarMatchPassScores& pass)
{
    GE_CPU_PROFILE_SCOPE("FarBake.CheckScore");
    // The meshes' tiles hold unit normals; the far quad's tiles, below them, hold the unnormalized mean normals.
    const FarCaptureSamples meshes{pass.Color, pass.NormalDepth, pass.Surface, pass.Width, false};
    const FarCaptureSamples farQuad{pass.Color, pass.NormalDepth, pass.Surface, pass.Width, true};
    pass.Scores.reserve(pass.Axes.size());
    for (uint32 index = 0; index < pass.Axes.size(); ++index)
        pass.Scores.push_back(
            ScoreFarMatch(ResolveFarCapture(meshes, index * pass.Tile, 0u, pass.SizePx, pass.Axes[index]),
                          ResolveFarCapture(farQuad, index * pass.Tile, pass.Tile, pass.SizePx, pass.Axes[index])));
    pass.Color = {};
    pass.NormalDepth = {};
    pass.Surface = {};
}

bool HasNoProgram(const FarMatchPart& part)
{
    return !part.DrawMaterial->GetGraphicsPipelineId().IsValid();
}

// True when `entry` records a failed compile of `material`: the same name, surface shader and material file.
bool IsCompileFailureOf(const ShaderCompileErrorLog::Entry& entry, const Material& material)
{
    return entry.MaterialName == material.GetName() &&
           entry.SurfaceShaderPath == material.GetCompileSpec().surfaceShaderPath &&
           AssetPaths::NormalizeForRegistryKey(entry.MaterialAssetPath) ==
               AssetPaths::NormalizeForRegistryKey(material.GetMaterialAssetPath());
}

// The failure of the first part whose material has no program, no base compile in flight, and a failed compile in
// `errors` (one snapshot of MaterialSystem::ShaderErrors); empty while each part can still become ready.
std::string PartCompileFailure(MaterialSystem& materials, std::span<const FarMatchPart> parts,
                               std::span<const ShaderCompileErrorLog::Entry> errors)
{
    for (const FarMatchPart& part : parts)
    {
        if (!HasNoProgram(part) || materials.IsBaseCompileInFlight(part.DrawMaterial->GetGuid()))
            continue;
        for (const ShaderCompileErrorLog::Entry& entry : errors)
            if (IsCompileFailureOf(entry, *part.DrawMaterial))
                return std::format("the material '{}' did not compile its shader '{}': {}", entry.MaterialName,
                                   entry.SurfaceShaderPath, entry.Errors.empty() ? "no message" : entry.Errors.front());
    }
    return {};
}

// The entry of submesh `submesh` of `model` and its bindings into `part`; false until it is resident and drawable.
bool FindDrawableEntry(Rendering::MeshGPURegistry& meshes, const GUID& model, uint32 submesh, FarMatchPart& part)
{
    const Rendering::MeshGPUHandle handle = meshes.FindHandle({model, submesh});
    part.Entry = handle.IsValid() ? meshes.Find(handle) : nullptr;
    return part.Entry && meshes.IsFlushResident(*part.Entry) && meshes.TryGetDrawableBindings(*part.Entry, part.Bindings);
}

// What a pass records: its parts, the model matrix of each of its directions, and its buffers.
struct FarMatchPassRecord
{
    Vector<FarMatchPart> Reference;
    Vector<FarMatchPart> Candidate;
    Vector<Mathematics::Matrix4x4> Models;
    uint32 Tile = 0;
    ResolvedPassResources Resources;
    std::shared_ptr<std::atomic<bool>> RecordFailed;
};

void RecordPass(RenderServices& services, Rendering::ViewId viewId, RG::RGContext& ctx, FarMatchPassRecord& pass)
{
    RecordFarMatchTiles(services, viewId, ctx, std::move(pass.Resources), pass.Reference, pass.Candidate, pass.Models,
                        pass.Tile, *pass.RecordFailed);
}

} // namespace

// One pass of the check: a run of directions at one ladder size, its readbacks and its scoring job.
struct FarMatchRun::Pass
{
    uint32 Size = 0;
    uint32 FirstDirection = 0;
    uint32 Count = 0;
    bool Declared = false;
    bool Scored = false;
    std::shared_ptr<RGReadbackTicket> Color;
    std::shared_ptr<RGReadbackTicket> NormalDepth;
    std::shared_ptr<RGReadbackTicket> Surface;
    std::shared_ptr<std::atomic<bool>> RecordFailed;
    std::shared_ptr<FarMatchPassScores> Scores;
    JobSystem::TaskHandle ScoreTask;
};

FarMatchRun::FarMatchRun(const FarBakeRequest& request, Vector<uint32> partLevels, const GUID& card,
                         const FarFormMaps& maps)
    : m_Request(request), m_PartLevels(std::move(partLevels)), m_Card(card), m_Maps(maps)
{
    m_Record.SwitchSizePx = request.SwitchSizePx;
    m_Record.StepsPerOctave = kFarMatchLadder.StepsPerOctave;
    m_Record.FloorPx = kFarMatchLadder.FloorPx;
    const Vector<float> sizes = FarMatchLadder(request.SwitchSizePx, kFarMatchLadder);
    for (std::size_t index = 0; index < sizes.size(); ++index)
    {
        FarMatchSizeRecord size;
        size.SizePx = sizes[index];
        m_Record.Sizes.push_back(size);
        const uint32 sizePx = static_cast<uint32>(std::max(1l, std::lround(sizes[index])));
        m_Views.push_back(MakeFarMatchView(request.Layout.SphereRadius, sizePx));
        if (sizes[index] == request.SwitchSizePx)
        {
            m_AnchorSize = index;
            m_HasAnchor = true;
        }
        const uint32 perPass = FarMatchDirectionsPerPass(m_Views.back().Tile);
        for (uint32 first = 0; first < kFarMatchDirectionCount; first += perPass)
        {
            auto pass = std::make_unique<Pass>();
            pass->Size = static_cast<uint32>(index);
            pass->FirstDirection = first;
            pass->Count = std::min(perPass, kFarMatchDirectionCount - first);
            m_Passes.push_back(std::move(pass));
        }
    }
}

FarMatchRun::~FarMatchRun()
{
    for (const std::unique_ptr<Pass>& pass : m_Passes)
        if (pass->ScoreTask.IsValid())
            pass->ScoreTask.Wait();
}

FarMatchRun::Step FarMatchRun::Advance(RG::RGFrame& frame, RenderServices& services, Rendering::ViewId viewId,
                                       Rendering::CameraId cameraId, std::string& failure)
{
    GE_CPU_PROFILE_SCOPE("FarBake.Check");
    if (m_Passes.empty())
        return Step::Done;
    if (!m_Material)
    {
        std::string error;
        m_Material = FarFormMaterial::Create(services, m_Request.Model, m_Request.Key.Identity,
                                             FarFormMaterialUse::Check, m_Request.Layout, m_Maps, error);
        if (!m_Material)
        {
            failure = std::format("the material of the check cannot be made, because {}", error);
            return Step::Failed;
        }
    }
    for (const std::unique_ptr<Pass>& pass : m_Passes)
        if (pass->Declared && !pass->Scored)
            Collect(*pass);
    if (std::all_of(m_Passes.begin(), m_Passes.end(), [](const std::unique_ptr<Pass>& pass) { return pass->Scored; }))
    {
        // Every pass that drew the far material has read back, so its graphs have run.
        m_Material.reset();
        return Step::Done;
    }
    const auto next = std::find_if(m_Passes.begin(), m_Passes.end(),
                                   [](const std::unique_ptr<Pass>& pass) { return !pass->Declared; });
    if (next == m_Passes.end())
        return Step::Running; // waiting for readbacks and scoring jobs
    Vector<FarMatchPart> reference;
    Vector<FarMatchPart> candidate;
    if (!FindParts(services, reference, candidate, failure))
        return failure.empty() ? Step::Running : Step::Failed;
    if (std::any_of(reference.begin(), reference.end(), HasNoProgram) ||
        std::any_of(candidate.begin(), candidate.end(), HasNoProgram))
    {
        const std::vector<ShaderCompileErrorLog::Entry> errors = services.Materials().ShaderErrors().Snapshot();
        for (const Vector<FarMatchPart>* parts : {&reference, &candidate})
        {
            failure = PartCompileFailure(services.Materials(), *parts, errors);
            if (!failure.empty())
                return Step::Failed;
        }
    }
    if (!ArePartsReady(services, reference) || !ArePartsReady(services, candidate))
        return Step::Running;
    if (DeclarePass(frame, services, viewId, cameraId, **next, std::move(reference), std::move(candidate)))
        ++m_PassesDeclared;
    return Step::Running;
}

bool FarMatchRun::FindParts(RenderServices& services, Vector<FarMatchPart>& reference, Vector<FarMatchPart>& candidate,
                            std::string& failure) const
{
    MaterialSystem& materials = services.Materials();
    Rendering::MeshGPURegistry& meshes = services.GetMeshGPURegistry();
    for (uint32 partIndex = 0; partIndex < m_Request.Parts.size(); ++partIndex)
    {
        const FarBakePart& source = m_Request.Parts[partIndex];
        FarMatchPart part;
        part.DrawMaterial = materials.Registry().Find(source.Material);
        if (!part.DrawMaterial || !FindDrawableEntry(meshes, m_Request.Model, source.SubmeshIndex, part))
        {
            failure = std::format("the material or the mesh of submesh {} left the renderer during the check",
                                  source.SubmeshIndex);
            return false;
        }
        part.Range = FarCaptureLevelRange(*part.Entry, m_PartLevels[partIndex]);
        part.Node = source.NodeTransform;
        part.Winding = FarCaptureWinding(services, source.NodeTransform);
        reference.push_back(part);
    }
    FarMatchPart card;
    card.DrawMaterial = materials.Registry().Find(m_Material->GetGuid());
    if (!card.DrawMaterial || !FindDrawableEntry(meshes, m_Card, 0u, card))
        return false; // the card's upload has not landed yet
    card.Range = FarCaptureLevelRange(*card.Entry, 0u);
    card.Winding = FarCaptureWinding(services, card.Node);
    candidate.push_back(card);
    return true;
}

bool FarMatchRun::ArePartsReady(RenderServices& services, const Vector<FarMatchPart>& parts) const
{
    for (const FarMatchPart& part : parts)
        if (!part.DrawMaterial->GetGraphicsPipelineId().IsValid() ||
            !services.Textures().IsMaterialTextureBindingComplete(part.DrawMaterial->GetGuid()) ||
            !IsFarCaptureVariantReady(services, *part.DrawMaterial, *part.Entry, part.Bindings, part.Winding))
            return false;
    return true;
}

bool FarMatchRun::DeclarePass(RG::RGFrame& frame, RenderServices& services, Rendering::ViewId viewId,
                              Rendering::CameraId cameraId, Pass& pass, Vector<FarMatchPart> reference,
                              Vector<FarMatchPart> candidate)
{
    const FarMatchView& view = m_Views[pass.Size];
    const std::string stem = std::format("FarCheck:{}:", m_Request.Model.ToString());
    const FarCaptureTargets targets = CreateFarCaptureTargets(frame, stem, pass.Count * view.Tile, 2u * view.Tile);
    if (!targets.IsValid())
        return false;
    services.Views().SetCameraData(cameraId, view.Camera, {view.NearPlane, view.FarPlane});
    FarMatchPassRecord record;
    if (!BuildFarCaptureResources(frame, services, view.Camera, view.NearPlane, view.FarPlane, view.Tile,
                                  record.Resources))
        return false;
    const Vector<Mathematics::Vector3>& directions = FarMatchDirections();
    auto scores = std::make_shared<FarMatchPassScores>();
    scores->Tile = view.Tile;
    scores->SizePx = view.SizePx;
    for (uint32 index = 0; index < pass.Count; ++index)
    {
        scores->Axes.push_back(FarFrameAxesFor(directions[pass.FirstDirection + index]));
        record.Models.push_back(FarMatchModelMatrix(scores->Axes.back(), m_Request.Layout, view.Distance));
    }
    record.Reference = std::move(reference);
    record.Candidate = std::move(candidate);
    record.Tile = view.Tile;
    record.RecordFailed = std::make_shared<std::atomic<bool>>(false);
    pass.RecordFailed = record.RecordFailed;
    AddFarCapturePass(frame, stem + std::format("Size{}Pass{}", view.SizePx, pass.FirstDirection), targets,
                      [&services, viewId, record = std::move(record)](RG::RGContext& ctx) mutable
                      { RecordPass(services, viewId, ctx, record); });

    // The scores at every size read color and coverage; only M4 at the anchor reads the normals.
    Rendering::IDevice* device = services.GetDevice();
    pass.Color = RequestTextureReadbackRG(device, frame, targets.Color, (stem + "ColorReadback").c_str());
    const bool anchor = m_HasAnchor && pass.Size == m_AnchorSize;
    if (anchor)
    {
        pass.NormalDepth =
            RequestTextureReadbackRG(device, frame, targets.NormalDepth, (stem + "NormalDepthReadback").c_str());
        pass.Surface = RequestTextureReadbackRG(device, frame, targets.Surface, (stem + "ExtraReadback").c_str());
    }
    pass.Scores = std::move(scores);
    pass.Declared = pass.Color && (!anchor || (pass.NormalDepth && pass.Surface));
    return pass.Declared;
}

void FarMatchRun::Collect(Pass& pass)
{
    if (pass.ScoreTask.IsValid())
    {
        if (!pass.ScoreTask.IsDone())
            return;
        Fold(pass);
        pass.ScoreTask = {};
        pass.Scores.reset();
        pass.Scored = true;
        return;
    }
    // The readbacks of a pass ride one submission, so they resolve together.
    ViewReadbackResult color, normalDepth, surface;
    if (!pass.Color->TryGet(color) && !pass.Color->IsConsumed())
        return;
    const bool surfaces = pass.NormalDepth != nullptr;
    const bool got = !color.pixels.empty() &&
                     (!surfaces || (pass.NormalDepth->TryGet(normalDepth) && pass.Surface->TryGet(surface)));
    if (!got || pass.RecordFailed->load())
    {
        pass.Declared = false; // draw the pass again
        return;
    }
    pass.Scores->Color = std::move(color.pixels);
    pass.Scores->NormalDepth = std::move(normalDepth.pixels);
    pass.Scores->Surface = std::move(surface.pixels);
    pass.Scores->Width = color.width;
    pass.ScoreTask =
        EngineCore::GetInstance().GetJobSystem().Submit([scores = pass.Scores] { ScorePass(*scores); });
}

void FarMatchRun::Fold(const Pass& pass)
{
    FarMatchSizeRecord& size = m_Record.Sizes[pass.Size];
    for (uint32 index = 0; index < pass.Scores->Scores.size(); ++index)
    {
        const FarMatchScore& score = pass.Scores->Scores[index];
        const uint32 direction = pass.FirstDirection + index;
        if (!FoldFarMatchScore(size, score, direction) || !m_HasAnchor || pass.Size != m_AnchorSize)
            continue;
        const float response = score.NormalResponseDifference();
        if (std::fabs(response) > std::fabs(m_Record.NormalResponse))
        {
            m_Record.NormalResponse = response;
            m_Record.NormalResponseDirection = direction;
        }
    }
}

} // namespace GameEngine::Engine::Renderer
