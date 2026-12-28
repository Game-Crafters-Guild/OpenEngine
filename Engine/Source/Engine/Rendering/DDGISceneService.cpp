#include "Engine/Rendering/DDGISceneService.h"

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "Core/DebugMetrics.h"
#include "SceneBvh/ThreadedBvhPool.h"
#include "Engine/Rendering/DDGIEmissive.h"
#include "Engine/Rendering/DDGIUberMaterialBake.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/DDGIMaterialUpdates.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SceneBvh/MeshGeometryView.h"
#include "SceneBvh/ThreadedBvh.h"
#include "SceneBvh/ThreadedBvhBuilder.h"
#include "SceneBvh/TlasPacker.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

namespace GameEngine::Engine::Renderer
{

namespace
{

#if GE_ENABLE_METRICS
// Process-wide counters remain monotonic when a scene replaces its service.
std::atomic<uint32_t> s_SoftwareGeometryRebuilds{0};
std::atomic<uint32_t> s_SoftwareMaterialPatches{0};
#endif

// A world matrix this close to singular has no usable inverse, and the packed
// instance record IS the inverse (TlasPacker.h) — admitting one would write
// inf/NaN rows that poison every ray transformed through them. The hardware
// lane uploads the forward transform and never inverts, so this guard is
// specific to the software lane rather than a divergence from its filter.
constexpr float kMinInvertibleDeterminant = 1.0e-12f;

// A plan-mesh slot recorded for a gpuMeshIndex that failed to resolve this
// sweep, so the next instance referencing it skips the lookup instead of
// retrying it per instance.
constexpr uint32_t kUnresolvedMeshSlot = 0xFFFFFFFFu;

// Rebuild debounce. Same value and same rationale as
// DDGIProbeFeature::kStructuralIdleGateMs: a change that is still in motion
// (an inspector drag, a streaming burst) should cost one rebuild when it
// settles, not one per frame.
constexpr float kStructuralIdleGateMs = 200.0f;

bool IsInvertibleTransform(const Mathematics::Matrix4x4& transform)
{
    return std::fabs(glm::determinant(transform.GetGLM())) >= kMinInvertibleDeterminant;
}

void WriteRowMajor3x4(const Mathematics::Matrix4x4& transform, float (&outTransform)[12])
{
    const float* elements = transform.Data();
    for (uint32_t row = 0u; row < 3u; ++row)
    {
        for (uint32_t col = 0u; col < 4u; ++col)
            outTransform[row * 4u + col] = elements[col * 4u + row];
    }
}

bool IsAnalyticDDGILight(const ExtractedLight& in)
{
    return in.type == Components::LightType::Directional ||
           in.type == Components::LightType::Point ||
           in.type == Components::LightType::Spot ||
           in.type == Components::LightType::Area;
}
}  // namespace

DDGIComputeKernel::DDGIComputeKernel() = default;
DDGIComputeKernel::~DDGIComputeKernel() = default;
DDGIComputeKernel::DDGIComputeKernel(DDGIComputeKernel&&) noexcept = default;
DDGIComputeKernel& DDGIComputeKernel::operator=(DDGIComputeKernel&&) noexcept = default;

bool LoadDDGIComputeKernel(Rendering::IDevice* device, const char* shaderPkgPath,
                           DDGIComputeKernel& out, const char* debugName)
{
    if (out.LoadAttempted)
        return out.PipelineId.IsValid();
    out.LoadAttempted = true;
    if (!device)
        return false;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg(shaderPkgPath, device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("DDGI: failed to load {}: {}", shaderPkgPath, loadErr);
        return false;
    }
    const auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("DDGI: {} missing cs stage", shaderPkgPath);
        return false;
    }

    out.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));
    Rendering::ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    desc.DebugName = debugName;

    out.Set0Layout = Rendering::DescriptorSetLayoutDesc{};
    std::string buildErr;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
        *device, *out.Meta, desc, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
        [&out](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& layout)
        {
            if (setIndex == 0u)
                out.Set0Layout = layout;
        },
        &buildErr);
    out.PipelineId = device->InternComputePipeline(std::move(desc));
    return out.PipelineId.IsValid();
}

DDGIPackedLightGpu PackDDGIExtractedLight(const ExtractedLight& in)
{
    DDGIPackedLightGpu packed{};
    packed.Type = static_cast<uint32_t>(in.type);
    packed.CastsShadows = in.castsShadows;
    packed.AreaShape = static_cast<uint32_t>(in.areaShape);
    packed.CastsLight = in.castsLight;
    const float inner = std::clamp(in.innerAngle, 0.0f, Mathematics::Pi);
    const float outer = std::clamp(in.outerAngle, 0.0f, Mathematics::Pi);
    packed.SpotCosInner = std::cos(std::min(inner, outer));
    packed.SpotCosOuter = std::cos(std::max(inner, outer));
    packed.PositionWS = in.positionWS - Mathematics::WorldPosition{};
    packed.Range = in.range;
    packed.DirectionWS = Mathematics::Vector3(in.directionWS[0], in.directionWS[1], in.directionWS[2]);
    packed.AreaRightWS = Mathematics::Vector3(in.rightWS[0], in.rightWS[1], in.rightWS[2]);
    packed.AreaUpWS = Mathematics::Vector3(in.upWS[0], in.upWS[1], in.upWS[2]);
    packed.Intensity = in.intensity;
    packed.Color = Mathematics::Vector3(in.color[0], in.color[1], in.color[2]);
    packed.AreaWidth = std::max(in.areaWidth, 0.001f);
    packed.AreaHeight = std::max(in.areaHeight, 0.001f);
    packed.AreaRadius = std::max(in.areaRadius, 0.001f);
    packed.FalloffMode = static_cast<float>(static_cast<uint32_t>(in.falloff));
    packed.Decay = std::max(in.decay, 0.0f);
    packed.FogContribution = std::max(in.fogContribution, 0.0f);
    packed.FogDensityBoost = std::max(in.fogDensityBoost, 0.0f);
    packed.FogOriginFade = Math::Clamp01(in.fogOriginFade);
    packed.FogAnisotropy = std::clamp(in.fogAnisotropy, -0.95f, 0.95f);
    return packed;
}

