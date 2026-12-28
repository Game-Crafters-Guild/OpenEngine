#include "Particles/Rendering/ParticleExtraction.h"

#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Core/CpuProfiler.h"
#include "Core/DebugMetrics.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Particles/Rendering/ParticleRenderData.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/DeviceFrameCounter.h"
#include "Rendering/ParticleDraw/ParticleDrawBuild.h"
#include "Rendering/ParticleDraw/ParticleDrawClasses.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Particles
{
using Engine::Renderer::DrawBindings;
using Engine::Renderer::DrawCommand;
using Engine::Renderer::ExtractedLight;
using Engine::Renderer::ForwardEmitContext;
using Engine::Renderer::Material;
using Engine::Renderer::PrimitiveGenerator;
using Engine::Renderer::RenderServices;

namespace
{
// What an emitter without a ParticleRenderer draws with.
const Components::ParticleRenderer kDefaultRenderer{};

// How often a material asset an emitter draws from is checked for edits, in extraction frames.
constexpr uint64 kSourceMaterialCheckInterval = 30u;

// How far a mesh reaches from the particle it draws at, for unit size and scale.
float MeshExtent(const Rendering::MeshGPUEntry& mesh)
{
    const auto& c = mesh.bounds.center;
    return mesh.bounds.Radius() + std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
}

// The material properties of the wing flutter (particle_vertex.glsl), which moves mesh vertices in emitter space.
constexpr StringId kWingFlutterName = HashStringId("wingFlutter");
constexpr StringId kWingMinimumName = HashStringId("wingMin");
constexpr StringId kWingMaximumName = HashStringId("wingMax");
// The vertex stage turns the flutter on above this value of wingFlutter.
constexpr float kWingFlutterOnAbove = 0.5f;
// The largest wing mask that scales the flap (GE_ParticleWingDisplacement clamps it to [0.02, 0.5]).
constexpr float kWingMaskMaximum = 0.5f;

// How far the wing flutter of `material` moves a mesh vertex, in meters: 0 when the flutter is off. The particle's
// size and scale do not scale the flap.
float WingFlutterReach(const Material& material)
{
    if (material.GetFloat(kWingFlutterName) <= kWingFlutterOnAbove)
        return 0.0f;
    return kWingMaskMaximum *
           std::max(std::abs(material.GetFloat(kWingMinimumName)), std::abs(material.GetFloat(kWingMaximumName)));
}

// The pixels that a record's screen rectangle grows by on each side. They hold the sprite that a material holds a
// pixel wide (GE_ParticleHeldSize, 0.71 px from its center), the TAA jitter (0.5 px) and the rasterizer's snap, also
// when the view's height falls to a third of the height of its last frame.
constexpr float kScreenRectMarginPixels = 4.0f;

// The raster height that the margin uses for a view that has not drawn: the margin holds for a view of 20 px or more.
constexpr float kUnknownRasterHeight = 64.0f;

// The margin of a view's screen rectangles in NDC units. A pixel is 2 / height high, and the projection's x scale
// over its y scale times that wide, as GE_ParticlePixelSize makes it. A letterbox maps NDC to its own rows.
Mathematics::Vector2 ScreenRectMargin(const Engine::Renderer::ViewRegistry& views, Rendering::ViewId view,
                                      const Rendering::CameraData& camera)
{
    float height = static_cast<float>(views.GetViewWorldViewportHeight(view));
    const auto letterbox = views.GetViewLetterbox(view);
    if (letterbox.active && letterbox.height > 0u)
        height = height > 0.0f ? std::min(height, static_cast<float>(letterbox.height)) : static_cast<float>(letterbox.height);
    if (height <= 0.0f)
        height = kUnknownRasterHeight;
    const float pixelHigh = 2.0f / height;
    const float pixelWide = pixelHigh * std::abs(camera.proj[0][0] / camera.proj[1][1]);
    return {kScreenRectMarginPixels * pixelWide, kScreenRectMarginPixels * pixelHigh};
}

// Distinguishes the material GUIDs of extractions that share one RenderServices (one per world).
uint64 NextExtractionInstance()
{
    static std::atomic<uint64> next{1u};
    return next.fetch_add(1u, std::memory_order_relaxed);
}

// The compatibility profile binds a set of textures for each material, so there a draw keeps one material.
bool MaterialsShareDraws()
{
    return !Rendering::IsCompatShaderProfile();
}

} // namespace

struct ParticleExtraction::Impl
{
    // Deepest pacing any backend reports, plus one for the update phase. Fixed
    // rather than derived so the ring arrays stay plain std::array.
    static constexpr std::size_t kSortedIndirectionSlots =
        GameEngine::Rendering::IDevice::kMaxSupportedFramesInFlight + 1u;

    struct EmitterRenderCache
    {
        // Per-view sorted indirection ring, one element per device frame. Its depth
        // is kSortedIndirectionSlots, which exceeds the device's pacing by the
        // update-phase margin Extract is written in (FrameBufferAllocator::BeginFrame
        // states the rule), so the element being written is never one a frame in
        // flight still reads.
        struct SortedViewBuffer
        {
            std::array<GameEngine::Rendering::BufferHandle, kSortedIndirectionSlots> IndirectionBuffers{};
            std::array<uint32, kSortedIndirectionSlots> Capacities{};

            void Release(GameEngine::Rendering::IDevice& device)
            {
                for (auto& buffer : IndirectionBuffers)
                {
                    if (buffer.IsValid())
                        device.DestroyBuffer(buffer);
                    buffer = {};
                }
                Capacities.fill(0);
            }
        };

        GUID MaterialGuid = GUID::Null();
        // The effective document the emitter draws with, serialized: its key in m_SharedMaterials.
        std::string MaterialDescription;
        // The renderer that the material and the meshes were resolved for.
        Components::ParticleRenderer MaterialRenderer{};
        bool MaterialInitialized = false;
        // The registered material of the document. The registry keeps it until the registry shuts down.
        Material* ResolvedMaterial = nullptr;
        // The material asset that the renderer names is loading: the material resolves again each frame.
        bool MaterialPending = false;
        // The value of m_SourceEpoch when the material was resolved.
        uint64 SourceEpoch = 0;
        // The material asset that the material was built from, null for none. It holds one use of its entry in
        // m_SourceMaterials.
        GUID SourceMaterialGuid{};
        GUID RequestedMaterial{};
        std::array<GUID, Components::ParticleMaxMeshes> RequestedMeshes{};
        // The registered meshes that the renderer names, their extents (MeshExtent), and the registry revision
        // they were resolved at. While a mesh is not registered, the meshes resolve again each frame.
        std::array<Rendering::MeshGPUHandle, Components::ParticleMaxMeshes> Meshes{};
        std::array<float, Components::ParticleMaxMeshes> MeshExtents{};
        uint32 MeshCount = 0;
        bool MeshesResolved = false;
        bool MeshesPending = false;
        uint64 MeshRevision = 0;
        // The Particle Sheet of a Lit renderer: the asset it names, and what that asset resolved to at the given
        // revision and frame. The document was built with MaterialSheet.
        GUID SheetGuid{};
        std::weak_ptr<const Particles::ParticleSheetAsset> SheetAsset;
        std::optional<Particles::ParticleSheet> Sheet;
        uint64 SheetRevision = 0;
        uint64 NextSheetCheckFrame = 0;
        std::optional<Particles::ParticleSheet> MaterialSheet;
        // On the heap: the frame's emitters point to it while other emitters enter m_EmitterCaches.
        std::unique_ptr<ParticleKeptRecords> Kept = std::make_unique<ParticleKeptRecords>();
    };

    // One registered material per distinct effective document, shared by every emitter drawing
    // with it so their particles merge into the same draws. A document no emitter draws with any
    // more gives its GUID back, and the next new document re-registers that GUID in place: the
    // registry holds at most as many particle materials as there were distinct documents at once,
    // however many values an author drags through.
    struct SharedMaterial
    {
        GUID Guid;
        uint32 Users = 0;
    };

    // A material asset that emitter materials are built from: a copy of its document, which PollSourceMaterials
    // compares with the asset, and the number of emitter caches whose material is built from it. One poll per
    // asset serves every emitter using it.
    struct SourceMaterial
    {
        MaterialDocument Document;
        uint64 NextCheckFrame = 0;
        uint32 Users = 0;
    };

    struct ParticleInstancedPushConstants
    {
        uint64 IndirectionAddress = 0;
        uint64 GpuInstancesAddress = 0;
    };

    FlatMap<ECS::EntityHandle, EmitterRenderCache> m_EmitterCaches;
    // The simulation's MembershipRevision when the caches were last checked for emitters that left it.
    uint64 m_CheckedMembership = std::numeric_limits<uint64>::max();
    FlatMap<std::string, SharedMaterial> m_SharedMaterials;
    std::vector<GUID> m_RecycledMaterialGuids;
    uint32 m_IssuedMaterialGuids = 0;
    const uint64 m_Instance = NextExtractionInstance();
    FlatMap<GUID, SourceMaterial> m_SourceMaterials;
    // Steps when the document of a source material changes. An emitter whose material was resolved at another
    // value resolves its material again.
    uint64 m_SourceEpoch = 0;
    std::shared_ptr<ParticleWorldState> m_ParticleState;
    std::unique_ptr<ParticleSimulationSystem> m_FallbackSimulation;
    EmitterRenderCache::SortedViewBuffer m_ParticleBuffers;
    FlatMap<GameEngine::Rendering::ViewId, EmitterRenderCache::SortedViewBuffer> m_ViewBuffers;
    // The frame's build: its input, which Prepare fills, and its result, which Publish reads.
    ParticleDrawFrame m_Frame;
    ParticleDrawBuild m_Build;
    ParticleDrawClasses m_DrawClasses;
    // What the last Extract built and drew: the count fields of ParticleExtractionStats.
    ParticleExtractionStats m_Counts;
    // Draw commands hold spans into these until graph declaration, so each is reserved for the
    // whole frame before the first command is built and never reallocates while it is filled.
    std::vector<ParticleInstancedPushConstants> m_ParticlePushConstants;
    std::vector<uint32> m_CompatBaseParticles;
    std::vector<DrawBindings::BufferEntry> m_CompatParticleBindings;
    // Emptied, not erased, every frame so each view's command storage is kept.
    FlatMap<GameEngine::Rendering::ViewId, std::vector<DrawCommand>> m_ParticleForwardCommands;
    // RAII: unregisters on destruction, safe if RenderServices died first.
    ScopedSubscription m_ParticleForwardProducer;
    Rendering::DrawProducerId m_DrawProducer = Rendering::DrawProducerRegistry::kOther; // "Particles"
    uint64 m_ParticleFrameCounter = 0u;
    // Unwraps the device's frame slot so all kSortedIndirectionSlots elements
    // rotate: the slot's VALUE would cap the rotation at the device's pacing.
    GameEngine::Rendering::DeviceFrameCounter m_SortedIndirectionFrameCounter;

    RenderServices* m_RenderServices = nullptr;
    std::weak_ptr<std::atomic<bool>> m_RenderServicesAlive;

    struct FrameContext
    {
        RenderServices* Services;
        Rendering::MeshGPUHandle SpriteMesh;
        uint64 FrameId;
        // The mesh registry's content revision at the start of the frame.
        uint64 MeshRevision;
    };

    Rendering::BufferHandle EnsureBuffer(Rendering::IDevice* device, uint32 frameSlot, bool useDeviceAddress,
                                         EmitterRenderCache::SortedViewBuffer& buffers, uint32 count,
                                         size_t stride, const char* name)
    {
        auto& buffer = buffers.IndirectionBuffers[frameSlot];
        auto& capacity = buffers.Capacities[frameSlot];
        if (buffer.IsValid() && capacity >= count)
            return buffer;
        if (buffer.IsValid())
            device->DestroyBuffer(buffer);
        capacity = std::bit_ceil(std::max(count, 64u));
        Rendering::BufferDesc desc{};
        desc.size = static_cast<size_t>(capacity) * stride;
        desc.usage = static_cast<uint32>(Rendering::BufferUsage::Storage) |
                     static_cast<uint32>(Rendering::BufferUsage::TransferDst);
        if (useDeviceAddress)
            desc.usage |= static_cast<uint32>(Rendering::BufferUsage::ShaderDeviceAddress);
        desc.memoryUsage = Rendering::BufferMemoryUsage::Upload;
        desc.persistent = true;
        desc.debugName = name;
        buffer = device->CreateBuffer(desc);
        return buffer;
    }

    // Takes the counts of the build and publishes the frame's counts as monitors.
    void PublishCounts()
    {
        const ParticleDrawBuild::BuildCounts& built = m_Build.Counts();
        m_Counts.ViewsCulled = built.ViewsCulled;
        m_Counts.EmittersBuilt = built.EmittersBuilt;
        m_Counts.EmittersDrawn = built.EmittersDrawn;
        m_Counts.RecordsBuilt = static_cast<uint32>(m_Build.Records().size()) - built.RecordsKept;
        m_Counts.RecordsKept = built.RecordsKept;
        m_Counts.RecordsDrawn = built.RecordsDrawn;
        m_Counts.SortCompares = built.SortCompares;
        m_Counts.RegroupLookups = built.RegroupLookups;
        m_Counts.LightsSubmitted = static_cast<uint32>(m_Build.Lights().size());
        auto& metrics = Debug::DebugMetrics::Get();
        metrics.PushSample("Particles/EmittersTicked", static_cast<float>(m_Counts.EmittersTicked));
        metrics.PushSample("Particles/EmittersVisited", static_cast<float>(m_Counts.EmittersVisited));
        metrics.PushSample("Particles/ViewsCulled", static_cast<float>(m_Counts.ViewsCulled));
        metrics.PushSample("Particles/EmittersBuilt", static_cast<float>(m_Counts.EmittersBuilt));
        metrics.PushSample("Particles/EmittersDrawn", static_cast<float>(m_Counts.EmittersDrawn));
        metrics.PushSample("Particles/RecordsBuilt", static_cast<float>(m_Counts.RecordsBuilt));
        metrics.PushSample("Particles/RecordsKept", static_cast<float>(m_Counts.RecordsKept));
        metrics.PushSample("Particles/RecordsDrawn", static_cast<float>(m_Counts.RecordsDrawn));
        metrics.PushSample("Particles/SortCompares", static_cast<float>(m_Counts.SortCompares));
        metrics.PushSample("Particles/ResolveLookups", static_cast<float>(m_Counts.ResolveLookups));
        metrics.PushSample("Particles/RegroupLookups", static_cast<float>(m_Counts.RegroupLookups));
        metrics.PushSample("Particles/LightsSubmitted", static_cast<float>(m_Counts.LightsSubmitted));
    }

    GUID IssueMaterialGuid()
    {
        if (!m_RecycledMaterialGuids.empty())
        {
            const GUID guid = m_RecycledMaterialGuids.back();
            m_RecycledMaterialGuids.pop_back();
            return guid;
        }
        return GUID::Derive(GUID::Null(), "engine/particles/" + std::to_string(m_Instance) + "/" +
                                              std::to_string(m_IssuedMaterialGuids++));
    }

    void ReleaseMaterial(EmitterRenderCache& cache)
    {
        if (cache.MaterialDescription.empty())
            return;
        auto* shared = m_SharedMaterials.Find(cache.MaterialDescription);
        if (shared && --shared->Users == 0)
        {
            if (const Material* material = m_RenderServices ? m_RenderServices->Materials().Registry().Find(shared->Guid)
                                                            : nullptr)
                m_DrawClasses.Forget(*material);
            m_RecycledMaterialGuids.push_back(shared->Guid);
            m_SharedMaterials.Erase(cache.MaterialDescription);
        }
        cache.MaterialDescription.clear();
        cache.MaterialGuid = GUID::Null();
    }

    // The registered material for `doc`, shared with every emitter drawing the same document.
    Material* AcquireMaterial(RenderServices& services, EmitterRenderCache& cache, const MaterialDocument& doc)
    {
        std::string description = SerializeMaterialDocument(doc).dump();
        if (description != cache.MaterialDescription)
        {
            ReleaseMaterial(cache);
            const bool added = !m_SharedMaterials.Contains(description);
            SharedMaterial& shared = m_SharedMaterials.GetOrInsert(description);
            if (added)
                shared.Guid = IssueMaterialGuid();
            ++shared.Users;
            cache.MaterialGuid = shared.Guid;
            cache.MaterialDescription = std::move(description);
            if (added)
                return services.Materials().RegisterMaterialFromDocument(cache.MaterialGuid, doc);
        }
        Material* material = services.Materials().Registry().Find(cache.MaterialGuid);
        return material ? material : services.Materials().RegisterMaterialFromDocument(cache.MaterialGuid, doc);
    }

    // Checks each material asset that emitter materials are built from for edits, every
    // kSourceMaterialCheckInterval frames. An edit steps m_SourceEpoch. A check without an edit allocates nothing.
    void PollSourceMaterials(AssetManager* assets, uint64 frameId)
    {
        for (auto& [guid, source] : m_SourceMaterials)
        {
            if (frameId < source.NextCheckFrame)
                continue;
            source.NextCheckFrame = frameId + kSourceMaterialCheckInterval;
            ++m_Counts.ResolveLookups;
            const auto asset = assets ? std::dynamic_pointer_cast<MaterialAsset>(assets->GetAsset(guid)) : nullptr;
            if (!asset || asset->GetDocument() == source.Document)
                continue;
            source.Document = asset->GetDocument();
            ++m_SourceEpoch;
        }
    }

    enum class SheetState
    {
        None,
        Loading,
        Ready,
    };

    // Resolves the Particle Sheet of a Lit renderer into cache.Sheet. A loading sheet draws nothing yet; a missing,
    // failed or foreign asset gives None. The textures resolve again when the revision moves and every
    // kSourceMaterialCheckInterval frames, so a texture imported after the sheet is found.
    SheetState ResolveSheet(EmitterRenderCache& cache, AssetManager* assets,
                            const Components::ParticleRenderer& renderer, uint64 frameId)
    {
        const GUID guid =
            renderer.Lighting == Components::ParticleLightingMode::Lit ? renderer.Sheet.ToGuid() : GUID::Null();
        // Another sheet resolves at once: two sheets that each loaded once have the same revision.
        if (guid != cache.SheetGuid)
        {
            cache.SheetGuid = guid;
            cache.Sheet.reset();
        }
        if (assets && !guid.IsNull())
            ++m_Counts.ResolveLookups;
        const AssetRequestResult request =
            assets && !guid.IsNull() ? assets->GetAssetOrRequestLoad(guid) : AssetRequestResult{};
        const auto asset = std::dynamic_pointer_cast<Particles::ParticleSheetAsset>(request.Instance);
        if (asset && asset->Document())
        {
            if (!cache.Sheet || asset->Revision() != cache.SheetRevision || frameId >= cache.NextSheetCheckFrame)
            {
                cache.Sheet = asset->Resolve(*assets);
                cache.SheetRevision = asset->Revision();
                cache.NextSheetCheckFrame = frameId + kSourceMaterialCheckInterval;
            }
            cache.SheetAsset = asset;
            return SheetState::Ready;
        }
        cache.Sheet.reset();
        return request.State == AssetRequestState::Loading ? SheetState::Loading : SheetState::None;
    }

    // The sheet state of the renderer. ResolveSheet runs again only when the renderer names another sheet, the
    // sheet asset changed or is gone, or the periodic check is due. `resolved` tells whether it ran.
    SheetState CurrentSheet(EmitterRenderCache& cache, const Components::ParticleRenderer& renderer, uint64 frameId,
                            bool& resolved)
    {
        const GUID guid =
            renderer.Lighting == Components::ParticleLightingMode::Lit ? renderer.Sheet.ToGuid() : GUID::Null();
        resolved = false;
        if (guid.IsNull() && cache.SheetGuid.IsNull())
            return SheetState::None;
        if (guid == cache.SheetGuid && cache.Sheet && frameId < cache.NextSheetCheckFrame)
            if (const auto asset = cache.SheetAsset.lock(); asset && asset->Revision() == cache.SheetRevision)
                return SheetState::Ready;
        resolved = true;
        return ResolveSheet(cache, m_ParticleState ? m_ParticleState->Assets : nullptr, renderer, frameId);
    }

    // Makes `asset` (null for none) the material asset that the emitter's material is built from. The poll checks
    // an asset while the material of an emitter is built from it.
    void UseSourceMaterial(EmitterRenderCache& cache, const MaterialAsset* asset, uint64 frameId)
    {
        const GUID guid = asset ? asset->GetGUID() : GUID::Null();
        if (guid == cache.SourceMaterialGuid)
            return;
        ReleaseSourceMaterial(cache);
        if (!asset)
            return;
        SourceMaterial& source = m_SourceMaterials.GetOrInsert(guid);
        if (source.Users++ == 0)
        {
            source.Document = asset->GetDocument();
            source.NextCheckFrame = frameId + kSourceMaterialCheckInterval;
        }
        cache.SourceMaterialGuid = guid;
    }

    // Gives back the emitter's use of its material asset. The poll forgets an asset that no emitter uses.
    void ReleaseSourceMaterial(EmitterRenderCache& cache)
    {
        if (cache.SourceMaterialGuid.IsNull())
            return;
        auto* source = m_SourceMaterials.Find(cache.SourceMaterialGuid);
        if (source && --source->Users == 0)
            m_SourceMaterials.Erase(cache.SourceMaterialGuid);
        cache.SourceMaterialGuid = GUID::Null();
    }

    // Resolves the material that the emitter draws with into cache.ResolvedMaterial when its renderer, its sheet
    // or a source material changed, and while the material asset that it names loads. False while its sheet
    // loads: the emitter draws nothing yet.
    bool ResolveMaterial(const FrameContext& frame, EmitterRenderCache& cache,
                         const Components::ParticleRenderer& renderer, bool rendererChanged)
    {
        bool sheetResolved = false;
        if (CurrentSheet(cache, renderer, frame.FrameId, sheetResolved) == SheetState::Loading)
            return false;
        const bool due = !cache.MaterialInitialized || !cache.ResolvedMaterial || rendererChanged ||
                         cache.SourceEpoch != m_SourceEpoch || (sheetResolved && cache.MaterialSheet != cache.Sheet);
        if (!due && !cache.MaterialPending)
            return true;
        std::shared_ptr<MaterialAsset> sourceMaterial;
        auto* assets = EngineCore::GetInstance().TryGetAssetManager();
        const GUID guid = renderer.Material.ToGuid();
        if (assets && !guid.IsNull())
        {
            ++m_Counts.ResolveLookups;
            sourceMaterial = std::dynamic_pointer_cast<MaterialAsset>(assets->GetAsset(guid));
            if (!sourceMaterial && cache.RequestedMaterial != guid)
            {
                cache.RequestedMaterial = guid;
                assets->LoadAsset(guid, [](auto) {});
            }
        }
        cache.MaterialPending = assets && !guid.IsNull() && !sourceMaterial;
        // While the material asset loads, the emitter keeps the material that it has.
        if (!due && !sourceMaterial)
            return true;
        UseSourceMaterial(cache, sourceMaterial.get(), frame.FrameId);
        ++m_Counts.ResolveLookups;
        // Only a material asset can bring keys of another surface; the procedural smoke names none.
        const std::vector<std::string> surfaceKeys =
            sourceMaterial && assets ? ParticleSurfaceTextureKeys(*assets) : std::vector<std::string>{};
        const MaterialDocument doc = BuildParticleRenderMaterialDocument(
            renderer, cache.Sheet ? &*cache.Sheet : nullptr, sourceMaterial ? &sourceMaterial->GetDocument() : nullptr,
            surfaceKeys);
        cache.ResolvedMaterial = AcquireMaterial(*frame.Services, cache, doc);
        cache.MaterialRenderer = renderer;
        cache.MaterialSheet = cache.Sheet;
        cache.MaterialInitialized = true;
        cache.SourceEpoch = m_SourceEpoch;
        return true;
    }

    // Resolves the meshes that the renderer names, and their extents, when the renderer or the mesh registry
    // changed, and while a mesh loads. A mesh asset that has loaded is registered here.
    void ResolveMeshes(const FrameContext& frame, EmitterRenderCache& cache, const Components::ParticleRenderer& renderer,
                       bool rendererChanged)
    {
        const bool due = !cache.MeshesResolved || rendererChanged || cache.MeshesPending ||
                         (cache.MeshCount > 0 && cache.MeshRevision != frame.MeshRevision);
        if (!due)
            return;
        auto& meshReg = frame.Services->GetMeshGPURegistry();
        auto* assets = EngineCore::GetInstance().TryGetAssetManager();
        cache.MeshCount = 0;
        cache.MeshesPending = false;
        for (uint32 slot = 0; slot < Components::ParticleMaxMeshes; ++slot)
        {
            const auto guid = renderer.Meshes[slot].ToGuid();
            if (guid.IsNull())
                continue;
            ++m_Counts.ResolveLookups;
            auto handle = meshReg.FindHandle({guid, 0u});
            if (!handle.IsValid() && assets)
            {
                ++m_Counts.ResolveLookups;
                auto asset = assets->GetAsset(guid);
                if (!asset && cache.RequestedMeshes[slot] != guid)
                {
                    cache.RequestedMeshes[slot] = guid;
                    assets->LoadAsset(guid, [](auto) {});
                }
                if (auto model = std::dynamic_pointer_cast<ModelAsset>(asset))
                {
                    auto handles = meshReg.RegisterModelMeshes(guid, *model);
                    if (!handles.empty())
                        handle = handles.front();
                }
            }
            cache.MeshesPending = cache.MeshesPending || !handle.IsValid();
            if (!handle.IsValid())
                continue;
            ++m_Counts.ResolveLookups;
            const auto* mesh = meshReg.Find(handle);
            cache.MeshExtents[cache.MeshCount] = mesh ? MeshExtent(*mesh) : 0.0f;
            cache.Meshes[cache.MeshCount++] = handle;
        }
        cache.MeshRevision = meshReg.GetContentRevision();
        cache.MeshesResolved = true;
    }

    // Adds the emitter to m_Frame with what it draws with: no material while its material or its sheet loads. It reads
    // no particle and no clock of the emitter: the build does.
    void PrepareEmitter(const FrameContext& frame, const ParticleEmitterState& state,
                        const Components::ParticleRenderer& renderer)
    {
        EmitterRenderCache& cache = m_EmitterCaches.GetOrInsert(state.Entity);
        ParticleDrawEmitter& emitter = m_Frame.Emitters.emplace_back();
        emitter.State = &state;
        emitter.Kept = cache.Kept.get();
        const bool rendererChanged = !(cache.MaterialRenderer == renderer);
        if (!ResolveMaterial(frame, cache, renderer, rendererChanged))
            return;
        const Material* material = cache.ResolvedMaterial;
        if (!material || !material->GetGraphicsPipelineId().IsValid() || material->GetGpuSceneMaterialIndex() == 0xFFFFFFFFu)
            return;
        ResolveMeshes(frame, cache, renderer, rendererChanged);
        ParticleDrawSource& source = emitter.Source;
        // The flipbook plays the grid the material samples: the sheet's under Lit, else the renderer's.
        source.Renderer = WithParticleSheetCells(renderer, cache.Sheet ? &*cache.Sheet : nullptr);
        source.Material = material;
        source.MaterialIndex = material->GetGpuSceneMaterialIndex();
        source.SpriteMesh = frame.SpriteMesh;
        // Every registered mesh that the renderer names draws; an emitter with none draws sprites.
        source.Sprite = cache.MeshCount == 0;
        if (source.Sprite)
        {
            source.Meshes[0] = frame.SpriteMesh;
            source.MeshCount = 1;
            return;
        }
        source.Meshes = cache.Meshes;
        source.MeshExtents = cache.MeshExtents;
        source.MeshCount = cache.MeshCount;
        source.FlutterReach = WingFlutterReach(*material);
    }

    // Erases the cache of `entity` and gives back its material.
    void ForgetEmitter(ECS::EntityHandle entity)
    {
        EmitterRenderCache* cache = m_EmitterCaches.Find(entity);
        if (!cache)
            return;
        ReleaseMaterial(*cache);
        ReleaseSourceMaterial(*cache);
        m_EmitterCaches.Erase(entity);
    }

    // Erases the cache of each emitter that left the simulation, and gives back its material, when an emitter
    // entered or left since the last check. An emitter at rest, or with its renderer switched off, keeps its cache.
    void EvictCachesOfRemovedEmitters(const ParticleWorldState& particles)
    {
        if (particles.MembershipRevision == m_CheckedMembership)
            return;
        m_CheckedMembership = particles.MembershipRevision;
        m_EmitterCaches.EraseIf(
            [this, &particles](ECS::EntityHandle entity, EmitterRenderCache& cache)
            {
                if (particles.Emitters.Contains(entity))
                    return false;
                ReleaseMaterial(cache);
                ReleaseSourceMaterial(cache);
                return true;
            });
    }

    // Copies the views that draw the world into m_Frame. False when the world has no view.
    bool PrepareViews(uint64 worldId)
    {
        const auto& registry = m_RenderServices->Views();
        bool worldHasView = false;
        m_Frame.Views.clear();
        for (const Rendering::ViewDesc& view : registry.GetViews())
        {
            const Rendering::RenderLayerMask layers = view.ActiveRenderLayerMask();
            if ((view.worldId != 0 && view.worldId != worldId) || layers == Rendering::RenderLayerMask::None())
                continue;
            worldHasView = true;
            const auto* camera = registry.FindCameraData(view.cameraId);
            if (!camera)
                continue;
            ParticleDrawView& draw = m_Frame.Views.emplace_back();
            draw.Id = view.id;
            draw.Layers = layers;
            draw.Sector = Engine::Renderer::CameraRenderOriginSector(*camera);
            Rendering::ExtractFrustumPlanes(camera->viewProjRel, draw.Planes.data());
            draw.ViewRel = camera->viewRel;
            draw.ViewProjRel = camera->viewProjRel;
            draw.Eye = Engine::Renderer::CameraEyeRelativeToOrigin(*camera);
            draw.RectMargin = ScreenRectMargin(registry, view.id, *camera);
        }
        return worldHasView;
    }

    // The first part of an extraction: fills m_Frame, the build's input, from the world, the assets and the
    // registries. It belongs to the main thread. False when the world has no view, so the frame draws nothing.
    bool Prepare(ECS::World& world, uint64 worldId)
    {
        m_Frame.Emitters.clear();
        if (!PrepareViews(worldId))
            return false;
        auto& meshReg = m_RenderServices->GetMeshGPURegistry();
        auto spriteMesh = meshReg.FindHandle({PrimitiveGenerator::PlaneSpriteUvGuid(), 0u});
        if (!spriteMesh.IsValid())
            spriteMesh = meshReg.RegisterSubmesh({PrimitiveGenerator::PlaneSpriteUvGuid(), 0u}, PrimitiveGenerator::GeneratePlaneSpriteUv());
        const FrameContext frame{m_RenderServices, spriteMesh, ++m_ParticleFrameCounter, meshReg.GetContentRevision()};
        PollSourceMaterials(EngineCore::GetInstance().TryGetAssetManager(), frame.FrameId);
        // Only the emitters with particles or trails to show, in entity handle order, the order the simulation ran in.
        const ParticleWorldState& particles = *m_ParticleState;
        for (const ParticleEmitterState* entry : particles.Showing)
        {
            ++m_Counts.EmittersVisited;
            // A switched-off renderer draws nothing; an emitter without one draws the default sprites.
            const auto* renderer = world.GetComponent<Components::ParticleRenderer>(entry->Entity);
            if (renderer && !ECS::Entity(&world, entry->Entity).IsEnabled<Components::ParticleRenderer>())
            {
                ForgetEmitter(entry->Entity);
                continue;
            }
            PrepareEmitter(frame, *entry, renderer ? *renderer : kDefaultRenderer);
        }
        EvictCachesOfRemovedEmitters(particles);
        // After the last material of the frame is resolved or given back: Forget renumbers the classes.
        m_DrawClasses.BeginFrame();
        for (ParticleDrawEmitter& emitter : m_Frame.Emitters)
            if (const Material* material = emitter.Source.Material)
                emitter.DrawClass = MaterialsShareDraws() ? m_DrawClasses.ClassOf(*material) : reinterpret_cast<uintptr_t>(material);
        m_Frame.RecordBudget = std::min(particles.Budget * 4u, 262144u);
        m_Frame.ViewsReadOwnRecords = !m_RenderServices->GetDevice()->GetCapabilities().supportsBufferDeviceAddress ||
                                      Rendering::IsCompatShaderProfile();
        return true;
    }

    // Releases the buffers and the commands of the views that are gone.
    void ForgetRemovedViews(Rendering::IDevice& device)
    {
        const auto& views = m_RenderServices->Views().GetViews();
        const auto viewExists = [&views](Rendering::ViewId viewId)
        { return std::any_of(views.begin(), views.end(), [viewId](const auto& view)
                             { return view.id == viewId; }); };
        m_ViewBuffers.EraseIf(
            [&viewExists, &device](Rendering::ViewId view, EmitterRenderCache::SortedViewBuffer& buffers)
            {
                if (viewExists(view))
                    return false;
                buffers.Release(device);
                return true;
            });
        m_ParticleForwardCommands.EraseIf([&viewExists](Rendering::ViewId view, const std::vector<DrawCommand>&)
                                          { return !viewExists(view); });
    }

    // The last part of an extraction: submits the lights, uploads the records and queues the draws of the build. It
    // belongs to the main thread.
    void Publish(uint64 worldId)
    {
        auto* device = m_RenderServices->GetDevice();
        for (const ExtractedLight& light : m_Build.Lights())
            m_RenderServices->SubmitLight(worldId, light);
        ForgetRemovedViews(*device);
        const uint32 frameSlot =
            static_cast<uint32>(m_SortedIndirectionFrameCounter.Tick(device->GetFrameIndex()) % kSortedIndirectionSlots);
        const std::span<const ParticleRenderData> records = m_Build.Records();
        if (records.empty())
        {
            PublishCounts();
            return;
        }
        uint64 particleAddress = 0;
        if (!m_Frame.ViewsReadOwnRecords)
        {
            const auto particleBuffer = EnsureBuffer(device, frameSlot, true, m_ParticleBuffers, static_cast<uint32>(records.size()), sizeof(ParticleRenderData), "ParticleData");
            if (!particleBuffer.IsValid())
                return;
            device->UpdateBuffer(particleBuffer, 0, records.size_bytes(), records.data());
            particleAddress = device->GetBufferDeviceAddress(particleBuffer);
            if (particleAddress == 0)
                return;
        }
        m_ParticlePushConstants.reserve(m_Frame.Views.size());
        if (m_Frame.ViewsReadOwnRecords)
        {
            m_CompatParticleBindings.reserve(m_Frame.Views.size());
            // A view draws at most one run per particle.
            m_CompatBaseParticles.reserve(records.size() * m_Frame.Views.size());
        }
        for (size_t view = 0; view < m_Frame.Views.size(); ++view)
            PublishView(m_Frame.Views[view].Id, m_Build.DrawsOf(view), frameSlot, particleAddress);
        PublishCounts();
    }

    // Uploads what the draws of a view read and queues them. `particleAddress` is the GPU address of the frame's
    // records, or 0 when the view reads its own copy.
    void PublishView(Rendering::ViewId view, const ParticleDrawBuild::ViewDraws& draws, uint32 frameSlot, uint64 particleAddress)
    {
        // Moving particles change this view's pixels without moving an instance or advancing a
        // content epoch, so TAA must not certify the view stationary this frame.
        if (draws.SeesMotion)
            m_RenderServices->NotifyUnversionedMotion(view);
        if (draws.Order.empty())
            return;
        auto* device = m_RenderServices->GetDevice();
        const bool useDeviceAddress = !m_Frame.ViewsReadOwnRecords;
        const std::span<const std::byte> upload = useDeviceAddress ? std::as_bytes(std::span(draws.Order))
                                                                   : std::as_bytes(std::span(draws.Records));
        const auto buffer = EnsureBuffer(device, frameSlot, useDeviceAddress, m_ViewBuffers.GetOrInsert(view),
                                         static_cast<uint32>(draws.Order.size()), upload.size() / draws.Order.size(),
                                         useDeviceAddress ? "ParticleViewIndices" : "ParticleViewData");
        if (!buffer.IsValid())
            return;
        device->UpdateBuffer(buffer, 0, upload.size(), upload.data());
        std::span<const std::byte> nativePush;
        const DrawBindings::BufferEntry* compatBinding = nullptr;
        if (useDeviceAddress)
        {
            const uint64 indexAddress = device->GetBufferDeviceAddress(buffer);
            if (indexAddress == 0)
                return;
            m_ParticlePushConstants.push_back({indexAddress, particleAddress});
            nativePush = std::as_bytes(std::span(&m_ParticlePushConstants.back(), 1));
        }
        else
        {
            // Preserve late-forward blending and sorted batches without BDA.
            // No GPUScene entries or extra shader indirection binding are needed.
            m_CompatParticleBindings.push_back({HashStringId("ParticleInstances"), buffer, 0, upload.size()});
            compatBinding = &m_CompatParticleBindings.back();
        }
        std::vector<DrawCommand>& commands = m_ParticleForwardCommands.GetOrInsert(view);
        // Each draw is one instanced draw of one mesh and one draw class. Its instances blend in their order.
        for (const ParticleRunRegroup::Draw& draw : draws.Runs.Draws())
        {
            const ParticleDrawItem& item = m_Build.Item(draws.Order[draw.First]);
            const auto* mesh = m_RenderServices->GetMeshGPURegistry().Find(item.Mesh);
            if (!mesh)
                continue;
            const ParticleDrawEmitter& emitter = m_Frame.Emitters[item.Emitter];
            DrawCommand& command = commands.emplace_back();
            command.Producer = m_DrawProducer;
            command.Material = MaterialsShareDraws()
                                   ? m_DrawClasses.Bind(static_cast<uint32>(emitter.DrawClass), *emitter.Source.Material)
                                   : emitter.Source.Material;
            command.Geometry.Mesh = item.Mesh;
            command.VertexFlags = mesh->vertexFlags;
            command.PassKeywords = kParticleDrawKeywords;
            command.IndexCount = mesh->indexCount;
            command.InstanceCount = draw.Count;
            command.FirstIndex = mesh->firstIndex;
            command.VertexOffset = static_cast<int32>(mesh->vertexOffset);
            command.FirstInstance = useDeviceAddress ? draw.First : 0u;
            command.Bindings.PushConstants = nativePush;
            if (compatBinding)
            {
                m_CompatBaseParticles.push_back(draw.First);
                command.Bindings.PushConstants = std::as_bytes(std::span(&m_CompatBaseParticles.back(), 1));
                command.Bindings.Buffers = std::span<const DrawBindings::BufferEntry>(compatBinding, 1);
            }
        }
    }
};

ParticleExtraction::ParticleExtraction() : m_Impl(std::make_unique<Impl>()) {}
void ParticleExtraction::SetSimulationState(std::shared_ptr<ParticleWorldState> state)
{
    m_Impl->m_ParticleState = std::move(state);
    m_Impl->m_CheckedMembership = std::numeric_limits<uint64>::max();
    m_Impl->m_FallbackSimulation.reset();
}
ParticleExtractionStats ParticleExtraction::Stats() const
{
    ParticleExtractionStats stats = m_Impl->m_Counts;
    if (const auto& state = m_Impl->m_ParticleState)
    {
        stats.EmitterCount = static_cast<uint32>(state->Showing.size());
        stats.LiveParticles = state->LiveParticles;
        stats.SimulationMs = state->SimulationMs;
    }
    return stats;
}

ParticleExtraction::~ParticleExtraction()
{
    const auto alive = m_Impl->m_RenderServicesAlive.lock();
    if (!alive || !alive->load(std::memory_order_acquire) || !m_Impl->m_RenderServices)
        return;
    auto* device = m_Impl->m_RenderServices->GetDevice();
    if (!device)
        return;
    m_Impl->m_ParticleBuffers.Release(*device);
    for (auto& [view, buffers] : m_Impl->m_ViewBuffers)
        buffers.Release(*device);
}

void ParticleExtraction::EmitForwardCommands(ForwardEmitContext& context)
{
    if (!context.Services)
        return;
    const auto* commands = m_Impl->m_ParticleForwardCommands.Find(context.ViewId);
    if (!commands)
        return;
    for (const auto& command : *commands)
        context.Services->EmitLateForwardCommand(context.ViewId, command);
}

void ParticleExtraction::Extract(ECS::World& world, uint64 worldId, RenderServices* rs, float32 deltaTime)
{
    // Direct users of extraction (tests and custom tools) receive a local CPU
    // simulation. The engine schedule supplies the shared, independently ticked state.
    if (!m_Impl->m_ParticleState)
    {
        m_Impl->m_FallbackSimulation = std::make_unique<ParticleSimulationSystem>();
        m_Impl->m_ParticleState = m_Impl->m_FallbackSimulation->State();
    }
    if (m_Impl->m_FallbackSimulation)
        m_Impl->m_FallbackSimulation->Update(world, deltaTime);
    {
        GE_CPU_PROFILE_SCOPE("Particles.Join");
        m_Impl->m_ParticleState->FinishUpdate(world);
    }
    for (auto& [view, commands] : m_Impl->m_ParticleForwardCommands)
        commands.clear();
    m_Impl->m_ParticlePushConstants.clear();
    m_Impl->m_CompatBaseParticles.clear();
    m_Impl->m_CompatParticleBindings.clear();
    m_Impl->m_Build.Clear();
    m_Impl->m_Counts = {};
    m_Impl->m_Counts.EmittersTicked = m_Impl->m_ParticleState->EmittersTicked;
    if (!rs || !rs->GetDevice())
        return;
    // The representatives of the draw classes are materials of the services' registry.
    if (m_Impl->m_RenderServices != rs)
        m_Impl->m_DrawClasses = {};
    m_Impl->m_RenderServices = rs;
    m_Impl->m_RenderServicesAlive = rs->LifetimeToken();
    if (!m_Impl->m_ParticleForwardProducer)
    {
        m_Impl->m_DrawProducer = Rendering::DrawProducerRegistry::Register("Particles");
        m_Impl->m_ParticleForwardProducer = rs->RegisterForwardEmit(
            [this](ForwardEmitContext& context)
            { EmitForwardCommands(context); }, false);
    }
    {
        GE_CPU_PROFILE_SCOPE("Particles.Prepare");
        if (!m_Impl->Prepare(world, worldId))
            return;
    }
    {
        GE_CPU_PROFILE_SCOPE("Particles.Build");
        m_Impl->m_Build.Build(m_Impl->m_Frame, world.GetJobSystem());
    }
    GE_CPU_PROFILE_SCOPE("Particles.Publish");
    m_Impl->Publish(worldId);
}
} // namespace GameEngine::Particles
