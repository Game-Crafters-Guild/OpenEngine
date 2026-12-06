#include "FarRepresentation/FarRepresentationBakeService.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <format>
#include <functional>
#include <mutex>

namespace GameEngine::Editor
{

namespace
{

// The vertex position as the placement puts it; the vertex layout stores a position as three floats.
Mathematics::Vector3 TransformPoint(const Mathematics::Matrix4x4& placement, const float (&position)[3])
{
    return placement.TransformPoint(Mathematics::Vector3(position[0], position[1], position[2]));
}

// The node transforms that place submesh `mesh` in the model: its own node and every extra placement.
Vector<Mathematics::Matrix4x4> Placements(const Mesh& mesh)
{
    Vector<Mathematics::Matrix4x4> placements{Mathematics::Matrix4x4::FromColumnMajor(mesh.SourceNodeTransform)};
    for (const MeshPlacement& placement : mesh.ExtraPlacements)
        placements.push_back(Mathematics::Matrix4x4::FromColumnMajor(placement.SourceNodeTransform));
    return placements;
}

// Calls `visit` with every drawn LOD0 vertex of the combination as the model places it.
void ForEachDrawnVertex(const ModelAsset& model, const FarCombination& combination,
                        const std::function<void(const Mathematics::Vector3&)>& visit)
{
    const Vector<Mesh>& meshes = model.GetMeshes();
    for (uint32 submesh = 0; submesh < meshes.size() && submesh < combination.Materials.size(); ++submesh)
    {
        if (combination.Materials[submesh].IsNull())
            continue;
        for (const Mathematics::Matrix4x4& placement : Placements(meshes[submesh]))
            for (const Vertex& vertex : meshes[submesh].Vertices)
                visit(TransformPoint(placement, vertex.Position));
    }
}

// The sphere every frame is fitted to: centered on the box of the drawn LOD0 vertices as the model
// places them, its radius the farthest of those vertices from the center. Two passes, no vertex copy.
bool FitSphere(const ModelAsset& model, const FarCombination& combination, FarFormLayout& layout)
{
    Mathematics::AABB box = Mathematics::AABB::Empty();
    ForEachDrawnVertex(model, combination, [&box](const Mathematics::Vector3& point) { box.Expand(point); });
    if (box.IsEmpty())
        return false;
    layout.SphereCenter = (box.min + box.max) * 0.5f;
    float radius = 0.0f;
    ForEachDrawnVertex(model, combination,
                       [&radius, center = layout.SphereCenter](const Mathematics::Vector3& point)
                       { radius = std::max(radius, (point - center).Length()); });
    layout.SphereRadius = radius;
    return radius > 0.0f;
}

using Clock = std::chrono::steady_clock;

// The wait before a request that failed on a loading asset is sent again.
constexpr Clock::duration kRetryInterval = std::chrono::seconds(1);

// The submesh's name, as the inspector names its part; else "submesh N".
std::string FarSubmeshName(const Engine::Renderer::ModelRenderResources& resources, uint32 submesh)
{
    if (resources.modelAsset && submesh < resources.modelAsset->GetMeshCount() &&
        !resources.modelAsset->GetMesh(submesh).Name.empty())
        return resources.modelAsset->GetMesh(submesh).Name;
    return std::format("submesh {}", submesh);
}

bool CombinationHolds(const FarCombination& combination, const GUID& material)
{
    return std::find(combination.Materials.begin(), combination.Materials.end(), material) !=
           combination.Materials.end();
}

} // namespace

// The rule for a far form's files: a removal removes a file only while no request sent after the removal was sent can
// read or write it. Generation moves when a request is sent and when a record is forgotten; a removal stops once it
// moved. A removal pass and the hit test of a key job hold Files, so a file that reads as a hit is not removed under it.
struct FarRepresentationBakeService::FileTurn
{
    std::atomic<uint64> Generation{0u};
    std::mutex Files;
};

// A request between its frame half and its finish: what the frame thread checked, and what the job adds (the
// sphere, the parts, the key, the file and its header's hit test).
struct FarRepresentationBakeService::KeyedBake
{
    Engine::Renderer::FarBakeRequest Request;
    Vector<std::string> ProgramKeys;
    std::string ImpostorProgramKey;
    SharedPtr<Asset> Model;
    AssetManager* Assets = nullptr;
    // True when the request names no frame size: the job takes the frame size of the far form's switch.
    bool FrameSizeFromSwitch = true;
    // The far form's file turn; null for a request with no record (RequestBake), which removes nothing.
    std::shared_ptr<FileTurn> Turn;
    RequestResult Result;
};

namespace
{

// The job half of a request: reads only the asset registry, the model's vertices and a file's header.
void KeyBake(FarRepresentationBakeService::KeyedBake& bake)
{
    const auto& asset = static_cast<const ModelAsset&>(*bake.Model);
    Engine::Renderer::FarBakeRequest& request = bake.Request;
    if (!FitSphere(asset, request.Combination, request.Layout))
    {
        bake.Result.Error = "the combination draws no vertex";
        return;
    }
    request.Layout.Parts = MeasureFarFormPartReach(asset, request.Combination);
    bake.Result.Switch = MeasureFarFormSwitch(asset, request.Combination);
    request.SwitchSizePx = bake.Result.Switch.SizePx;
    if (bake.FrameSizeFromSwitch)
    {
        request.Layout.FrameSize = bake.Result.Switch.FrameSize;
        request.Layout.MipCount = FarFormMipCount(request.Layout.FrameSize);
    }
    for (uint32 submesh = 0; submesh < request.Combination.Materials.size(); ++submesh)
    {
        if (request.Combination.Materials[submesh].IsNull())
            continue;
        for (const Mathematics::Matrix4x4& placement : Placements(asset.GetMeshes()[submesh]))
            request.Parts.push_back({submesh, request.Combination.Materials[submesh], placement});
    }
    Vector<FarSourceInput> inputs;
    if (!CollectFarSourceInputs(bake.Assets->GetRegistry(), request.Model, request.Combination, inputs,
                                bake.Result.Error))
        return;
    request.Key.Identity = ComputeFarIdentityHash(request.Model, request.Combination);
    request.Key.Source = ComputeFarSourceHash(asset.GetSourceContentHash(), inputs);
    request.Key.Shader = ComputeFarShaderHash(bake.ProgramKeys, bake.ImpostorProgramKey);
    request.Key.Config = ComputeFarConfigHash(request.Layout, asset.GetParseOptionsHash(),
                                              ComputeFarLevelChainHash(asset, request.Combination), kFarMatchLadder,
                                              request.Levels);
    const std::optional<std::filesystem::path> file = EditorFarFormFile(*bake.Assets, request.Model, request.Key);
    if (!file)
    {
        bake.Result.Error = "the model's source has no cache for derived files";
        return;
    }
    bake.Result.File = *file;
    request.Output = *file;
    std::unique_lock<std::mutex> turn;
    if (bake.Turn)
        turn = std::unique_lock<std::mutex>(bake.Turn->Files);
    bake.Result.Cached = ReadFarFormHeader(*file, request.Model, request.Combination, &request.Key,
                                           bake.Result.Match) == FarFormStatus::Hit;
}

// A removal job: holds the far form's file turn while it removes the files that `kept` supersedes.
void RemoveSupersededInTurn(const std::filesystem::path& kept, const GUID& model, uint64 identity, std::mutex& files,
                            const std::atomic<uint64>& generation, uint64 keptGeneration)
{
    const std::scoped_lock turn(files);
    RemoveSupersededFarFormFiles(kept, model, identity, generation, keptGeneration);
}

} // namespace

struct FarRepresentationBakeService::Record
{
    GUID Model;
    FarCombination Combination;
    // The last request's result; Sent is false until the first request.
    RequestResult Result;
    bool Sent = false;
    // The project's level inputs that the last request was sent under.
    FarLevelReference Levels;
    // An asset the far form reads changed since the last request.
    bool Stale = false;
    Clock::time_point RetryAt;
    // The job half of the request in flight; its result is collected by the next Update.
    std::shared_ptr<KeyedBake> Keying;
    JobSystem::TaskHandle KeyTask;
    uint64 FileBytes = 0;
    // The current file once it is baked and the files it supersedes are sent for removal (SettleFile). Cleared when a
    // request is sent, because the send stops the removals in flight, so the current file settles again.
    std::filesystem::path SettledFile;
    std::shared_ptr<FileTurn> Turn;
    // A hit withdrew a bake whose finish still writes its file: once that finish ends, the current file settles again
    // and its removal takes the late file.
    bool AwaitsWithdrawnFinish = false;
    // The preview (FarFormPreviews); its name is empty until it is asked for and made.
    FarFormPreview Preview;
    // What the last Update saw, so a change of state moves the service's version.
    Engine::Renderer::FarBakeState SeenState = Engine::Renderer::FarBakeState::None;
    // The build asks for the far form, so KeepOnly keeps it until ReleaseBuild.
    bool HeldByBuild = false;
    // A view, the build or a person asked for the far form once: from then on every miss bakes.
    bool Wanted = false;
    // The need that the views give now (SetNeed); 0 while no view is near.
    float Need = 0.0f;
    // The build or a person waits for the bake (BakeNow): its rank is at least kFarBakeFullNeed until it bakes or fails.
    bool Urgent = false;
    // The keyed request of a miss that waits for its first need (FarBakeState::WaitingToBeSeenFar).
    std::optional<Engine::Renderer::FarBakeRequest> Held;
    // The sphere of the last keyed request, in the model's frame.
    Mathematics::Vector3 SphereCenter;
    float SphereRadius = 0.0f;
};

FarRepresentationBakeService::FarRepresentationBakeService(Engine::Renderer::RenderServices& services,
                                                           AssetManager& assets)
    : m_Services(services), m_Assets(assets),
      m_Baker(std::make_unique<Engine::Renderer::FarRepresentationBaker>(services, assets.GetTextureCookWorkers())),
      m_Previews(services),
      m_MaterialReloads(assets.GetEventDispatcher(), AssetType::Material,
                        [this](const GUID& material) { OnMaterialReloaded(material); },
                        AssetReloadInvalidator::EventSet::ReloadedOnly),
      m_TextureReloads(assets.GetEventDispatcher(), AssetType::Texture,
                       [this](const GUID& texture) { OnTextureReloaded(texture); },
                       AssetReloadInvalidator::EventSet::ReloadedOnly),
      m_ModelReloads(assets.GetEventDispatcher(), AssetType::Model, [this](const GUID& model) { OnModelReloaded(model); },
                     AssetReloadInvalidator::EventSet::ReloadedOnly),
      m_SeenLevels(Engine::Renderer::FarLevelReferenceOf(services)), m_SeenLevelsSince(Clock::now())
{
}

FarRepresentationBakeService::~FarRepresentationBakeService()
{
    // A key job reads the asset registry: every job ends before the service, and so before the asset manager.
    for (auto& [identity, record] : m_Records)
        KeepJobs(*record);
    for (JobSystem::TaskHandle& task : m_OrphanJobs)
        task.Wait();
    m_Baker.reset();
}

void FarRepresentationBakeService::KeepJobs(Record& record)
{
    if (record.KeyTask.IsValid())
        m_OrphanJobs.push_back(std::move(record.KeyTask));
    record.KeyTask = {};
}

void FarRepresentationBakeService::DeclareFrame(Rendering::RenderGraph::RGFrame& frame)
{
    if (!m_Baker)
        return;
    Update();
    m_Baker->DeclareFrame(frame);
}

void FarRepresentationBakeService::BindPreviews(uint64 windowId, UIManager& ui)
{
    m_Previews.Bind(windowId, ui);
}

void FarRepresentationBakeService::ReleaseRenderer()
{
    m_Baker.reset();
    m_Previews.Release();
}

FarCombination FarRepresentationBakeService::CombinationFor(const GUID& model, std::span<const GUID> materials)
{
    FarCombination combination;
    combination.Materials.assign(materials.begin(), materials.end());
    if (!combination.Materials.empty())
        return combination;
    const std::optional<Engine::Renderer::ModelRenderResources> resources =
        Engine::Renderer::RegisterModelRenderResources(m_Services, model);
    if (!resources)
        return combination;
    combination = Engine::Renderer::DefaultFarCombination(*resources);
    // The model's resolve registers only the slot materials that are resident; a bake loads the others.
    for (const GUID& material : combination.Materials)
        if (!material.IsNull() && !m_Services.Materials().Registry().Find(material))
            Engine::Renderer::RegisterOneStandaloneMaterial(m_Services, material);
    return combination;
}

FarRepresentationBakeService::RequestResult FarRepresentationBakeService::RequestBake(
    const GUID& model, std::span<const GUID> materials, std::optional<uint32> frameSize)
{
    GE_CPU_PROFILE_SCOPE("FarBake.Prepare");
    KeyedBake bake;
    if (!PrepareBake(model, materials, frameSize, bake))
        return bake.Result;
    KeyBake(bake);
    return FinishBake(bake, true);
}

FarRepresentationBakeService::RequestResult FarRepresentationBakeService::FinishBake(KeyedBake& bake, bool send)
{
    RequestResult& result = bake.Result;
    if (!result.Error.empty() || !m_Baker)
    {
        if (result.Error.empty())
            result.Error = "the renderer is shut down";
        return result;
    }
    result.Accepted = true;
    if (send && !result.Cached)
        m_Baker->Request(std::move(bake.Request));
    return result;
}

bool FarRepresentationBakeService::PrepareBake(const GUID& model, std::span<const GUID> materials,
                                               std::optional<uint32> frameSize, KeyedBake& bake)
{
    RequestResult& result = bake.Result;
    bake.Request.Levels = Engine::Renderer::FarLevelReferenceOf(m_Services);
    if (!m_Baker)
    {
        result.Error = "the renderer is shut down";
        return false;
    }
    if (frameSize && (*frameSize < kFarFormSmallestFrameSize || *frameSize > kFarFormLargestFrameSize ||
                      !std::has_single_bit(*frameSize)))
    {
        result.Error = std::format("frameSize {} is not a power of two from {} to {}", *frameSize,
                                   kFarFormSmallestFrameSize, kFarFormLargestFrameSize);
        return false;
    }
    // A placement asks only for a resident model, which registers without a wait; the authoring tool's
    // request may name a model that still has to load.
    const SharedPtr<Asset> resident = m_Assets.GetAsset(model);
    const std::optional<Engine::Renderer::ModelRenderResources> resources =
        resident ? Engine::Renderer::RegisterLoadedModelRenderResources(m_Services, model, *resident)
                 : Engine::Renderer::RegisterModelRenderResources(m_Services, model);
    bake.Model = resident ? resident : m_Assets.GetAsset(model);
    if (!resources || !resources->modelAsset || !dynamic_cast<const ModelAsset*>(bake.Model.get()))
    {
        result.Error = std::format("model {} does not load", model.ToString());
        return false;
    }
    const ModelAsset& asset = *resources->modelAsset;
    result.Combination = CombinationFor(model, materials);
    if (result.Combination.Materials.size() != asset.GetMeshes().size())
    {
        result.Error = std::format("the model has {} submeshes; the request names {} materials",
                                   asset.GetMeshes().size(), result.Combination.Materials.size());
        return false;
    }
    bake.Assets = &m_Assets;
    bake.Request.Model = model;
    bake.Request.Combination = result.Combination;
    bake.Request.Layout.FrameCount = kFarFormFrameCount;
    bake.FrameSizeFromSwitch = !frameSize.has_value();
    if (frameSize)
    {
        bake.Request.Layout.FrameSize = *frameSize;
        bake.Request.Layout.MipCount = FarFormMipCount(*frameSize);
    }
    if (!CheckMaterials(*resources, result.Combination, bake.ProgramKeys, result))
        return false;
    if (m_Baker->ComputeImpostorProgramKey(model, ComputeFarIdentityHash(model, result.Combination),
                                           bake.ImpostorProgramKey, result.Error))
        return true;
    if (result.Error.empty())
    {
        result.Error = "The impostor's card is still loading.";
        result.Retry = true;
    }
    return false;
}

bool FarRepresentationBakeService::CheckMaterials(const Engine::Renderer::ModelRenderResources& resources,
                                                  const FarCombination& combination,
                                                  Vector<std::string>& programKeys, RequestResult& result) const
{
    std::string& error = result.Error;
    Engine::Renderer::MaterialSystem& materials = m_Services.Materials();
    const Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    for (uint32 submesh = 0; submesh < combination.Materials.size(); ++submesh)
    {
        const GUID& guid = combination.Materials[submesh];
        if (guid.IsNull())
            continue;
        const Engine::Renderer::Material* material = materials.Registry().Find(guid);
        if (!material)
        {
            // A material of the model's own file loads with the model; another exists only as an asset.
            AssetMetadata metadata{};
            const bool embedded = std::any_of(resources.materialState->Converted->begin(),
                                              resources.materialState->Converted->end(),
                                              [&guid](const auto& converted) { return converted.derivedGuid == guid; });
            if (!embedded && !m_Assets.GetRegistry().TryGetAssetMetadata(guid, metadata))
            {
                error = std::format("The {} part draws a material that is missing. Give the part a material.",
                                    FarSubmeshName(resources, submesh));
                result.FailedSubmesh = submesh;
                return false;
            }
            error = std::format("The material of the {} part is not loaded yet. Open a scene that uses it.",
                                FarSubmeshName(resources, submesh));
            result.FailedSubmesh = submesh;
            result.Retry = true;
            return false;
        }
        const MaterialDocument* document = nullptr;
        for (const Engine::Renderer::ConvertedModelMaterial& embedded : *resources.materialState->Converted)
            if (embedded.derivedGuid == guid)
                document = &embedded.document;
        const SharedPtr<Asset> asset = document ? nullptr : m_Assets.GetAsset(guid);
        if (const auto* materialAsset = dynamic_cast<const MaterialAsset*>(asset.get()))
            document = &materialAsset->GetDocument();
        if (document)
        {
            const std::string slot = m_Services.Textures().FindMissingTextureSlot(*document);
            if (!slot.empty())
            {
                error = std::format("Material {} names a texture in its {} slot that is missing. Give the slot a "
                                    "texture.",
                                    material->GetName(), slot);
                return false;
            }
        }
        const Rendering::MeshGPUHandle handle = meshes.FindHandle({resources.modelGuid, submesh});
        const Rendering::MeshGPUEntry* entry = handle.IsValid() ? meshes.Find(handle) : nullptr;
        Rendering::MeshGPUEntryBindings bindings{};
        if (!entry || !meshes.IsEntryDrawable(*entry) || !meshes.TryGetDrawableBindings(*entry, bindings))
        {
            error = std::format("The {} part's mesh is still loading.", FarSubmeshName(resources, submesh));
            result.Retry = true;
            return false;
        }
        std::string key;
        std::vector<std::string> errors;
        if (!materials.Variants().ComputeCaptureProgramKey(
                *material, Rendering::BoundStreamVertexFlags(*entry, bindings, material->IgnoresVertexColor()), key,
                errors))
        {
            error = std::format("Material {} cannot be baked: its capture program does not compose ({}).",
                                material->GetName(), errors.empty() ? std::string("no reason given") : errors.front());
            result.FailedSubmesh = submesh;
            return false;
        }
        programKeys.push_back(std::move(key));
    }
    return true;
}

void FarRepresentationBakeService::Ask(const GUID& model, const FarCombination& combination)
{
    const uint64 identity = ComputeFarIdentityHash(model, combination);
    if (m_Records.Find(identity))
        return;
    auto record = std::make_unique<Record>();
    record->Model = model;
    record->Combination = combination;
    record->Turn = TurnOf(identity);
    SendRequest(*m_Records.InsertOrAssign(identity, std::move(record)));
}

void FarRepresentationBakeService::AskForBuild(const GUID& model, const FarCombination& combination)
{
    Ask(model, combination);
    (*m_Records.Find(ComputeFarIdentityHash(model, combination)))->HeldByBuild = true;
}

void FarRepresentationBakeService::SetNeed(uint64 identity, float need)
{
    std::unique_ptr<Record>* found = m_Records.Find(identity);
    if (!found || !m_Baker)
        return;
    Record& record = **found;
    record.Need = need;
    if (!record.Wanted && need <= 0.0f)
        return;
    record.Wanted = true;
    SendAtRank(record);
}

void FarRepresentationBakeService::BakeNow(uint64 identity)
{
    std::unique_ptr<Record>* found = m_Records.Find(identity);
    if (!found || !m_Baker)
        return;
    Record& record = **found;
    record.Wanted = true;
    record.Urgent = true;
    SendAtRank(record);
}

float FarRepresentationBakeService::RankOf(const Record& record)
{
    return record.Urgent ? std::max(record.Need, Engine::Renderer::kFarBakeFullNeed) : record.Need;
}

void FarRepresentationBakeService::SendAtRank(Record& record)
{
    if (!record.Held)
    {
        m_Baker->SetNeed(record.Model, record.Combination, RankOf(record));
        return;
    }
    record.Held->Need = RankOf(record);
    m_Baker->Request(std::move(*record.Held));
    record.Held.reset();
}

void FarRepresentationBakeService::WaitingFarForms(Vector<WaitingFarForm>& waiting) const
{
    using Engine::Renderer::FarBakeState;
    waiting.clear();
    for (const auto& [identity, record] : m_Records)
    {
        const FarBakeState state = StateOf(*record);
        if (!record->Result.Accepted || record->Result.Cached || record->KeyTask.IsValid() || record->Stale ||
            state == FarBakeState::Baked || state == FarBakeState::Failed)
            continue;
        waiting.push_back({identity, record->SphereCenter, record->SphereRadius, record->Result.Switch.SizePx});
    }
}

void FarRepresentationBakeService::ReleaseBuild()
{
    for (auto& [identity, record] : m_Records)
        record->HeldByBuild = false;
    KeepOnly(Vector<uint64>(m_KeptByPlacements));
}

std::shared_ptr<FarRepresentationBakeService::FileTurn> FarRepresentationBakeService::TurnOf(uint64 identity)
{
    if (const std::shared_ptr<FileTurn>* turn = m_FileTurns.Find(identity))
        return *turn;
    return m_FileTurns.InsertOrAssign(identity, std::make_shared<FileTurn>());
}

void FarRepresentationBakeService::KeepOnly(std::span<const uint64> identities)
{
    m_KeptByPlacements.assign(identities.begin(), identities.end());
    if (m_Records.EraseIf([this, identities](uint64 identity, const std::unique_ptr<Record>& record)
                          { return ForgetIfNotKept(identities, identity, *record); }) != 0)
        ++m_Version;
    // A turn that only this map holds has no record and no job: the frame thread is the only one that copies it.
    m_FileTurns.EraseIf([](uint64, const std::shared_ptr<FileTurn>& turn) { return turn.use_count() == 1; });
}

bool FarRepresentationBakeService::ForgetIfNotKept(std::span<const uint64> kept, uint64 identity, Record& record)
{
    if (record.HeldByBuild || std::find(kept.begin(), kept.end(), identity) != kept.end())
        return false;
    // A forgotten record's jobs keep their own data; the service keeps their handles until they end.
    KeepJobs(record);
    record.Turn->Generation.fetch_add(1u, std::memory_order_acq_rel);
    m_Previews.Forget(identity);
    return true;
}

FarFormSummary FarRepresentationBakeService::Summary(const GUID& model, const FarCombination& combination) const
{
    if (const std::unique_ptr<Record>* record = m_Records.Find(ComputeFarIdentityHash(model, combination)))
        return Summarize(**record);
    FarFormSummary summary;
    summary.Model = model;
    summary.Combination = combination;
    return summary;
}

Vector<FarFormSummary> FarRepresentationBakeService::SummariesOf(const GUID& model) const
{
    Vector<FarFormSummary> summaries;
    for (const auto& [identity, record] : m_Records)
        if (record->Model == model)
            summaries.push_back(Summarize(*record));
    return summaries;
}

void FarRepresentationBakeService::Update()
{
    const Clock::time_point now = Clock::now();
    std::erase_if(m_OrphanJobs, [](const JobSystem::TaskHandle& task) { return task.IsDone(); });
    FollowLevelSettings(now);
    for (auto& [identity, record] : m_Records)
    {
        if (record->KeyTask.IsValid() && record->KeyTask.IsDone())
            CollectKey(*record);
        if (record->AwaitsWithdrawnFinish && !(m_Baker && m_Baker->IsFinishing(record->Model, record->Combination)))
        {
            record->AwaitsWithdrawnFinish = false;
            record->SettledFile.clear();
        }
        if (!record->KeyTask.IsValid() && (record->Stale || (record->Result.Retry && now >= record->RetryAt)))
            SendRequest(*record);
        const Engine::Renderer::FarBakeState state = StateOf(*record);
        if (state == Engine::Renderer::FarBakeState::Baked || state == Engine::Renderer::FarBakeState::Failed)
            record->Urgent = false;
        if (state == Engine::Renderer::FarBakeState::Baked)
        {
            SettleFile(*record);
            const FarFormPreview& preview =
                m_Previews.Update(identity, record->Result.File, record->Model, record->Combination);
            // A new preview, also one that replaces a made one, moves the version: a view that shows the last name
            // shows an unbound texture.
            if (preview.Name != record->Preview.Name)
            {
                record->Preview = preview;
                ++m_Version;
            }
        }
        if (state != record->SeenState)
        {
            record->SeenState = state;
            ++m_Version;
        }
    }
}

void FarRepresentationBakeService::SendRequest(Record& record)
{
    GE_CPU_PROFILE_SCOPE("FarBake.Prepare");
    record.Stale = false;
    record.Sent = true;
    record.RetryAt = Clock::now() + kRetryInterval;
    // Before the key job can read a file: a removal in flight stops before it removes that file.
    record.Turn->Generation.fetch_add(1u, std::memory_order_acq_rel);
    record.SettledFile.clear();
    record.Held.reset();
    auto bake = std::make_shared<KeyedBake>();
    const bool prepared = PrepareBake(record.Model, record.Combination.Materials, std::nullopt, *bake);
    record.Levels = bake->Request.Levels;
    if (!prepared)
    {
        record.Result = bake->Result;
        return;
    }
    bake->Turn = record.Turn;
    record.Keying = bake;
    record.KeyTask = EngineCore::GetInstance().GetJobSystem().Submit([bake] { KeyBake(*bake); });
}

void FarRepresentationBakeService::CollectKey(Record& record)
{
    Engine::Renderer::FarBakeRequest& request = record.Keying->Request;
    record.SphereCenter = request.Layout.SphereCenter;
    record.SphereRadius = request.Layout.SphereRadius;
    request.Need = RankOf(record);
    record.Result = FinishBake(*record.Keying, record.Wanted);
    if (!record.Wanted && record.Result.Accepted && !record.Result.Cached)
        record.Held = std::move(request);
    record.Keying.reset();
    record.KeyTask = {};
    record.RetryAt = Clock::now() + kRetryInterval;
    // A hit makes the bake of a superseded request useless: it writes no file, or, when its finish already runs, its
    // late file is removed once the finish ends.
    if (record.Result.Accepted && record.Result.Cached && m_Baker &&
        m_Baker->Withdraw(record.Model, record.Combination))
        record.AwaitsWithdrawnFinish = true;
}

Engine::Renderer::FarBakeState FarRepresentationBakeService::StateOf(const Record& record) const
{
    using Engine::Renderer::FarBakeState;
    if (!record.Sent || !m_Baker)
        return FarBakeState::None;
    // An asset the far form reads changed: the next Update sends its request again.
    if (record.KeyTask.IsValid() || record.Stale)
        return FarBakeState::Queued;
    if (!record.Result.Accepted)
        return record.Result.Retry ? FarBakeState::Queued : FarBakeState::Failed;
    if (record.Result.Cached)
        return FarBakeState::Baked;
    if (record.Held)
        return FarBakeState::WaitingToBeSeenFar;
    const FarBakeState state = m_Baker->GetState(record.Model, record.Combination);
    return state == FarBakeState::None ? FarBakeState::Queued : state;
}

FarFormSummary FarRepresentationBakeService::Summarize(const Record& record) const
{
    using Engine::Renderer::FarBakeState;
    FarFormSummary summary;
    summary.Model = record.Model;
    summary.Combination = record.Combination;
    summary.State = StateOf(record);
    if (summary.State == FarBakeState::Failed)
    {
        summary.Failure = record.Result.Accepted ? m_Baker->GetFailure(record.Model, record.Combination)
                                                 : record.Result.Error;
        if (!record.Result.Accepted)
            summary.FailedSubmesh = record.Result.FailedSubmesh;
    }
    summary.Switch = record.Result.Switch;
    summary.SphereCenter = record.SphereCenter;
    summary.SphereRadius = record.SphereRadius;
    if (summary.State == FarBakeState::Baked)
    {
        summary.Match = record.Result.Cached ? record.Result.Match : m_Baker->GetMatch(record.Model, record.Combination);
        summary.File = record.Result.File;
    }
    summary.FileBytes = record.FileBytes;
    summary.Preview = record.Preview;
    summary.PreviewIsEarlier = !record.Preview.Name.empty() &&
                               (summary.State != FarBakeState::Baked || record.Preview.File != record.Result.File);
    return summary;
}

void FarRepresentationBakeService::AskPreview(const GUID& model, const FarCombination& combination)
{
    const uint64 identity = ComputeFarIdentityHash(model, combination);
    if (m_Records.Contains(identity))
        m_Previews.Ask(identity);
}

void FarRepresentationBakeService::SettleFile(Record& record)
{
    if (record.SettledFile == record.Result.File || record.Result.File.empty())
        return;
    record.SettledFile = record.Result.File;
    std::error_code sizeError;
    record.FileBytes = std::filesystem::file_size(record.Result.File, sizeError);
    m_OrphanJobs.push_back(EngineCore::GetInstance().GetJobSystem().Submit(
        [file = record.Result.File, model = record.Model,
         identity = ComputeFarIdentityHash(record.Model, record.Combination), turn = record.Turn,
         keptGeneration = record.Turn->Generation.load(std::memory_order_acquire)]
        { RemoveSupersededInTurn(file, model, identity, turn->Files, turn->Generation, keptGeneration); }));
}

void FarRepresentationBakeService::OnMaterialReloaded(const GUID& material)
{
    m_Assets.GetRegistry().RefreshDependencies(material);
    MarkStale(GUID{}, material);
}

void FarRepresentationBakeService::OnTextureReloaded(const GUID& texture)
{
    // The assets that reach the texture, through any chain of edges: a material that binds it, and a
    // material that reaches it through another asset.
    Vector<GUID> reached{texture};
    for (size_t next = 0; next < reached.size(); ++next)
    {
        for (const GUID& dependent : m_Assets.GetRegistry().GetDependents(reached[next]))
            if (std::find(reached.begin(), reached.end(), dependent) == reached.end())
                reached.push_back(dependent);
    }
    for (const GUID& asset : reached)
        MarkStale(GUID{}, asset);
}

void FarRepresentationBakeService::OnModelReloaded(const GUID& model)
{
    MarkStale(model, GUID{});
}

void FarRepresentationBakeService::FollowLevelSettings(Clock::time_point now)
{
    const FarLevelReference current = Engine::Renderer::FarLevelReferenceOf(m_Services);
    if (current != m_SeenLevels)
    {
        m_SeenLevels = current;
        m_SeenLevelsSince = now;
        m_SeenLevelsChecked = false;
        return;
    }
    if (m_SeenLevelsChecked || now - m_SeenLevelsSince < kSettingsSettleInterval)
        return;
    m_SeenLevelsChecked = true;
    for (auto& [identity, record] : m_Records)
        if (record->Sent && record->Levels != current)
            record->Stale = true;
}

void FarRepresentationBakeService::MarkStale(const GUID& model, const GUID& material)
{
    for (auto& [identity, record] : m_Records)
        if ((!model.IsNull() && record->Model == model) || (!material.IsNull() && CombinationHolds(record->Combination, material)))
            record->Stale = true;
}

} // namespace GameEngine::Editor