void PackDDGIAnalyticLights(std::span<const ExtractedLight> lights, std::vector<uint8_t>& outBytes,
                            uint32_t& outLightCount)
{
    size_t count = 0u;
    for (const ExtractedLight& in : lights)
    {
        if (count >= kDDGIMaxPackedLights)
            break;
        if (IsAnalyticDDGILight(in))
            ++count;
    }

    outLightCount = static_cast<uint32_t>(count);
    const size_t totalBytes =
        sizeof(uint32_t) * 4u + std::max<size_t>(count, 1u) * sizeof(DDGIPackedLightGpu);
    outBytes.resize(totalBytes);
    std::memset(outBytes.data(), 0, sizeof(uint32_t) * 4u);
    std::memcpy(outBytes.data(), &outLightCount, sizeof(outLightCount));
    if (count == 0u)
    {
        std::memset(outBytes.data() + sizeof(uint32_t) * 4u, 0, sizeof(DDGIPackedLightGpu));
        return;
    }

    size_t written = 0u;
    for (const ExtractedLight& in : lights)
    {
        if (written >= count)
            break;
        if (!IsAnalyticDDGILight(in))
            continue;
        const DDGIPackedLightGpu packed = PackDDGIExtractedLight(in);
        std::memcpy(outBytes.data() + sizeof(uint32_t) * 4u + written * sizeof(DDGIPackedLightGpu),
                    &packed, sizeof(DDGIPackedLightGpu));
        ++written;
    }
}

void BuildDDGITlasInstanceRows(std::span<const Rendering::GPUInstance> instances,
                               const SceneAccelerationStructureService& sceneAS,
                               std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
                               std::vector<Rendering::TlasInstanceData>& outRows)
{
    outRows.clear();
    outRows.reserve(instances.size());

    for (uint32_t i = 0u; i < instances.size(); ++i)
    {
        const Rendering::GPUInstance& inst = instances[i];
        if (inst.skinPaletteOffset != 0u)
            continue;
        if (!DDGITracesInstance(inst))
            continue;
        if (!sceneAS.IsBlasReady(inst.meshIndex))
            continue;
        Mathematics::Matrix4x4 worldMatrix;
        if (!ComposeTracedInstanceMatrix(inst, Mathematics::Vector3Int{}, worldMatrix))
            continue;

        const uint32_t traceMask = ClassifyGITraceMask(inst, /*isMover=*/false, /*isFoliage=*/false);
        Rendering::TlasInstanceData row{};
        WriteRowMajor3x4(worldMatrix, row.Transform);
        row.CustomIndexAndMask = (i & 0x00FFFFFFu) | (traceMask << 24u);
        row.SbtOffsetAndFlags = Rendering::kTlasInstanceFlagTriangleFacingCullDisable << 24u;
        row.BlasAddress = sceneAS.GetBlasAddress(inst.meshIndex);
        outRows.push_back(row);
    }

    for (const DDGISkinnedGeometry::SkinnedTlasRow& skinnedRow : skinnedRows)
    {
        if (skinnedRow.InstanceIndex >= instances.size())
            continue;
        const Rendering::GPUInstance& inst = instances[skinnedRow.InstanceIndex];
        if (!DDGITracesInstance(inst))
            continue;
        Mathematics::Matrix4x4 worldMatrix;
        if (!ComposeTracedInstanceMatrix(inst, Mathematics::Vector3Int{}, worldMatrix))
            continue;

        const uint32_t traceMask = ClassifyGITraceMask(inst, /*isMover=*/true, /*isFoliage=*/false);
        Rendering::TlasInstanceData row{};
        WriteRowMajor3x4(worldMatrix, row.Transform);
        row.CustomIndexAndMask = (skinnedRow.InstanceIndex & 0x00FFFFFFu) | (traceMask << 24u);
        row.SbtOffsetAndFlags = Rendering::kTlasInstanceFlagTriangleFacingCullDisable << 24u;
        row.BlasAddress = skinnedRow.BlasAddress;
        outRows.push_back(row);
    }
}

bool DDGITracesInstance(const Rendering::GPUInstance& instance)
{
    return (instance.flags & (Rendering::kInstanceFlagShadowsOnly | Rendering::kInstanceFlagFarQuad)) == 0u;
}

uint32_t ClassifyGITraceMask(const Rendering::GPUInstance& instance, bool isMover, bool isFoliage)
{
    if ((instance.flags & Rendering::kInstanceFlagTransmissive) != 0u)
        return kGITraceMaskGlass;
    if (instance.skinPaletteOffset != 0u)
        return kGITraceMaskSkinned;
    if (isFoliage)
        return kGITraceMaskFoliage;
    if (isMover)
        return kGITraceMaskMover;
    return kGITraceMaskStatic;
}

uint32_t DDGIPlanMeshIndex(const FlatMap<uint32_t, uint32_t>& sourceByDerivedIndex, uint32_t meshIndex)
{
    const uint32_t* source = sourceByDerivedIndex.Find(meshIndex);
    return source != nullptr ? *source : meshIndex;
}

DDGISceneService::DDGISceneService(Rendering::IDevice* device,
                                   Rendering::MeshGPURegistry* meshRegistry,
                                   Rendering::GPUScene* gpuScene, MaterialSystem* materials,
                                   const DDGIMaterialMapAtlas* mapAtlas)
    : m_Device(device), m_MeshRegistry(meshRegistry), m_GpuScene(gpuScene), m_Materials(materials),
      m_MapAtlas(mapAtlas)
{
#if GE_ENABLE_METRICS
    auto& metrics = Debug::DebugMetrics::Get();
    metrics.PushSample("DDGI/Software/GeometryRebuilds", static_cast<float>(s_SoftwareGeometryRebuilds.load()));
    metrics.PushSample("DDGI/Software/MaterialPatches", static_cast<float>(s_SoftwareMaterialPatches.load()));
#endif
    if (m_MeshRegistry)
    {
        m_ReloadSubscription = m_MeshRegistry->SubscribeReload(
            [this](const GUID&) { m_ReloadCounter.fetch_add(1, std::memory_order_relaxed); });
    }
}

DDGISceneService::~DDGISceneService()
{
    if (!m_Device)
        return;
    ReleaseBuffers();
    for (const RetiredBuffer& retired : m_RetiredBuffers)
        m_Device->DestroyBuffer(retired.Buffer);
    m_RetiredBuffers.clear();
}

bool DDGISceneService::Tick(float deltaTimeSeconds, const Mathematics::Vector3Int& frameSector)
{
    if (!m_Device || !m_GpuScene || !m_MeshRegistry)
        return false;

    ++m_FrameClock;
    constexpr uint64_t kRetireMargin = Rendering::IDevice::kMaxSupportedFramesInFlight + 1;
    std::erase_if(m_RetiredBuffers,
                  [&](const RetiredBuffer& retired)
                  {
                      if (m_FrameClock - retired.FrameStamp <= kRetireMargin)
                          return false;
                      m_Device->DestroyBuffer(retired.Buffer);
                      return true;
                  });

    // Cheap gate first: no instance content change, no material edit, no
    // mesh reload, and matching anchor sector means the cached plan is exact.
    const uint64_t sceneEpoch    = m_GpuScene->GetContentEpoch();
    const uint64_t materialEpoch = Material::GetGlobalContentEpoch();
    const uint64_t reloadCounter = m_ReloadCounter.load(std::memory_order_relaxed);
    // The atlas epoch is a signal in its own right: the baked records carry the
    // atlas's layer indices, and a layout change reaches them through it. (A
    // texture finishing its stream-in lands through Material::SetTexture, which
    // also moves the material epoch.)
    const uint64_t atlasEpoch = m_MapAtlas ? m_MapAtlas->GetLayoutEpoch() : 0;
    const bool sectorStale    = m_TraceFrame.IsStale(frameSector);
    const bool signalsMoved   = !m_HaveEpochs || sectorStale || sceneEpoch != m_LastSceneEpoch ||
                                materialEpoch != m_LastMaterialEpoch ||
                                reloadCounter != m_LastReloadCounter ||
                                atlasEpoch != m_LastAtlasLayoutEpoch;
    m_HaveEpochs            = true;
    m_LastSceneEpoch        = sceneEpoch;
    m_LastMaterialEpoch     = materialEpoch;
    m_LastReloadCounter     = reloadCounter;
    m_LastAtlasLayoutEpoch  = atlasEpoch;

    if (signalsMoved)
    {
        // The epochs over-invalidate (any content change bumps them, not just
        // the ones this lane's filter cares about); the hash is what keeps
        // those spurious bumps from reaching the GPU.
        const PlanHashes swept = SweepScene(frameSector);
        if (swept.Structure != m_Observed.Structure)
            m_IdleTimerMs = 0.0f;
        m_Observed = swept;
    }

    // Advanced on every tick, including the ones that short-circuit above:
    // the gate fires precisely when the structure has stopped moving.
    m_IdleTimerMs += std::max(deltaTimeSeconds, 0.0f) * 1000.0f;

    if (!sectorStale && m_Observed.Full == m_BuiltHash)
        return false;

    // Scalar/color changes retain the material table and instance assignments.
    // They bypass the structural idle gate and patch only changed records.
    if (!sectorStale && m_Observed.Structure == m_BuiltStructure &&
        m_Observed.Transforms == m_BuiltTransforms && QueueMaterialUpdatesFromPlan())
    {
        m_BuiltHash = m_Observed.Full;
        m_TraceFrame.Stage(frameSector);
        m_TraceFrame.Confirm();
        return true;
    }

    // Transform-only (including anchor-sector rebasing): the trees are local-space,
    // so nothing that was built needs rebuilding. Re-pack the TLAS against the
    // cached pool and skip the idle gate — a moving occluder's GI shadow must
    // follow it, not wait for it to stop.
    if (m_Observed.Structure == m_BuiltStructure && RepackInstancesFromPlan())
    {
        m_BuiltHash = m_Observed.Full;
        m_BuiltTransforms = m_Observed.Transforms;
        m_TraceFrame.Stage(frameSector);
        m_TraceFrame.Confirm();
        return true;
    }

    if (!(sectorStale && m_Buffers.IsValid()) && m_IdleTimerMs < kStructuralIdleGateMs)
        return false;

    // A mesh of the plan can leave memory after the sweep with no signal. Then sweep again, so that it sits out as
    // a mesh that is not loaded does.
    if (!RebuildFromPlan())
    {
        m_Observed = SweepScene(frameSector);
        if (!RebuildFromPlan())
            return false;
    }
    m_BuiltHash      = m_Observed.Full;
    m_BuiltStructure = m_Observed.Structure;
    m_BuiltTransforms = m_Observed.Transforms;
    m_TraceFrame.Stage(frameSector);
    m_TraceFrame.Confirm();
    return true;
}

DDGISceneService::PlanHashes DDGISceneService::SweepScene(const Mathematics::Vector3Int& frameSector)
{
    m_PlanMeshes.clear();
    m_PlanParticipants.clear();
    m_PlanMaterials.clear();
    m_PlanMeshSlotByGpuIndex.clear();
    m_PlanMaterialSlotByHash.clear();

    // gpuMeshIndex -> the registry identity behind it. Re-derived every sweep
    // rather than cached against the reload notification, for the reason
    // SceneAccelerationStructureService::MakeSourceKey documents: a direct
    // RegisterSubmesh can swap new content into an existing row without the
    // notification firing.
    struct RegistryIdentity
    {
        GUID AssetGuid{};
        uint32_t SubmeshIndex = 0;
        uint64_t ContentHash  = 0;
        std::shared_ptr<const GameEngine::Mesh> CpuMesh;
    };
    FastHashMap<uint32_t, RegistryIdentity> identityByGpuIndex;
    m_MeshRegistry->ForEachKeyedEntry(
        [&](const Rendering::MeshGPUKey& key, const Rendering::MeshGPUEntry& entry)
        {
            if (entry.gpuMeshIndex == ~0u)
                return;
            identityByGpuIndex[entry.gpuMeshIndex] =
                RegistryIdentity{key.assetGuid, key.submeshIndex, entry.contentHash, entry.cpuMesh};
        });

    FastHashMap<uint32_t, const Material*> materialBySlot;
    if (m_Materials)
    {
        m_Materials->Registry().ForEach(
            [&](const GUID&, const Material& material)
            {
                const uint32_t slot = material.GetGpuSceneMaterialIndex();
                if (slot != Material::kInvalidSSBOIndex)
                    materialBySlot[slot] = &material;
            });
    }

    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();

    // Bakes a GPU-scene material slot into an uber material and returns its row
    // in the shared table, reusing an existing row whenever the bytes match.
    // Content, not material index, is the identity: instances of two distinct
    // materials that bake identically shade identically, so they may as well
    // cost one row — and the common case (one material, many instances) folds
    // to a single row without a per-instance bake.
    auto materialSlotFor = [&](uint32_t gpuSceneMaterialIndex) -> uint32_t
    {
        const auto found = materialBySlot.find(gpuSceneMaterialIndex);
        const SceneBvh::UberMaterial baked = BakeUberMaterial(
            found != materialBySlot.end() ? found->second : nullptr, m_MapAtlas);

        const uint64_t materialHash = Hashing::Fnv1a64(&baked, sizeof(baked));
        const auto range = m_PlanMaterialSlotByHash.equal_range(materialHash);
        for (auto it = range.first; it != range.second; ++it)
        {
            if (std::memcmp(&m_PlanMaterials[it->second], &baked, sizeof(baked)) == 0)
                return it->second;
        }

        const auto slot = static_cast<uint32_t>(m_PlanMaterials.size());
        m_PlanMaterials.push_back(baked);
        m_PlanMaterialSlotByHash.emplace(materialHash, slot);
        return slot;
    };

    // A derived mesh row draws its source's geometry: it shares the source's plan slot.
    FlatMap<uint32_t, uint32_t> sourceByDerivedIndex;
    m_MeshRegistry->ForEachDerivedRowSource([&sourceByDerivedIndex](uint32_t derived, uint32_t source)
                                            { sourceByDerivedIndex.InsertOrAssign(derived, source); });

    const std::vector<Rendering::GPUInstance>& instances = m_GpuScene->GetInstances();
    m_PlanParticipants.reserve(instances.size());
    for (const Rendering::GPUInstance& instance : instances)
    {
        // Skinned instances participate: each gets its OWN plan slot below (a
        // shared slot cannot hold two different poses), whose pooled BVH range
        // the per-tick GPU refit re-poses (ddgi_bvh_refit.comp) — the software
        // twin of the hardware lane's per-instance posed BLASes.
        if (!DDGITracesInstance(instance))
            continue;
        const bool isSkinned = instance.skinPaletteOffset != 0u && instance.runtimeId != 0u;
        Mathematics::Matrix4x4 worldMatrix;
        if (!ComposeTracedInstanceMatrix(instance, frameSector, worldMatrix) || !IsInvertibleTransform(worldMatrix))
            continue;

        // The material rides on the instance record, so a plan slot is per MESH
        // — every instance of it shares one BLAS however many materials the
        // scene draws it with.
        const uint32_t materialSlot = materialSlotFor(instance.materialIndex);

        const uint32_t meshIndex = DDGIPlanMeshIndex(sourceByDerivedIndex, instance.meshIndex);
        uint32_t planSlot = kUnresolvedMeshSlot;
        const auto cached =
            isSkinned ? m_PlanMeshSlotByGpuIndex.end() : m_PlanMeshSlotByGpuIndex.find(meshIndex);
        if (cached != m_PlanMeshSlotByGpuIndex.end())
        {
            planSlot = cached->second;
        }
        else
        {
            ResolvedMesh resolved;
            resolved.GpuMeshIndex = meshIndex;
            std::shared_ptr<const GameEngine::Mesh> geometry;
            GUID keyGuid;
            uint32_t keySubmesh = 0;
            std::string_view failure =
                "the mesh registry holds no entry for this row. Register the mesh through the mesh registry";
            // A model's rows outlive its load: a reload or an eject leaves them while the model is not loaded.
            constexpr std::string_view kModelNotLoaded =
                "no model is loaded under this key. Nothing to do while the model loads; else load the model or "
                "register the mesh with its CPU copy";

            const auto identity = identityByGpuIndex.find(meshIndex);
            if (identity != identityByGpuIndex.end())
            {
                keyGuid    = identity->second.AssetGuid;
                keySubmesh = identity->second.SubmeshIndex;
                resolved.ContentHash = identity->second.ContentHash;
                // Two-tier CPU geometry resolve, matching the scene raycast
                // (SceneRaycast.cpp ResolveCpuMesh): the registry's own
                // copy covers generated/procedural meshes that no ModelAsset
                // backs, otherwise go through the asset. Never force-load — a
                // mesh that is not resident sits this rebuild out, the same
                // tolerance the hardware lane has for a BLAS that is not Ready.
                if (identity->second.CpuMesh)
                {
                    geometry = identity->second.CpuMesh;
                }
                else if (SharedPtr<Asset> asset = assetManager ? assetManager->GetAsset(keyGuid) : nullptr)
                {
                    auto* model = dynamic_cast<ModelAsset*>(asset.get());
                    if (!model)
                    {
                        failure = "the asset under this key is not a model. Register the mesh with its CPU copy";
                    }
                    else if (!model->IsLoaded())
                    {
                        failure = kModelNotLoaded;
                    }
                    else if (keySubmesh >= model->GetMeshCount())
                    {
                        failure = "the model under this key has no such submesh. Reimport the model";
                    }
                    else
                    {
                        // Aliased on the asset: the mesh lives in the model.
                        geometry = std::shared_ptr<const GameEngine::Mesh>(asset, &model->GetMesh(keySubmesh));
                    }
                }
                else
                {
                    failure = kModelNotLoaded;
                }
            }

            if (geometry && geometry->PrimitiveTopology != MeshPrimitiveTopology::Triangles)
            {
                geometry.reset(); // the BVH format is triangles only
                failure = "its topology is not triangles. Convert the mesh to triangles";
            }

            if (geometry)
            {
                resolved.Geometry = geometry;
                resolved.DefaultMaterialSlot = materialSlot;
                resolved.SkinnedRuntimeId = isSkinned ? instance.runtimeId : 0u;
                planSlot = static_cast<uint32_t>(m_PlanMeshes.size());
                m_PlanMeshes.push_back(std::move(resolved));
            }
            else
            {
                WarnUntracedRowOnce(meshIndex, keyGuid, keySubmesh, failure);
            }
            // A skinned slot is per instance — never cached for sharing (and a
            // skinned resolve failure must not poison the static cache).
            if (!isSkinned)
                m_PlanMeshSlotByGpuIndex[meshIndex] = planSlot;
        }

        if (planSlot == kUnresolvedMeshSlot)
            continue;
        m_PlanParticipants.push_back(
            Participant{worldMatrix, meshIndex, planSlot, materialSlot,
                        (instance.flags & Rendering::kInstanceFlagGIEmitter) != 0u,
                        (instance.flags & Rendering::kInstanceFlagDoubleSided) != 0u});
    }

    // Values do not affect BVH topology. Keep table layout, map bindings and
    // instance slot assignments structural so deduplication changes cannot
    // patch a record still shared by a different material.
    uint64_t structureHash = Hashing::kFnv1a64OffsetBasis;
    structureHash = Hashing::Fnv1a64Value(structureHash, m_PlanMeshes.size());
    structureHash = Hashing::Fnv1a64Value(structureHash, m_PlanParticipants.size());
    structureHash = Hashing::Fnv1a64Value(structureHash, m_PlanMaterials.size());
    for (const ResolvedMesh& mesh : m_PlanMeshes)
    {
        structureHash = Hashing::Fnv1a64Value(structureHash, mesh.GpuMeshIndex);
        structureHash = Hashing::Fnv1a64Value(structureHash, mesh.DefaultMaterialSlot);
        structureHash = Hashing::Fnv1a64Value(structureHash, mesh.ContentHash);
        structureHash = Hashing::Fnv1a64Value(structureHash, mesh.SkinnedRuntimeId);
    }
    for (const SceneBvh::UberMaterial& material : m_PlanMaterials)
    {
        const auto bindings = DDGIMaterialBindings(material);
        structureHash = Hashing::Fnv1a64(bindings.data(), sizeof(bindings), structureHash);
    }
    for (const Participant& participant : m_PlanParticipants)
    {
        structureHash = Hashing::Fnv1a64Value(structureHash, participant.PlanMeshSlot);
        structureHash = Hashing::Fnv1a64Value(structureHash, participant.MaterialSlot);
        // The flags are in the structure hash, so a toggle rebuilds the packed
        // scene and the software lane never keeps a stale answer.
        structureHash = Hashing::Fnv1a64Value(structureHash, participant.GIEmitter ? 1u : 0u);
        structureHash = Hashing::Fnv1a64Value(structureHash, participant.DoubleSided ? 1u : 0u);
    }

    // Full: the structure plus anchor sector and anchor-relative transforms.
    uint64_t transformHash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, frameSector);
    for (const Participant& participant : m_PlanParticipants)
        transformHash = Hashing::Fnv1a64(participant.WorldFromLocal.Data(), sizeof(float) * 16, transformHash);
    uint64_t fullHash = Hashing::Fnv1a64Value(structureHash, transformHash);
    for (const SceneBvh::UberMaterial& material : m_PlanMaterials)
        fullHash = Hashing::Fnv1a64(&material, sizeof(material), fullHash);

    // 0 is the "nothing built yet" sentinel for both built-state fields.
    return PlanHashes{structureHash == 0 ? 1ull : structureHash,
                      transformHash == 0 ? 1ull : transformHash,
                      fullHash == 0 ? 1ull : fullHash};
}

void DDGISceneService::WarnUntracedRowOnce(uint32_t gpuMeshIndex, const GUID& keyGuid, uint32_t keySubmesh,
                                           std::string_view failure)
{
    if (!m_WarnedUntracedRows.Insert(gpuMeshIndex))
        return;
    Logger::Log::Warning("DDGI: mesh row {} (key {} submesh {}) adds no bounce light: {}.", gpuMeshIndex,
                         keyGuid.ToString(), keySubmesh, failure);
}

bool DDGISceneService::RebuildFromPlan()
{
    const size_t meshCount = m_PlanMeshes.size();
    // Held until the build ends, so the model or the CPU copy is not destroyed while the build reads it.
    std::vector<std::shared_ptr<const GameEngine::Mesh>> geometry(meshCount);
    for (size_t m = 0; m < meshCount; ++m)
    {
        geometry[m] = m_PlanMeshes[m].Geometry.lock();
        if (!geometry[m])
            return false;
    }

    m_ParticipatingInstanceCount = 0;
    if (m_PlanMeshes.empty() || m_PlanParticipants.empty())
    {
        ReleaseBuffers();
        return true;
    }

    // De-interleaved build inputs. ModelAsset::Mesh stores an interleaved
    // Vertex array; MeshGeometryView wants parallel flat spans. These live
    // only until BuildMany returns — the ThreadedBvh it produces owns its own
    // interleaved GPU vertex record.
    std::vector<std::vector<float>> positions(meshCount);
    std::vector<std::vector<float>> normals(meshCount);
    std::vector<std::vector<float>> texCoords(meshCount);
    std::vector<SceneBvh::MeshGeometryView> soups(meshCount);
    for (size_t m = 0; m < meshCount; ++m)
    {
        const GameEngine::Mesh& source = *geometry[m];
        const size_t vertexCount       = source.Vertices.size();
        positions[m].resize(vertexCount * 3);
        normals[m].resize(vertexCount * 3);
        texCoords[m].resize(vertexCount * 2);
        for (size_t v = 0; v < vertexCount; ++v)
        {
            const Vertex& vertex = source.Vertices[v];
            positions[m][v * 3 + 0] = vertex.Position[0];
            positions[m][v * 3 + 1] = vertex.Position[1];
            positions[m][v * 3 + 2] = vertex.Position[2];
            normals[m][v * 3 + 0]   = vertex.Normal[0];
            normals[m][v * 3 + 1]   = vertex.Normal[1];
            normals[m][v * 3 + 2]   = vertex.Normal[2];
            texCoords[m][v * 2 + 0] = vertex.TexCoords[0];
            texCoords[m][v * 2 + 1] = vertex.TexCoords[1];
        }
        // TriangleMaterials is deliberately left empty: the builder defaults
        // every triangle to local index 0 and the BVH pool stamps the mesh's
        // global uber-material slot over it (one material per submesh).
        soups[m] = SceneBvh::MeshGeometryView{positions[m], normals[m], texCoords[m],
                                              source.Indices, {}};
    }

    std::vector<SceneBvh::ThreadedBvh> bvhs(meshCount);
    SceneBvh::ThreadedBvhBuilder::BuildMany(EngineCore::GetInstance().FindJobSystem(), soups, bvhs);

    // The shared BLAS stamps its triangles with the mesh's default material;
    // each instance then overrides it with its own slot below, so two instances
    // of one mesh shade with two materials off ONE tree.
    std::vector<uint32_t> meshDefaultMaterialSlots(meshCount);
    for (size_t m = 0; m < meshCount; ++m)
        meshDefaultMaterialSlots[m] = m_PlanMeshes[m].DefaultMaterialSlot;

    const SceneBvh::PooledThreadedBvh pooled = PoolThreadedBvhs(bvhs, meshDefaultMaterialSlots);

    std::vector<Mathematics::AABB> localBounds(meshCount);
    for (size_t m = 0; m < meshCount; ++m)
        localBounds[m] = bvhs[m].LocalBounds;

    // Skinned ranges for the per-tick GPU refit, with vertex bases re-derived
    // by the pool's own running-sum rule (VertexData appended verbatim, in
    // input order). A skinned instance's TLAS entry gets INFLATED local
    // bounds: the CPU-packed TLAS holds build-time (bind pose) boxes and is
    // not repacked per pose, so the instance box must conservatively contain
    // every reachable pose — a miss there is a wrong trace, not a slow one.
    m_SkinnedRefitRanges.clear();
    {
        uint32_t vertexBase = 0;
        for (size_t m = 0; m < meshCount; ++m)
        {
            const uint32_t vertexCount = bvhs[m].VertexCount();
            if (m_PlanMeshes[m].SkinnedRuntimeId != 0u && !pooled.Ranges[m].IsEmpty())
            {
                SkinnedRefitRange range;
                range.SkinnedRuntimeId = m_PlanMeshes[m].SkinnedRuntimeId;
                range.GpuMeshIndex = m_PlanMeshes[m].GpuMeshIndex;
                range.NodeBegin = pooled.Ranges[m].NodeBegin;
                range.NodeCount = pooled.Ranges[m].NodeEnd - pooled.Ranges[m].NodeBegin;
                range.VertexBegin = vertexBase;
                range.VertexCount = vertexCount;
                m_SkinnedRefitRanges.push_back(range);

                constexpr float kSkinnedBoundsScale = 1.5f;
                const Mathematics::Vector3 centre =
                    (localBounds[m].min + localBounds[m].max) * 0.5f;
                const Mathematics::Vector3 half =
                    (localBounds[m].max - localBounds[m].min) * (0.5f * kSkinnedBoundsScale);
                localBounds[m] = Mathematics::AABB{centre - half, centre + half};
            }
            vertexBase += vertexCount;
        }
    }

    const SceneBvh::PackedTlas packed =
        SceneBvh::TlasPacker::Pack(m_PlanMaterials, BuildTlasInstances(pooled.Ranges, localBounds));
    if (packed.IsEmpty() || pooled.Nodes.empty())
    {
        m_BuiltBlasRanges.clear();
        m_BuiltLocalBounds.clear();
        ReleaseBuffers();
        return true;
    }

    ReleaseBuffers();
    const bool uploaded =
        UploadBuffer(m_Buffers.PackedScene, packed.Buffer.data(),
                     packed.Buffer.size() * sizeof(float), "DDGI.Sw.PackedScene") &&
        UploadBuffer(m_Buffers.Nodes, pooled.Nodes.data(),
                     pooled.Nodes.size() * sizeof(uint32_t), "DDGI.Sw.Nodes") &&
        UploadBuffer(m_Buffers.TriangleIndices, pooled.TriangleIndices.data(),
                     pooled.TriangleIndices.size() * sizeof(uint32_t), "DDGI.Sw.TriangleIndices") &&
        UploadBuffer(m_Buffers.TriangleMaterials, pooled.TriangleMaterials.data(),
                     pooled.TriangleMaterials.size() * sizeof(uint32_t),
                     "DDGI.Sw.TriangleMaterials") &&
        UploadBuffer(m_Buffers.VertexData, pooled.VertexData.data(),
                     pooled.VertexData.size() * sizeof(float), "DDGI.Sw.VertexData");
    if (!uploaded)
    {
        Logger::Log::Error("DDGISceneService: software scene upload failed; lane stays inactive");
        m_BuiltBlasRanges.clear();
        m_BuiltLocalBounds.clear();
        ReleaseBuffers();
        return true;
    }

    m_Buffers.PackedSceneBytes       = packed.Buffer.size() * sizeof(float);
    m_Buffers.NodesBytes             = pooled.Nodes.size() * sizeof(uint32_t);
    m_Buffers.TriangleIndicesBytes   = pooled.TriangleIndices.size() * sizeof(uint32_t);
    m_Buffers.TriangleMaterialsBytes = pooled.TriangleMaterials.size() * sizeof(uint32_t);
    m_Buffers.VertexDataBytes        = pooled.VertexData.size() * sizeof(float);
    m_Buffers.TlasNodeCount          = packed.TlasNodeCount;
    m_Buffers.InstanceBase           = packed.InstanceBase;
    m_Buffers.TlasBase               = packed.TlasBase;
    m_ParticipatingInstanceCount     = packed.InstanceCount;

    m_BuiltBlasRanges = pooled.Ranges;
    m_BuiltLocalBounds = std::move(localBounds);
    m_BuiltMaterials = m_PlanMaterials;
    m_PendingMaterials.clear();
#if GE_ENABLE_METRICS
    Debug::DebugMetrics::Get().PushSample("DDGI/Software/GeometryRebuilds",
        static_cast<float>(s_SoftwareGeometryRebuilds.fetch_add(1) + 1));
#endif
    Logger::Log::Debug("DDGI: rebuilt software scene geometry ({} meshes, {} instances)",
                       meshCount, m_ParticipatingInstanceCount);
    return true;
}

std::vector<SceneBvh::TlasInstance> DDGISceneService::BuildTlasInstances(
    const std::vector<SceneBvh::PooledBvhRange>& ranges, const std::vector<Mathematics::AABB>& localBounds) const
{
    std::vector<SceneBvh::TlasInstance> tlasInstances;
    tlasInstances.reserve(m_PlanParticipants.size());
    for (const Participant& participant : m_PlanParticipants)
    {
        const SceneBvh::PooledBvhRange& range = ranges[participant.PlanMeshSlot];
        if (range.IsEmpty())
            continue;  // mesh built empty, or the pool refused it
        SceneBvh::TlasInstance instance;
        instance.WorldFromLocal = participant.WorldFromLocal;
        instance.LocalBounds    = localBounds[participant.PlanMeshSlot];
        instance.BlasRoot       = range.NodeBegin;
        instance.BlasEnd        = range.NodeEnd;
        instance.MaterialSlot   = participant.MaterialSlot;
        instance.GIEmitter      = participant.GIEmitter;
        instance.DoubleSided    = participant.DoubleSided;
        tlasInstances.push_back(instance);
    }
    return tlasInstances;
}

bool DDGISceneService::RepackInstancesFromPlan()
{
    // The cached pool describes the plan mesh set the last full rebuild saw.
    // A matching structure hash is what says the current plan is that same
    // set, so a size mismatch here means the two got out of step and the
    // cheap path must not be trusted with it.
    if (m_BuiltBlasRanges.size() != m_PlanMeshes.size() || m_BuiltBlasRanges.empty())
        return false;
    if (!m_Buffers.IsValid())
        return false;

    const SceneBvh::PackedTlas packed = SceneBvh::TlasPacker::Pack(
        m_PlanMaterials, BuildTlasInstances(m_BuiltBlasRanges, m_BuiltLocalBounds));
    if (packed.IsEmpty())
        return false;

    // Only the packed buffer is rewritten. Nodes, triangle indices, triangle
    // materials and vertex data are all local-space BLAS content that no
    // instance transform can touch, so their handles — and any descriptor
    // already written against them — stay valid.
    if (!UploadBuffer(m_Buffers.PackedScene, packed.Buffer.data(),
                      packed.Buffer.size() * sizeof(float), "DDGI.Sw.PackedScene"))
    {
        // Dropping the cache sends the caller down the full-rebuild path,
        // which re-creates every buffer — the only recovery available when the
        // packed buffer is the one that failed to allocate.
        m_BuiltBlasRanges.clear();
        m_BuiltLocalBounds.clear();
        ReleaseBuffers();
        return false;
    }

    m_Buffers.PackedSceneBytes   = packed.Buffer.size() * sizeof(float);
    m_Buffers.TlasNodeCount      = packed.TlasNodeCount;
    m_Buffers.InstanceBase       = packed.InstanceBase;
    m_Buffers.TlasBase           = packed.TlasBase;
    m_ParticipatingInstanceCount = packed.InstanceCount;
    m_BuiltMaterials = m_PlanMaterials;
    m_PendingMaterials.clear();
    return true;
}

bool DDGISceneService::QueueMaterialUpdatesFromPlan()
{
    if (!m_Buffers.IsValid() || m_BuiltMaterials.empty())
        return false;
    std::vector<DDGIMaterialUpdateRange> ranges;
    if (!PlanDDGIMaterialUpdates(m_BuiltMaterials, m_PlanMaterials, ranges))
        return false;
    // Compare against the last submitted table, not a pending edit: if an
    // upload allocation fails, a newer edit must retain all unsent changes.
    m_PendingMaterials = m_PlanMaterials;
    return true;
}

bool DDGISceneService::DeclareMaterialUploads(Rendering::RenderGraph::RGFrame& frame,
                                              Rendering::RenderGraph::RGBuffer packedScene)
{
    namespace RG = Rendering::RenderGraph;
    if (m_PendingMaterials.empty())
        return true;
    std::vector<DDGIMaterialUpdateRange> ranges;
    if (!packedScene.IsValid() ||
        !PlanDDGIMaterialUpdates(m_BuiltMaterials, m_PendingMaterials, ranges))
        return false;

    struct Copy
    {
        Rendering::BufferHandle Source;
        uint64_t SourceOffset;
        uint64_t DestinationOffset;
        uint64_t Bytes;
    };
    std::vector<Copy> copies;
    uint64_t recordCount = 0;
    for (const auto& range : ranges)
        recordCount += range.Count;
    if (recordCount > 0)
    {
        const auto upload = frame.AllocUpload(recordCount * sizeof(SceneBvh::UberMaterial));
        if (!upload.Ptr)
            return false;
        const auto source = frame.ImportExternalBuffer(
            "DDGI.Sw.MaterialUpload", upload.Buffer,
            upload.Offset + recordCount * sizeof(SceneBvh::UberMaterial));
        uint64_t offset = 0;
        for (const auto& range : ranges)
        {
            const uint64_t bytes = range.Count * sizeof(SceneBvh::UberMaterial);
            std::memcpy(static_cast<char*>(upload.Ptr) + offset,
                        m_PendingMaterials.data() + range.First, bytes);
            copies.push_back({upload.Buffer, upload.Offset + offset,
                              range.First * sizeof(SceneBvh::UberMaterial), bytes});
            offset += bytes;
        }
        frame.AddPass("DDGI.Sw.UpdateMaterials", Rendering::PassPhase::kEarlySetup,
            [source, packedScene](RG::RGPassBuilder& pass)
            {
                pass.PreventCulling();
                pass.Read(source, RG::RGBufferRead::CopySrc);
                pass.Write(packedScene, RG::RGBufferWrite::CopyDst);
            },
            [copies = std::move(copies), packedScene](RG::RGContext& ctx)
            {
                for (const auto& copy : copies)
                    ctx.Cmd->CopyBuffer(copy.Source, ctx.GetBuffer(packedScene), copy.Bytes,
                                        copy.SourceOffset, copy.DestinationOffset);
            });
#if GE_ENABLE_METRICS
        Debug::DebugMetrics::Get().PushSample("DDGI/Software/MaterialPatches",
            static_cast<float>(s_SoftwareMaterialPatches.fetch_add(1) + 1));
#endif
        Logger::Log::Debug("DDGI: patched {} software material records in {} ranges",
                           recordCount, ranges.size());
    }
    m_BuiltMaterials = std::move(m_PendingMaterials);
    m_PendingMaterials.clear();
    return true;
}

void DDGISceneService::ReleaseBuffers()
{
    for (Rendering::BufferHandle* buffer :
         {&m_Buffers.PackedScene, &m_Buffers.Nodes, &m_Buffers.TriangleIndices,
          &m_Buffers.TriangleMaterials, &m_Buffers.VertexData})
    {
        if (buffer->IsValid())
            m_RetiredBuffers.push_back(RetiredBuffer{*buffer, m_FrameClock});
    }
    m_Buffers = SceneBuffers{};
    m_TraceFrame.Reset();
    m_BuiltMaterials.clear();
    m_PendingMaterials.clear();
}

bool DDGISceneService::UploadBuffer(Rendering::BufferHandle& buffer, const void* data,
                                    uint64_t bytes, const char* debugName)
{
    if (buffer.IsValid())
    {
        m_RetiredBuffers.push_back(RetiredBuffer{buffer, m_FrameClock});
        buffer = {};
    }
    if (bytes == 0 || !data)
        return false;

    Rendering::BufferDesc desc{};
    desc.size        = static_cast<size_t>(bytes);
    desc.usage       = static_cast<uint32_t>(Rendering::BufferUsage::Storage) |
                       static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    desc.persistent  = true;
    desc.debugName   = debugName;
    buffer           = m_Device->CreateBuffer(desc);
    if (!buffer.IsValid())
        return false;

    m_Device->UpdateBuffer(buffer, 0, static_cast<size_t>(bytes), data);
    return true;
}

}  // namespace GameEngine::Engine::Renderer
