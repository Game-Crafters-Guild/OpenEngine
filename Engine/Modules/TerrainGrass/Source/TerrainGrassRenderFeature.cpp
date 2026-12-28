#include "TerrainGrass/TerrainGrassRenderFeature.h"

#include "GrassBladeInstanceGPU.h"
#include "GrassBladeWindGPU.h"
#include "GrassSurfaceParams.h"
#include "GrassWindParamsGPU.h"
#include "TerrainGrassRootsReadback.h"
#include "TerrainGrass/GrassBladeRows.h"
#include "TerrainGrass/GrassComputePrograms.h"
#include "TerrainGrass/GrassDrawMode.h"
#include "TerrainGrass/GrassMaterialKeywords.h"
#include "TerrainGrass/GrassPlacementElisionInputs.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "CBTTerrain/CBTLayout.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/DrawBindings.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/Pipeline/ViewMotionVectors.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/ViewTemporalHistory.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/Utils/BufferHelpers.h"
#include "Terrain/TerrainTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/ShaderProgramAsset.h"
#include "FileSystem/SharedFileRead.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Core/ApplicationPaths.h"
#include "Logger/Logger.h"
#include "Mathematics/WorldPosition.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <type_traits>
#include <vector>

namespace GameEngine::TerrainGrass
{

namespace
{
// One registered material per grass draw mode, all composing the same surface shader.
// alphaMode drives the pipeline class (Blend: blending, no depth write; every other mode is
// Opaque: depth write + test), and the user keyword selects the surface's alpha path
// (GE_USER_GRASS_DITHER / GE_USER_GRASS_A2C / GE_USER_GRASS_OPAQUE).
//
// GRASS_OPAQUE is a NEGATIVE keyword: it names the path that compiles the card cutout OUT. It has
// to be its own variant rather than the keyword-free default, because a discard is a static
// property of a fragment module — the hardware defers the depth test for any module that carries
// an OpKill, whether or not the kill can be reached. The Blend mode keeps the keyword-free default
// for the same reason inverted: it needs the cutout, so it must keep the instruction.
static const GUID kTerrainGrassMaterialGuid = GUID::Derive(GUID{}, "terrain_grass/default_material");
static const GUID kTerrainGrassOpaqueMaterialGuid = GUID::Derive(GUID{}, "terrain_grass/opaque_material");
static const GUID kTerrainGrassDitherMaterialGuid = GUID::Derive(GUID{}, "terrain_grass/dither_material");
static const GUID kTerrainGrassA2CMaterialGuid = GUID::Derive(GUID{}, "terrain_grass/a2c_material");

struct BladeVertex
{
    float Side = 0.0f;
    float T = 0.0f;
};

std::array<uint32, kGrassLodCount> BladeLodSegments(uint32 bladeSegments)
{
    // The far blade keeps the same wind and silhouette with at most two segments.
    return {bladeSegments, std::min(bladeSegments, 2u)};
}

// The blade draws' layout as VertexAttributeFlags: none of the mesh streams. The blade vertex (BladeVertex)
// rides the colour pipeline's own vertex input, which the prepass heads copy, and the instances are fetched
// from set 2.
constexpr Rendering::VertexAttributeFlags kBladeColourVertexFlags = Rendering::VertexAttributeFlags::None;

Rendering::BufferHandle CreateUniformBuffer(Rendering::IDevice& device, uint64 size, const char* name)
{
    Rendering::BufferDesc desc{};
    desc.size = size;
    // Host-visible coherent + persistently mapped so a per-frame update writes via
    // a direct memcpy. A DeviceLocal UBO is filled by UpdateBuffer through a staging
    // copy submitted to the async transfer queue, which is NOT ordered against the
    // graphics-queue placement compute that reads this UBO in the same frame (the
    // graphics submit waits on no transfer timeline). On a freshly written slot
    // the compute could then read stale/zero uDensity, zeroing the density gate so
    // the placement compute places no blades. Coherent host memory + the queue-submit
    // host-write ordering guarantee make the write visible with no cross-queue
    // race. Mirrors the terrain params SSBO the same compute reads.
    desc.usage = static_cast<uint32>(Rendering::BufferUsage::Uniform);
    desc.memoryUsage = Rendering::BufferMemoryUsage::Upload;
    // FrameSlotted: every caller creates one element of a frame-slot ring.
    desc.flags = Rendering::BufferCreateFlags::PersistentlyMapped |
                 Rendering::BufferCreateFlags::FrameSlotted;
    desc.debugName = name;
    return device.CreateBuffer(desc);
}

// The compat profile's named maps and their shared sampler, mirroring terrain_grass_place.comp's
// compat declarations: the unified height, normal, splat and grass control maps.
struct GrassCompatMapBinding
{
    uint32 Binding;
    const char* Name;
};
constexpr std::array<GrassCompatMapBinding, 4> kGrassCompatMaps = {{
    {13u, "gGrassHeightmap"}, {14u, "gGrassNormalmap"}, {15u, "gGrassSplatmap"}, {18u, "gGrassControlmap"}}};
constexpr uint32 kGrassCompatMapSamplerBinding = 19u;
// The wide arm's surface params, page-table words, material table, height cache and plane caches.
constexpr uint32 kGrassSurfaceParamsBinding = 4u;
constexpr uint32 kGrassPageTableBinding = 5u;
constexpr uint32 kGrassMaterialTableBinding = 20u;
constexpr uint32 kGrassPageCacheBinding = 21u;
constexpr uint32 kGrassSurfacePlaneBinding0 = 22u;
constexpr std::array<const char*, 4> kGrassSurfacePlaneNames = {"cbt_SurfaceSplat", "cbt_SurfaceNormal",
                                                                "cbt_SurfaceGrass", "cbt_SurfaceColor"};

// `namedMaps` is the compat profile: it has no binding arrays, so the maps the placement
// shader samples are named bindings in this set instead of bindless indices, and it has no pages.
Rendering::DescriptorSetLayoutDesc MakeGrassPlaceDescriptorSetLayout(bool namedMaps)
{
    Rendering::DescriptorSetLayoutDesc layout;
    layout.debugName = "TerrainGrassPlace_DSLayout";
    // The readonly flags mirror the access classes terrain_grass_place.comp declares: a
    // backend that bakes access into the layout (WebGPU) rejects the pipeline when a
    // `readonly buffer` module meets a read_write layout entry.
    layout.bindings = {
        {0, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainParamsBuffer",
         Rendering::kDescriptorBindingReadOnlyStorage},
        // Read-write: the plan kernel writes the cell ranges the emit kernel then reads, and both
        // pipelines share this one layout.
        {1, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute,
         "TerrainGrassCellPlanBuffer"},
        {2, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainGrassInstances"},
        {3, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainGrassIndirectArgs"},
        {6, Rendering::DescriptorType::UniformBuffer, 1, Rendering::kShaderStageCompute, "GrassPlaceParamsBuffer"},
    };
    if (!namedMaps)
    {
        layout.bindings.push_back({kGrassSurfaceParamsBinding, Rendering::DescriptorType::UniformBuffer, 1,
                                   Rendering::kShaderStageCompute, "GrassSurfaceParamsBuffer"});
        layout.bindings.push_back({kGrassPageTableBinding, Rendering::DescriptorType::StorageBuffer, 1,
                                   Rendering::kShaderStageCompute, "GrassPageTableBuffer",
                                   Rendering::kDescriptorBindingReadOnlyStorage});
        layout.bindings.push_back({kGrassMaterialTableBinding, Rendering::DescriptorType::StorageBuffer, 1,
                                   Rendering::kShaderStageCompute, "TerrainMaterialTableBuffer",
                                   Rendering::kDescriptorBindingReadOnlyStorage});
        layout.bindings.push_back({kGrassPageCacheBinding, Rendering::DescriptorType::CombinedImageSampler, 1,
                                   Rendering::kShaderStageCompute, "gPageCache"});
        for (uint32 plane = 0; plane < kGrassSurfacePlaneNames.size(); ++plane)
            layout.bindings.push_back({kGrassSurfacePlaneBinding0 + plane,
                                       Rendering::DescriptorType::CombinedImageSampler, 1,
                                       Rendering::kShaderStageCompute, kGrassSurfacePlaneNames[plane]});
        return layout;
    }
    // One sampler serves every map, because every tap is a clamped explicit-LOD lookup.
    for (const GrassCompatMapBinding& map : kGrassCompatMaps)
    {
        Rendering::DescriptorBinding b{};
        b.binding = map.Binding;
        b.type = Rendering::DescriptorType::Texture;
        b.count = 1;
        b.shaderStages = Rendering::kShaderStageCompute;
        b.debugName = map.Name;
        // Every map is tapped through the filtering sampler below (clamped
        // explicit-LOD lookups): a compute-stage image with no filterable
        // declaration defaults to unfilterable on WebGPU, which then rejects
        // the sampler pairing at pipeline creation.
        b.imageFilterableFloat = true;
        layout.bindings.push_back(b);
    }
    layout.bindings.push_back({kGrassCompatMapSamplerBinding, Rendering::DescriptorType::Sampler, 1,
                               Rendering::kShaderStageCompute, "gGrassMapSampler"});
    return layout;
}

// The set terrain_grass_wind.comp reads. The read-only flags mirror the shader's access classes, which
// WebGPU bakes into the layout.
Rendering::DescriptorSetLayoutDesc MakeGrassWindDescriptorSetLayout()
{
    Rendering::DescriptorSetLayoutDesc layout;
    layout.debugName = "TerrainGrassWind_DSLayout";
    layout.bindings = {
        {0, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainParamsBuffer",
         Rendering::kDescriptorBindingReadOnlyStorage},
        {1, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainGrassInstances",
         Rendering::kDescriptorBindingReadOnlyStorage},
        {2, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainGrassIndirectArgs",
         Rendering::kDescriptorBindingReadOnlyStorage},
        {3, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "TerrainGrassBladeWind"},
        {4, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "GrassWindVolumes",
         Rendering::kDescriptorBindingReadOnlyStorage},
        {5, Rendering::DescriptorType::UniformBuffer, 1, Rendering::kShaderStageCompute, "GrassWindParamsBuffer"},
        {6, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "GrassPreviousWindVolumes",
         Rendering::kDescriptorBindingReadOnlyStorage},
        {7, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "PreviousTerrainParamsBuffer",
         Rendering::kDescriptorBindingReadOnlyStorage},
    };
    return layout;
}

Rendering::ResourceBarrier MakeGrassPlaceReadyBarrier()
{
    return Rendering::ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64>(Rendering::PipelineStageMask::Transfer)
            | static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::PipelineStageMask::DrawIndirect)
            | static_cast<uint64>(Rendering::PipelineStageMask::GraphicsVertex),
        static_cast<uint64>(Rendering::ResourceAccessMask::TransferWrite)
            | static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite),
        static_cast<uint64>(Rendering::ResourceAccessMask::IndirectCommandRead)
            | static_cast<uint64>(Rendering::ResourceAccessMask::ShaderRead));
}

void BindIblResources(Engine::Renderer::RenderServices& rs,
                      Rendering::IDevice* device,
                      std::vector<Engine::Renderer::DrawBindings::BufferEntry>& buffers,
                      std::vector<Engine::Renderer::DrawBindings::TextureEntry>& textures)
{
    if (!device)
        return;

    auto& ibl = rs.EnsureFeature<Engine::Renderer::ImageBasedLightingFeature>();
    if (!ibl.IsInitialized())
        ibl.Initialize(device);
    if (!ibl.IsInitialized())
        return;

    if (auto* sky = rs.GetFeature<Engine::Renderer::SkyRenderFeature>();
        sky && sky->HasActiveSettings())
    {
        ibl.SetIblIntensity(sky->GetSettings().iblIntensity);
    }
    if (auto* iblSource = ibl.GetEnvironmentSource(); !iblSource || iblSource->InputDigest() == 0)
        ibl.SetIblIntensity(0.0f);
    const auto envBuffer = ibl.UploadEnvData(device);

    const auto cubeSampler = ibl.GetCubeSampler();
    const auto lutSampler = ibl.GetLutSampler();
    if (cubeSampler.IsValid())
    {
        if (const auto irradiance = ibl.GetIrradianceCube(); irradiance.IsValid())
        {
            Engine::Renderer::DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("ge_irradianceCube");
            tex.Texture = irradiance;
            tex.Sampler = cubeSampler;
            textures.push_back(tex);
        }
        if (const auto prefilter = ibl.GetPrefilterCube(); prefilter.IsValid())
        {
            Engine::Renderer::DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("ge_prefilterCube");
            tex.Texture = prefilter;
            tex.Sampler = cubeSampler;
            textures.push_back(tex);
        }
    }
    if (lutSampler.IsValid())
    {
        if (const auto brdfLut = ibl.GetBrdfLut(); brdfLut.IsValid())
        {
            Engine::Renderer::DrawBindings::TextureEntry tex{};
            tex.Name = HashStringId("ge_brdfLUT");
            tex.Texture = brdfLut;
            tex.Sampler = lutSampler;
            textures.push_back(tex);
        }
    }

    if (envBuffer.IsValid())
        buffers.push_back({HashStringId("Env"), envBuffer, 0u, 0u});
}
} // namespace

class TerrainGrassForwardContributor final
{
public:
    TerrainGrassForwardContributor(TerrainGrassRenderFeature& feature,
                                   TerrainECS::TerrainRenderFeature& terrainFeature,
                                   Engine::Renderer::RenderServices& renderServices)
        : m_Feature(feature)
        , m_TerrainFeature(terrainFeature)
        , m_RenderServices(renderServices)
    {
    }

    bool EnsureMaterial(GrassDrawMode mode)
    {
        auto*& material = m_Materials[static_cast<uint32>(mode)];
        if (material)
            return true;

        struct ModeDesc
        {
            const GUID* Guid;
            const char* Name;
            const char* Keyword; // nullptr = none
            MaterialAlphaMode AlphaMode;
        };
        // Indexed by GrassDrawMode — order must match the enum.
        static const ModeDesc kModes[kGrassDrawModeCount] = {
            {&kTerrainGrassMaterialGuid, "Terrain/Grass", nullptr, MaterialAlphaMode::Blend},
            {&kTerrainGrassOpaqueMaterialGuid, "Terrain/GrassOpaque", "GRASS_OPAQUE",
             MaterialAlphaMode::Opaque},
            {&kTerrainGrassDitherMaterialGuid, "Terrain/GrassDither", "GRASS_DITHER",
             MaterialAlphaMode::Opaque},
            {&kTerrainGrassA2CMaterialGuid, "Terrain/GrassA2C", "GRASS_A2C",
             MaterialAlphaMode::Opaque},
        };
        const ModeDesc& md = kModes[static_cast<uint32>(mode)];

        auto& registry = m_RenderServices.Materials().Registry();
        material = registry.Find(*md.Guid);
        if (material)
            return true;

        MaterialDocument doc{};
        doc.materialName = md.Name;
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "TerrainGrass/terrain_grass_surface.glsl";
        doc.vertexModifier = "TerrainGrass/terrain_grass_vertex_modifier.glsl";
        doc.alphaMode = md.AlphaMode;
        doc.doubleSided = true;
        doc.properties["roughness"] = 0.9f;
        if (md.Keyword)
            doc.keywords = {md.Keyword};

        // Registered like every scene material: the base program resolves and its pipeline builds
        // on a worker, so a cold first draw costs no main-thread frame. The view draws no grass
        // until that pipeline publishes (EmitForwardCommands finds no base pipeline before then).
        material = m_RenderServices.Materials().RegisterMaterialFromDocument(
            *md.Guid, doc, kGrassMaterialKeywords,
            Engine::Renderer::MaterialSystem::BaseCompileMode::Async);

        if (!material)
        {
            Logger::Log::Error("TerrainGrass: failed to register material '{}'", md.Name);
            return false;
        }

        Logger::Log::Info("TerrainGrass: material '{}' registered; its pipeline builds on a worker", md.Name);
        return true;
    }

    // The pinned pipeline of one of a mode's two heads: its camera-prepass head or its motion head. The
    // blade's vertex modifier fetches the instance it places from set 2, so a head is vertex-modified: the
    // material's published depth or motion variant (its fragment stage as the head asks) re-interned with the
    // colour pipeline's own vertex input, as the colour pipeline is re-interned from the material's, and
    // alpha-to-coverage on where the colour pipeline has it (the prepass head only). It draws with the colour
    // draw's layout and binds the sets its pipeline declares. Invalid until the device has built that pipeline
    // for the head's pass (the variant compile and the build are requested on the first miss; a build that
    // failed is not retried).
    struct HeadPipeline
    {
        Rendering::GraphicsPipelineId Pipeline{};
        const Rendering::ShaderMeta* Meta = nullptr;
        // The sets the pipeline declares (set 2 included: the vertex modifier reads the blade instances there).
        uint32 SetCount = 0;
        Rendering::MaterialKeyword Keywords = Rendering::MaterialKeyword::None;
        Rendering::VertexAttributeFlags VertexFlags = Rendering::VertexAttributeFlags::None;
    };

    // `pass` is the camera prepass or the deforming-motion pass, whose head is the motion variant of the same
    // vertex stage (its fragment evaluates the surface only where the surface discards: GRASS_DITHER).
    HeadPipeline ResolveHeadPipeline(GrassDrawMode mode, Engine::Renderer::Material& material, GrassPrepassHead head,
                                     Rendering::GraphicsPipelineId colourPipeline, Rendering::IDevice& device,
                                     Rendering::ViewId viewId, Engine::Renderer::DepthPassType pass,
                                     const Rendering::PipelineFormatKey& passFormats)
    {
        using namespace Engine::Renderer;
        // Discard and AlphaToCoverage compose the depth variant's fragment stage: it evaluates the surface,
        // which discards (GRASS_DITHER) or writes the alpha the hardware turns into coverage (GRASS_A2C).
        const Rendering::MaterialKeyword keywords =
            ChooseDepthHeadPipeline(ForwardProducerPrepassKeywords(m_RenderServices.GetWorldPassKeywords(viewId)),
                                    pass, /*alphaTest=*/head != GrassPrepassHead::DepthOnly,
                                    /*vertexModified=*/true, /*sharedDepthOffered=*/false,
                                    /*writesReliefDepth=*/false, /*shadesAlongRay=*/false)
                .Keywords;
        const Rendering::VertexAttributeFlags vertexFlags = kBladeColourVertexFlags;
        PipelineVariantCache& variants = m_RenderServices.Materials().Variants();
        const PipelineVariantCache::VariantServeUnit* variant = variants.FindOrRequestPrepassVariant(
            material, vertexFlags, Rendering::PrimitiveTopology::TriangleList, keywords,
            Rendering::FrontFace::CounterClockwise);
        if (!variant)
            return {};
        const bool motion = pass == DepthPassType::DeformationMotion;
        PinnedHead& pinned = (motion ? m_MotionHeadPipelines : m_PrepassHeadPipelines)[static_cast<uint32>(mode)];
        if (pinned.Source != variant->PipelineId || pinned.ColourPipeline != colourPipeline || !pinned.Pipeline.IsValid())
        {
            Rendering::GraphicsPipelineDesc gd;
            Rendering::GraphicsPipelineDesc colour;
            if (!device.CopyGraphicsPipeline(variant->PipelineId, gd) ||
                !device.CopyGraphicsPipeline(colourPipeline, colour))
                return {};
            gd.VertexBindings = std::move(colour.VertexBindings);
            gd.VertexAttributes = std::move(colour.VertexAttributes);
            gd.ColorBlend.alphaToCoverageEnable = !motion && head == GrassPrepassHead::AlphaToCoverage;
            pinned.Pipeline = device.InternGraphicsPipeline(std::move(gd));
            pinned.Source = variant->PipelineId;
            pinned.ColourPipeline = colourPipeline;
        }
        if (!variants.EnsureConcreteWarm(material, pinned.Pipeline, passFormats))
            return {};
        return {pinned.Pipeline, variant->VariantMeta.get(), static_cast<uint32>(variant->SetLayouts.size()),
                keywords, vertexFlags};
    }

    // The motion head of a mode: the colour draw's blades in the deforming-motion pass, which tests them
    // against the final view depth. None where that pass cannot write (the compatibility profile, a
    // multisampled view) and for Blend, whose blades write no depth.
    HeadPipeline ResolveMotionHeadPipeline(GrassDrawMode mode, Engine::Renderer::Material& material,
                                           GrassPrepassHead head, Rendering::GraphicsPipelineId colourPipeline,
                                           Rendering::IDevice& device, Rendering::ViewId viewId,
                                           const Rendering::PipelineFormatKey& worldFormats)
    {
        if (mode == GrassDrawMode::Blend || m_RenderServices.GetProfile().IsCompat() ||
            worldFormats.RasterizationSamples != 1u)
            return {};
        const auto motionFormats = Engine::Renderer::Pipeline::DeformationMotionFormatKey(worldFormats.DepthFormat);
        if (!motionFormats)
            return {};
        return ResolveHeadPipeline(mode, material, head, colourPipeline, device, viewId,
                                   Engine::Renderer::DepthPassType::DeformationMotion, *motionFormats);
    }

    // The colour draw `cmd` drawn through a head's pipeline: the same record, instance pool and bindings,
    // so the head places every blade where the colour draw does.
    static Engine::Renderer::DrawCommand WithHeadPipeline(const Engine::Renderer::DrawCommand& cmd,
                                                          const HeadPipeline& head)
    {
        Engine::Renderer::DrawCommand headCmd = cmd;
        headCmd.VertexFlags = head.VertexFlags;
        headCmd.InternedPipeline = head.Pipeline;
        headCmd.PipelineMeta = head.Meta;
        headCmd.PipelineSetCount = head.SetCount;
        headCmd.PassKeywords = head.Keywords;
        return headCmd;
    }

    bool DrawsPrepassHeads(Rendering::ViewId viewId) const
    {
        const ViewScratch* scratch = m_Scratch.Find(viewId);
        return scratch != nullptr && scratch->DrawsPrepassHeads;
    }

    Rendering::GraphicsPipelineId ResolveColorPipeline(GrassDrawMode mode,
                                                       Engine::Renderer::Material& material,
                                                       Rendering::IDevice& device)
    {
        auto& pipelineId = m_PipelineIds[static_cast<uint32>(mode)];
        auto& pipelineVersion = m_PipelineMaterialVersions[static_cast<uint32>(mode)];
        if (!pipelineId.IsValid() || pipelineVersion != material.GetVersion())
        {
            Rendering::GraphicsPipelineDesc gd;
            if (!device.CopyGraphicsPipeline(material.GetGraphicsPipelineId(), gd))
                return {};

            gd.VertexBindings = {{0, sizeof(BladeVertex), 0}};
            gd.VertexAttributes = {{0, 0, Rendering::Format::R32G32_FLOAT, 0}};
            // Alpha-to-coverage is pipeline state, not a material-document input, so
            // it rides the re-interned copy the same way the vertex layout does.
            if (mode == GrassDrawMode::DitherA2C)
                gd.ColorBlend.alphaToCoverageEnable = true;
            pipelineId = device.InternGraphicsPipeline(std::move(gd));
            pipelineVersion = material.GetVersion();
        }
        return pipelineId;
    }

    void RequestBladePipelines(const Rendering::PipelineFormatKey& worldColorFormats)
    {
        auto* device = m_RenderServices.GetDevice();
        if (!device || worldColorFormats.ColorCount == 0u)
            return;
        const uint32 paramsSlot = m_TerrainFeature.GetLastTerrainParamsSlot();
        if (m_TerrainFeature.GetTerrainParamsCount(paramsSlot) == 0 ||
            m_TerrainFeature.GetTerrainGrassActiveCount(paramsSlot) == 0)
            return;
        const auto summary = m_TerrainFeature.GetTerrainGrassPlacementSummary(paramsSlot);
        const GrassDrawMode mode = ResolveGrassDrawMode(summary.AllBlendMode, summary.AnyAlphaNeeded,
                                                        worldColorFormats.RasterizationSamples);
        if (!EnsureMaterial(mode))
            return;
        Engine::Renderer::Material* material = m_Materials[static_cast<uint32>(mode)];
        if (!material)
            return;
        const Rendering::GraphicsPipelineId pipelineId = ResolveColorPipeline(mode, *material, *device);
        if (!pipelineId.IsValid())
            return;
        (void)m_RenderServices.Materials().Variants().EnsureConcreteWarm(*material, pipelineId, worldColorFormats);
    }

    void EmitForwardCommands(Engine::Renderer::ForwardEmitContext& ctx)
    {
        // Cleared before any early return, so a frame that emits nothing never leaves the node declaring
        // the prepass's reads of last frame's draws.
        m_Scratch.GetOrInsert(ctx.ViewId).DrawsPrepassHeads = false;

        // GE_TERRAIN_GRASS_DEBUG: trace the DRAW side, which fails INDEPENDENTLY of the placement compute.
        // The node imports the indirect args / instances / count buffers, and an imported resource
        // is marked external and seeded "needed" by the cull (RGGraph::MarkImported, and the
        // reachability seed in Compile), so the placement pass is never culled for want of a draw
        // consumer: a missing draw still leaves a TerrainGrass.Place line. Silence on THIS trace
        // with the placement still tracing means blades were placed and not drawn. Each site logs once.
        static const bool kDbg = std::getenv("GE_TERRAIN_GRASS_DEBUG") != nullptr;
        auto once = [](bool& flag) { if (flag) return false; flag = true; return true; };

        if (!m_Feature.IsInitialized())
            return;

        auto* device = ctx.Device;
        if (!device)
            return;

        // Renderer-agnostic params slot (extraction-owned; see TerrainGrassRenderNode).
        const uint32 paramsSlot = m_TerrainFeature.GetLastTerrainParamsSlot();
        const uint32 terrainParamsCount = m_TerrainFeature.GetTerrainParamsCount(paramsSlot);
        if (terrainParamsCount == 0 || m_TerrainFeature.GetTerrainGrassActiveCount(paramsSlot) == 0)
        {
            static bool logged = false;
            if (kDbg && once(logged))
                Logger::Log::Info("TerrainGrass.Forward stop=counts slot={} params={} active={}",
                                  paramsSlot, terrainParamsCount,
                                  m_TerrainFeature.GetTerrainGrassActiveCount(paramsSlot));
            return;
        }

        // Both prewarm and live emit read the sample count from WorldColorFormatKey so the first
        // live frame after a paused MSAA view selects the same DitherA2C mode that prewarm warmed.
        const Rendering::PipelineFormatKey worldFormats =
            m_RenderServices.Views().GetViewWorldColorFormatKey(ctx.ViewId);
        const auto summary = m_TerrainFeature.GetTerrainGrassPlacementSummary(paramsSlot);
        const GrassDrawMode mode = ResolveGrassDrawMode(summary.AllBlendMode, summary.AnyAlphaNeeded,
                                                        worldFormats.RasterizationSamples);
        if (!EnsureMaterial(mode))
        {
            static bool logged = false;
            if (kDbg && once(logged)) Logger::Log::Info("TerrainGrass.Forward stop=material");
            return;
        }
        Engine::Renderer::Material* material = m_Materials[static_cast<uint32>(mode)];

        const bool compatProfile = m_RenderServices.GetProfile().IsCompat();
        const auto paramsSSBO = m_TerrainFeature.GetTerrainParamsSSBO(paramsSlot);
        // The material table, from the SAME published slot: a params entry names its materials by
        // absolute table index, so a slot mismatch would resolve a real but wrong material. Only the
        // compat surface reads it; the full profile's blade carries its ground colour from placement.
        const auto materialsSSBO = m_TerrainFeature.GetTerrainMaterialTableSSBO(paramsSlot);
        const uint32 terrainMaterialCount = m_TerrainFeature.GetTerrainMaterialCount(paramsSlot);
        if (!paramsSSBO.IsValid() || (compatProfile && (!materialsSSBO.IsValid() || terrainMaterialCount == 0)) ||
            !m_Feature.GetBladeVB().IsValid() || !m_Feature.GetBladeIB().IsValid())
            return;

        const Rendering::GraphicsPipelineId pipelineId = ResolveColorPipeline(mode, *material, *device);
        if (!pipelineId.IsValid())
            return;
        // The re-interned pipeline builds on a worker for the formats the view's world pass draws
        // with, as the prepass head's does, and grass draws once the device holds it: a cold first
        // draw never builds it on the recording thread. A view that has declared no world pass yet
        // has no formats to request it for; its draw resolves the pipeline when it records.
        if (worldFormats.ColorCount != 0 &&
            !m_RenderServices.Materials().Variants().EnsureConcreteWarm(*material, pipelineId, worldFormats))
            return;

        auto& scratch = m_Scratch.GetOrInsert(ctx.ViewId);
        scratch.Shared.clear();
        scratch.Textures.clear();
        scratch.Shared.push_back({HashStringId("TerrainParamsBuffer"), paramsSSBO,
            0u, static_cast<uint64>(terrainParamsCount) * sizeof(Terrain::TerrainGPUParams)});
        // The terrain material table the compat surface resolves the blade's base colour through —
        // the same buffer the terrain surface reads, which is what keeps a blade and its ground one
        // decision. The full profile resolves that colour in the placement compute, and no stage of
        // its draw declares the table.
        //
        // Every set-2 buffer is keyed by the name reflection reports: the instance name, else the block name
        // (this table, TerrainParamsBuffer, the instances and the wind records have no instance name). A wrong
        // key leaves the binding unresolved, and MaterialBinder drops the draw: the grass is not drawn.
        if (compatProfile)
            scratch.Shared.push_back({HashStringId("TerrainMaterialTableBuffer"), materialsSSBO,
                0u, static_cast<uint64>(terrainMaterialCount) * sizeof(Terrain::TerrainMaterialRecord)});
        // The nine maps the grass surface and vertex modifier declare by name under the compat
        // profile (set 2, b20-27 and b29). That profile has no binding array, so nothing else fills them —
        // a declared-but-unbound texture draws black with no error at all, which is exactly how
        // the terrain surface failed before its own bindings landed.
        //
        // The drawn terrain, the one the CBT draws.
        if (compatProfile)
        {
            auto* terrainFeature = &m_TerrainFeature;
            const auto drawnTerrain = terrainFeature->GetDrawnTerrain();
            if (drawnTerrain)
            {
                const auto primary = drawnTerrain->Handle;
                const auto compat = terrainFeature->GetCompatLayerTextures();
                const auto sampler = terrainFeature->GetLayerSampler();
                const auto bindTex = [&](const char* name, Rendering::TextureHandle tex) {
                    Engine::Renderer::DrawBindings::TextureEntry e{};
                    e.Name = HashStringId(name);
                    e.Texture = tex;
                    e.Sampler = sampler;
                    scratch.Textures.push_back(e);
                };
                bindTex("gGrassLayer0Albedo", compat.Albedo[0]);
                bindTex("gGrassLayer1Albedo", compat.Albedo[1]);
                bindTex("gGrassSplatmap", terrainFeature->GetSplatmapTexture(primary));
                bindTex("gGrassBladeAlbedo", compat.GrassAlbedo);
                bindTex("gGrassBladeAlpha", compat.GrassAlpha);
                bindTex("gGrassBladeNormal", compat.GrassNormal);
                bindTex("gGrassVtxHeightmap", terrainFeature->GetHeightmapTexture(primary));
                bindTex("gGrassVtxNormalmap", terrainFeature->GetNormalmapTexture(primary));
                // The unified colour map the blade's ground colour mixes toward; the params row's
                // kTerrainFlagHasColorMap says whether the surface reads it.
                bindTex("gGrassColormap", terrainFeature->GetFieldTexture(TerrainECS::TerrainField::Color, primary,
                                                                          TerrainECS::TerrainFieldMap::Unified));
                {
                    // Shared sampler at its own binding (28), read by both stages.
                    Engine::Renderer::DrawBindings::TextureEntry e{};
                    e.Name = HashStringId("gGrassMapSampler");
                    e.Sampler = sampler;
                    scratch.Textures.push_back(e);
                }
            }
        }

        // The budget fit's range scale, so the vertex stage's far-LOD band ends where placement
        // actually stopped spawning. Keyed by the block's INSTANCE name, unlike the three nameless
        // blocks.
        const auto drawParams = m_Feature.GetDrawParamsUBO(ctx.ViewId, ctx.FrameIndex);
        if (!drawParams.IsValid())
        {
            static bool logged = false;
            if (kDbg && once(logged))
                Logger::Log::Info("TerrainGrass.Forward stop=drawparams view={} frame={}",
                                  static_cast<uint32>(ctx.ViewId), ctx.FrameIndex);
            return;
        }
        scratch.Shared.push_back({HashStringId("GrassDraw"), drawParams,
            0u, sizeof(TerrainGrassRenderFeature::GrassDrawParamsGPU)});

        const auto instances = m_Feature.GetInstanceBuffer(ctx.ViewId, ctx.FrameIndex);
        const auto bladeWind = m_Feature.GetBladeWindBuffer(ctx.ViewId, ctx.FrameIndex);
        const uint32 instanceCapacity = m_Feature.GetInstanceCapacity(ctx.ViewId, ctx.FrameIndex);
        if (!instances.IsValid() || !bladeWind.IsValid() || instanceCapacity == 0)
        {
            static bool logged = false;
            if (kDbg && once(logged))
                Logger::Log::Info("TerrainGrass.Forward stop=placementbuffers view={} frame={} "
                                  "instances={} capacity={} (placement buffers not ensured for this "
                                  "view/frame -> draw not emitted -> placement pass culled)",
                                  static_cast<uint32>(ctx.ViewId), ctx.FrameIndex,
                                  instances.IsValid(), instanceCapacity);
            return;
        }
        BindIblResources(m_RenderServices, device, scratch.Shared, scratch.Textures);

        Rendering::MaterialKeyword passKeywords = Rendering::MaterialKeyword::None;
        if (auto kw = m_RenderServices.GetWorldPassKeywords(ctx.ViewId))
            passKeywords = *kw;

        const auto argsBuffer = m_Feature.GetIndirectArgsBuffer(ctx.ViewId, ctx.FrameIndex);
        const auto countBuffer = m_Feature.GetIndirectCountBuffer(ctx.ViewId, ctx.FrameIndex);
        if (!argsBuffer.IsValid() || !countBuffer.IsValid())
            return;

        // The prepass head this mode's draws carry (GrassPrepassHead), with its pipeline once the device has
        // built it. Without one the colour draws write their own depth (Blend: none, ever).
        const GrassPrepassHead headKind = ResolveGrassPrepassHead(mode, m_Feature.GetOpaqueDepthPass());
        const HeadPipeline head =
            headKind == GrassPrepassHead::None
                ? HeadPipeline{}
                : ResolveHeadPipeline(mode, *material, headKind, pipelineId, *device, ctx.ViewId,
                                      Engine::Renderer::DepthPassType::Prepass,
                                      m_RenderServices.Views().GetViewPrepassFormatKey(ctx.ViewId));
        const bool drawsHeads = head.Pipeline.IsValid();
        const HeadPipeline motionHead =
            ResolveMotionHeadPipeline(mode, *material, headKind, pipelineId, *device, ctx.ViewId, worldFormats);
        // The blades receive neither GTAO nor the screen-space contact shadows (the colour draw is the
        // base pipeline), so their heads do not occlude those passes either: they join the view depth
        // after DepthResolve took the occluders' copy those passes read.
        const Engine::Renderer::ForwardDrawDepth forwardDepth =
            drawsHeads                      ? Engine::Renderer::ForwardDrawDepth::PrepassNonOccluding
            : mode == GrassDrawMode::Blend ? Engine::Renderer::ForwardDrawDepth::None
                                            : Engine::Renderer::ForwardDrawDepth::ColourPass;

        // One draw per LOD over the same whole instance pool. The record's firstInstance selects
        // the LOD's range: 0 for LOD 0, capacity minus its count for LOD 1, both written by the
        // plan step before placement runs. That needs the drawIndirectFirstInstance device
        // feature, which VulkanDevice enables; Metal folds the base instance into instance_id.
        // On the first frame a view exists the plan is still unresolved (an empty plan): the pool
        // capacity is zero, so both draws are declined below and the plan is resolved by the
        // graph declaration for the next frame.
        const GrassPlacementPlan plan = m_Feature.GetPlan(ctx.ViewId, ctx.FrameIndex);

        // Band order per mode. Blend writes no depth and composites in emission
        // order, so the far band draws FIRST — it can then never composite over
        // near blades (the band-inversion artifact this ordering exists to kill).
        // Every depth-writing mode (Opaque and the two dither modes) draws
        // near-first instead, so early-Z rejects the far band behind already-drawn
        // near blades.
        static constexpr uint32 kLodOrderFarFirst[kGrassLodCount] = {1u, 0u};
        static constexpr uint32 kLodOrderNearFirst[kGrassLodCount] = {0u, 1u};
        const uint32* lodOrder =
            mode == GrassDrawMode::Blend ? kLodOrderFarFirst : kLodOrderNearFirst;

        for (uint32 drawIndex = 0; drawIndex < kGrassLodCount; ++drawIndex)
        {
            const uint32 lod = lodOrder[drawIndex];
            if (plan.Capacity == 0)
                continue;

            // DrawBindings holds SPANS, not owned vectors, and the emitted command is consumed
            // when the world pass records — long after this function returns. The entries must
            // therefore live in per-view member storage; a local vector here is a use-after-free
            // the binder reads at record time (all four set=2 names vanish together and the draw
            // is skipped, intermittently, depending on heap reuse).
            auto& buffers = scratch.LodBuffers[lod];
            buffers = scratch.Shared;
            // Both LODs bind the whole pool: the indirect record's first instance selects the
            // range (0 for LOD 0, capacity minus its count for LOD 1), so the slice is the GPU's
            // to decide once placement has run.
            buffers.push_back({HashStringId("TerrainGrassInstances"), instances, 0u,
                static_cast<uint64>(plan.Capacity) * sizeof(GrassBladeInstanceGPU)});
            buffers.push_back({HashStringId("TerrainGrassBladeWind"), bladeWind, 0u,
                static_cast<uint64>(plan.Capacity) * sizeof(GrassBladeWindGPU)});

            Engine::Renderer::DrawBindings drawBindings{};
            drawBindings.Buffers = buffers;
            drawBindings.Textures = scratch.Textures;

            const auto& lodMesh = m_Feature.GetBladeLod(lod);
            Engine::Renderer::DrawCommand cmd{};
            cmd.Producer = m_DrawProducer;
            cmd.InternedPipeline = pipelineId;
            cmd.Material = material;
            cmd.VertexFlags = kBladeColourVertexFlags;
            cmd.PassKeywords = passKeywords;
            cmd.Geometry.AltGeom = {
                m_Feature.GetBladeVB(),
                m_Feature.GetBladeIB(),
                Rendering::IndexType::Uint32
            };
            cmd.IndexCount = lodMesh.IndexCount;
            cmd.InstanceCount = 0;
            cmd.FirstIndex = lodMesh.FirstIndex;
            cmd.FirstInstance = 0;
            cmd.VertexOffset = lodMesh.VertexOffset;
            cmd.UseIndirect = true;
            cmd.IndirectCommandBuffer = argsBuffer;
            cmd.IndirectCountBuffer = countBuffer;
            cmd.IndirectMaxDrawCount = 1;
            cmd.IndirectStride = sizeof(GrassIndirectDrawGPU);
            cmd.IndirectCommandOffset = static_cast<size_t>(lod) * sizeof(GrassIndirectDrawGPU);
            cmd.IndirectCountOffset = 0;
            cmd.Bindings = drawBindings;

            const Engine::Renderer::DrawCommand headCmd =
                drawsHeads ? WithHeadPipeline(cmd, head) : Engine::Renderer::DrawCommand{};
            m_RenderServices.EmitForwardCommand(ctx.ViewId, cmd, forwardDepth, drawsHeads ? &headCmd : nullptr);
            scratch.DrawsPrepassHeads |= drawsHeads;
            if (motionHead.Pipeline.IsValid())
                m_RenderServices.EmitDepthCommand(ctx.ViewId, Engine::Renderer::DepthPassType::DeformationMotion,
                                                  WithHeadPipeline(cmd, motionHead));
        }

        {
            static bool logged = false;
            if (kDbg && once(logged))
                Logger::Log::Info("TerrainGrass.Forward EMIT view={} frame={} capacity={}",
                                  static_cast<uint32>(ctx.ViewId), ctx.FrameIndex, plan.Capacity);
        }
    }

private:
    // Backing storage for the emitted draws' DrawBindings spans. Rebuilt every emit, read at
    // world-pass record — the same one-frame lifetime the terrain params scratch has.
    struct ViewScratch
    {
        std::vector<Engine::Renderer::DrawBindings::BufferEntry> Shared;
        std::vector<Engine::Renderer::DrawBindings::BufferEntry> LodBuffers[kGrassLodCount];
        std::vector<Engine::Renderer::DrawBindings::TextureEntry> Textures;
        // This frame's draws carry their prepass heads (DrawsPrepassHeads).
        bool DrawsPrepassHeads = false;
    };

    TerrainGrassRenderFeature& m_Feature;
    TerrainECS::TerrainRenderFeature& m_TerrainFeature;
    Engine::Renderer::RenderServices& m_RenderServices;
    const Rendering::DrawProducerId m_DrawProducer = Rendering::DrawProducerRegistry::Register("Grass");
    // One material + one interned pipeline per GrassDrawMode, resolved lazily the
    // first frame a view draws in that mode.
    Engine::Renderer::Material* m_Materials[kGrassDrawModeCount] = {};
    Rendering::GraphicsPipelineId m_PipelineIds[kGrassDrawModeCount] = {};
    uint32 m_PipelineMaterialVersions[kGrassDrawModeCount] = {};
    // Each mode's prepass head pipeline, with the depth variant and the colour pipeline it was derived from: a
    // republished variant or a re-interned colour pipeline has a new id, which re-derives the head.
    struct PinnedHead
    {
        Rendering::GraphicsPipelineId Source{};
        Rendering::GraphicsPipelineId ColourPipeline{};
        Rendering::GraphicsPipelineId Pipeline{};
    };
    PinnedHead m_PrepassHeadPipelines[kGrassDrawModeCount] = {};
    // Each mode's motion head pipeline, derived the same way from its motion variant.
    PinnedHead m_MotionHeadPipelines[kGrassDrawModeCount] = {};
    // An insert or a reallocation moves the entries (the nothrow moves below make a reallocation move, not
    // copy), and a moved vector keeps its heap block, so the emitted spans stay valid.
    static_assert(std::is_nothrow_move_constructible_v<ViewScratch> && std::is_nothrow_move_assignable_v<ViewScratch>);
    FlatMap<Rendering::ViewId, ViewScratch> m_Scratch;
};

TerrainGrassRootsReadback& TerrainGrassRenderFeature::RootsReadback()
{
    if (!m_RootsReadback)
        m_RootsReadback = std::make_unique<TerrainGrassRootsReadback>();
    return *m_RootsReadback;
}

bool TerrainGrassRenderFeature::DrawsPrepassHeads(Rendering::ViewId viewId) const
{
    return m_ForwardContributor && m_ForwardContributor->DrawsPrepassHeads(viewId);
}

TerrainGrassRenderFeature::TerrainGrassRenderFeature() = default;

TerrainGrassRenderFeature::~TerrainGrassRenderFeature()
{
    m_ForwardProducer.Reset();

    m_RegisteredOn = nullptr;
    DestroyGpuResources();
}

bool TerrainGrassRenderFeature::Initialize(Rendering::IDevice* device)
{
    if (m_Initialized)
        return true;
    if (!device)
        return false;

    m_Device = device;
    CreateBladeMesh(5u);

    // Written at creation, not merely allocated: a slot no placement has ensured yet reads as "no row
    // draws from pages" rather than as uninitialized upload memory.
    const GrassSurfaceParamsGPU noPagedTerrain{};
    for (uint32 i = 0; i < kMaxFrames; ++i)
    {
        m_SurfaceParamsUBO[i] = CreateUniformBuffer(*m_Device, sizeof(GrassSurfaceParamsGPU),
                                                    "TerrainGrass_SurfaceParams");
        if (m_SurfaceParamsUBO[i].IsValid())
            m_Device->UpdateBuffer(m_SurfaceParamsUBO[i], 0, sizeof(noPagedTerrain), &noPagedTerrain);
    }

    // A one-word table, bound at placement binding 5 while no terrain is paged so the descriptor is
    // always valid (PagedTerrainRow == kGrassNoPagedTerrain keeps the shader off it).
    {
        Rendering::BufferDesc desc{};
        desc.size = sizeof(uint32);
        desc.usage = static_cast<uint32>(Rendering::BufferUsage::Storage);
        desc.memoryUsage = Rendering::BufferMemoryUsage::Upload;
        desc.persistent = true;
        desc.debugName = "TerrainGrass_DefaultPageTable";
        m_DefaultPageTable = m_Device->CreateBuffer(desc);
        if (m_DefaultPageTable.IsValid())
        {
            const uint32 zero = 0;
            m_Device->UpdateBuffer(m_DefaultPageTable, 0, sizeof(zero), &zero);
        }
    }

    m_Initialized = m_BladeVB.IsValid() && m_BladeIB.IsValid();
    return m_Initialized;
}

void TerrainGrassRenderFeature::EnsureForwardContributor(
    Engine::Renderer::RenderServices& rs,
    TerrainECS::TerrainRenderFeature& terrainFeature)
{
    if (m_ForwardContributor)
        return;

    m_ForwardContributor = std::make_unique<TerrainGrassForwardContributor>(*this, terrainFeature, rs);
    m_RegisteredOn = &rs;

    m_ForwardProducer = rs.RegisterForwardEmit(
        [this, &terrainFeature](Engine::Renderer::ForwardEmitContext& ctx)
        {
            // Forward emission can precede graph declaration. Capture the buffers and draw
            // ranges of this frame, including the first frame after a mesh edit.
            const uint32 paramsSlot = terrainFeature.GetLastTerrainParamsSlot();
            if (m_Initialized && ctx.Device == m_Device && terrainFeature.GetTerrainGrassActiveCount(paramsSlot) != 0u)
                EnsureBladeMesh(terrainFeature, paramsSlot);
            m_ForwardContributor->EmitForwardCommands(ctx);
        });
}

void TerrainGrassRenderFeature::RequestBladePipelines(
    Engine::Renderer::RenderServices& rs,
    TerrainECS::TerrainRenderFeature& terrainFeature,
    const Rendering::PipelineFormatKey& worldColorFormats)
{
    EnsureForwardContributor(rs, terrainFeature);
    if (m_ForwardContributor)
        m_ForwardContributor->RequestBladePipelines(worldColorFormats);
}

Rendering::BufferHandle TerrainGrassRenderFeature::GetInstanceBuffer(Rendering::ViewId viewId,
                                                                     uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return {};
    return scratch->Frames[frameIndex].Instances;
}

Rendering::BufferHandle TerrainGrassRenderFeature::GetBladeWindBuffer(Rendering::ViewId viewId,
                                                                      uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return {};
    return scratch->Frames[frameIndex].BladeWind;
}

Rendering::BufferHandle TerrainGrassRenderFeature::GetDrawParamsUBO(Rendering::ViewId viewId,
                                                                   uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return {};
    return scratch->Frames[frameIndex].DrawParamsUBO;
}

Rendering::BufferHandle TerrainGrassRenderFeature::GetIndirectArgsBuffer(Rendering::ViewId viewId,
                                                                         uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return {};
    return scratch->Frames[frameIndex].IndirectArgs;
}

Rendering::BufferHandle TerrainGrassRenderFeature::GetIndirectCountBuffer(Rendering::ViewId viewId,
                                                                          uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return {};
    return scratch->Frames[frameIndex].IndirectCount;
}

uint32 TerrainGrassRenderFeature::GetInstanceCapacity(Rendering::ViewId viewId, uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return 0;
    return scratch->Frames[frameIndex].Capacity;
}

namespace
{
struct GrassShaderLocation
{
    // The directory holding the grass programs: the sources, or the cooked WGSL.
    std::filesystem::path Dir;
    // The engine shader tree the sources compile against (MakeGrassComputeCompileRequest); empty
    // for cooked WGSL.
    std::filesystem::path EngineShaders;
};

// The installed grass compute sources, in the packed file or on disk; nullopt when the placement kernel is not
// installed. With `cookedPrograms` the device takes cooked WGSL (Tools/Web/builtin_shader_cook.py) and only the
// program folder is needed.
std::optional<GrassShaderLocation> FindGrassShaderLocation(bool cookedPrograms)
{
    const std::filesystem::path programDir = ApplicationPaths::FindInstalledShaderFolder(
        "TerrainGrass", cookedPrograms ? "terrain_grass_place.comp.wgsl" : "terrain_grass_place.comp");
    if (programDir.empty())
        return std::nullopt;
    if (cookedPrograms)
        return GrassShaderLocation{programDir, {}};
    return GrassShaderLocation{programDir, programDir.parent_path()};
}

// Compiles `program` and interns its pipeline. Builds no backend pipeline.
bool InternGrassComputePipeline(Rendering::IDevice& device, const GrassShaderLocation& location,
                                const GrassComputeProgram& program,
                                const Rendering::DescriptorSetLayoutDesc& layout, bool compat,
                                Rendering::ComputePipelineId& outId)
{
    namespace fs = std::filesystem;
    const char* shaderFile = program.ShaderFile;
    const char* debugName = program.DebugName;
    Vector<uint8> computeProgram;
    if (device.PreferredShaderSource() == Rendering::ShaderSourceKind::Wgsl)
    {
        // No shader compiler at runtime: load this stage's ahead-of-time cooked WGSL (staged
        // beside the executable, named "<stage>.wgsl") instead of compiling from source.
        const fs::path cookedProgram = location.Dir / (std::string(shaderFile) + ".wgsl");
        ByteBuffer cookedBytes;
        if (!ReadFileBytesShared(cookedProgram, cookedBytes) || cookedBytes.Size() == 0)
        {
            Logger::Log::Error("TerrainGrass: cooked program not found ({}.wgsl)", shaderFile);
            return false;
        }
        computeProgram.assign(cookedBytes.begin(), cookedBytes.end());
    }
    else
    {
        Rendering::ShaderProgramCompileRequest req =
            MakeGrassComputeCompileRequest(location.EngineShaders, program, compat);
        // A packaged game's cooked cache is probed first (MaterialVariantCook cooks these programs
        // for a desktop export); a program it lacks compiles into the workspace cache.
        const ShaderCacheRoots& cacheRoots = ShaderProgramAsset::GetShaderCacheRoots();
        req.readOnlyCacheRoots = cacheRoots.ReadOnly;
        req.cacheRoot = cacheRoots.Writable.empty() ? fs::path(".Cache") / "Shaders" : cacheRoots.Writable;
        Rendering::ShaderProgramCompileResult result{};
        std::string compileError;
        if (!Rendering::ShaderCompileService::CompileProgramToCache(
                req, device.PreferredShaderSource(), result, &compileError))
        {
            Logger::Log::Error("TerrainGrass: {} compile failed: {}", shaderFile, compileError);
            return false;
        }
        auto itCs = result.stageBytes.find("cs");
        if (itCs == result.stageBytes.end())
        {
            Logger::Log::Error("TerrainGrass: {} produced no compute SPIR-V", shaderFile);
            return false;
        }
        computeProgram = std::move(itCs->second);
    }

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8>>(std::move(computeProgram));
    cd.DescriptorSetLayouts.push_back(device.InternDescriptorSetLayout(layout));
    // Compat has no second set: it has no binding arrays, so the maps this shader reads are
    // named bindings inside set 0 above (see grassMapTap).
    if (!compat)
    {
        const uint32 bindlessTextureCount =
            std::max<uint32>(1u, device.GetCapabilities().maxBindlessTextures);
        cd.DescriptorSetLayouts.push_back(
            device.InternDescriptorSetLayout(
                Engine::Renderer::TextureService::GetBindlessTextureSetLayout(bindlessTextureCount)));
    }
    cd.DebugName = debugName;
    outId = device.InternComputePipeline(cd);
    return outId.IsValid();
}

// The backend pipeline of `id`, built on the calling thread when no build is warm.
bool CreateGrassComputePipeline(Rendering::IDevice& device, Rendering::ComputePipelineId id,
                                const char* debugName, Rendering::PipelineHandle& outPipeline)
{
    outPipeline = device.GetOrCreateComputePipeline(id);
    if (!outPipeline.IsValid())
    {
        Logger::Log::Error("TerrainGrass: {} pipeline creation failed", debugName);
        return false;
    }
    return true;
}
} // namespace

bool TerrainGrassRenderFeature::InternComputePipelines(Engine::Renderer::RenderServices& rs)
{
    if (m_ClassifyPipelineId.IsValid() && m_PlanPipelineId.IsValid() && m_ComputePipelineId.IsValid()
        && m_WindPipelineId.IsValid())
        return true;
    if (m_ComputePipelinesInternAttempted || !m_Device)
        return false;
    m_ComputePipelinesInternAttempted = true;
    const bool compat = rs.GetProfile().IsCompat();
    const std::optional<GrassShaderLocation> location = FindGrassShaderLocation(
        m_Device->PreferredShaderSource() == Rendering::ShaderSourceKind::Wgsl);
    if (!location)
    {
        Logger::Log::Warning("TerrainGrass: placement compute shader not found");
        return false;
    }
    // The classify, plan and place programs share one set: the plan writes the cell ranges into it and the
    // placement reads them back.
    m_PlaceSet.layout = MakeGrassPlaceDescriptorSetLayout(compat);
    m_WindSet.layout = MakeGrassWindDescriptorSetLayout();
    return InternGrassComputePipeline(*m_Device, *location, kGrassClassifyProgram, m_PlaceSet.layout, compat,
                                      m_ClassifyPipelineId)
           && InternGrassComputePipeline(*m_Device, *location, kGrassPlanProgram, m_PlaceSet.layout, compat,
                                         m_PlanPipelineId)
           && InternGrassComputePipeline(*m_Device, *location, kGrassPlaceProgram, m_PlaceSet.layout, compat,
                                         m_ComputePipelineId)
           && InternGrassComputePipeline(*m_Device, *location, kGrassWindProgram, m_WindSet.layout,
                                         compat, m_WindPipelineId);
}

void TerrainGrassRenderFeature::RequestComputePipelines(Engine::Renderer::RenderServices& rs)
{
    if (!InternComputePipelines(rs))
        return;
    for (const Rendering::ComputePipelineId id :
         {m_ClassifyPipelineId, m_PlanPipelineId, m_ComputePipelineId, m_WindPipelineId})
        m_Device->RequestComputePipeline(id);
}

bool TerrainGrassRenderFeature::EnsureComputePipeline(Engine::Renderer::RenderServices& rs)
{
    if (m_ComputePipeline.IsValid() && m_PlanPipeline.IsValid() && m_ClassifyPipeline.IsValid()
        && m_WindPipeline.IsValid())
        return true;
    if (m_ComputePipelineAttempted)
        return false;
    m_ComputePipelineAttempted = true;
    if (!InternComputePipelines(rs)
        || !CreateGrassComputePipeline(*m_Device, m_ClassifyPipelineId, kGrassClassifyProgram.DebugName,
                                       m_ClassifyPipeline)
        || !CreateGrassComputePipeline(*m_Device, m_PlanPipelineId, kGrassPlanProgram.DebugName, m_PlanPipeline)
        || !CreateGrassComputePipeline(*m_Device, m_ComputePipelineId, kGrassPlaceProgram.DebugName,
                                       m_ComputePipeline)
        || !CreateGrassComputePipeline(*m_Device, m_WindPipelineId, kGrassWindProgram.DebugName, m_WindPipeline))
        return false;
    Logger::Log::Info("TerrainGrass: placement compute pipeline ready");
    return true;
}

GrassPlacementPlan TerrainGrassRenderFeature::GetPlan(Rendering::ViewId viewId, uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return {};
    return scratch->Frames[frameIndex].Plan;
}

GrassPlacementPlan TerrainGrassRenderFeature::ResolvePlan(
    Engine::Renderer::RenderServices& rs,
    TerrainECS::TerrainRenderFeature& terrainFeature,
    Rendering::ViewId viewId, uint32 paramsSlot) const
{
    const auto summary = terrainFeature.GetTerrainGrassPlacementSummary(paramsSlot);

    GrassPlacementParams params;
    params.NearDensity = summary.MaxNearDensity;
    params.FarRadius = summary.MaxRange;
    // The flattest authored curve spends the most of the budget far from the camera, so planning
    // against it keeps the fit an upper bound when terrains disagree.
    params.Falloff = summary.MinFalloff;
    params.Seed = 0.0f; // per-terrain and read on the GPU; the fit does not depend on it

    GrassPlacementPlan plan = GrassFitPlacementToBudget(params, kMaxInstancesPerView);
    // Say it at INFO when the budget costs an author range, and again whenever that RESULT changes.
    // Without this the only signal that 500 became 369 is behind a debug env var, and the number the
    // component shows is not the number the field is drawn at.
    //
    // Keyed on the fit's inputs AND its output rather than a once-per-process flag: an author who
    // edits the density or the range gets a new answer, and a latch would have told them about the
    // first one only. Not per terrain -- the fit runs on the summary across every active grass
    // terrain, so the distinct fit RESULT is the honest granularity.
    if (plan.RangeReduced)
    {
        const RangeFitLogKey key{params.NearDensity, params.FarRadius, params.Falloff,
                                 plan.Params.FarRadius};
        if (!(m_LastRangeFitLogged == key))
        {
            m_LastRangeFitLogged = key;
            Logger::Log::Info(
                "TerrainGrass: {} per m2 over {} m exceeds the per-view instance budget ({}); "
                "placing to {} m instead. Near density is unchanged — the fit spends range.",
                params.NearDensity, params.FarRadius, kMaxInstancesPerView,
                plan.Params.FarRadius);
        }
    }
    (void)rs;
    (void)viewId;
    return plan;
}

TerrainGrassRenderFeature::PlacementBuffers* TerrainGrassRenderFeature::EnsurePlacementBuffers(
    Rendering::ViewId viewId, uint32 frameIndex)
{
    if (!m_Device)
        return nullptr;

    auto& buffers = m_PlacementScratch.GetOrInsert(viewId).Frames[frameIndex];
    if (buffers.Instances.IsValid() && buffers.BladeWind.IsValid() && buffers.IndirectArgs.IsValid() &&
        buffers.IndirectCount.IsValid() && buffers.PlaceParamsUBO.IsValid() &&
        buffers.DrawParamsUBO.IsValid() && buffers.WindParamsUBO.IsValid())
    {
        return &buffers;
    }

    // Defer-destroy: the outgoing buffers may still be read by the GPU on a frame in flight.
    DeferBufferDestroy(buffers.Instances);
    DeferBufferDestroy(buffers.BladeWind);
    DeferBufferDestroy(buffers.IndirectArgs);
    DeferBufferDestroy(buffers.IndirectCount);
    DeferBufferDestroy(buffers.PlaceParamsUBO);
    DeferBufferDestroy(buffers.DrawParamsUBO);
    DeferBufferDestroy(buffers.WindParamsUBO);
    DeferBufferDestroy(buffers.CellPlan);

    // Clears the slot's elision gate along with its handles, which is exactly right: whatever this
    // slot retained went with the buffers, so the gate must not compare the next frame's inputs
    // against a record describing content that no longer exists.
    buffers = {};
    buffers.Capacity = kMaxInstancesPerView;

    // The per-blade arrays, one element per instance slot. One loop creates them, so the wind records have the
    // owner and the lifetime of the blades they describe.
    struct PerBladeArray
    {
        Rendering::BufferHandle* Handle;
        size_t Stride;
        uint32 Usage;
        const char* Name;
    };
    // Instances take TransferSrc for the GE_TERRAIN_GRASS_DEBUG roots readback: on WebGPU a copy from a buffer
    // without it invalidates the whole command buffer, the frame's placement dispatch included.
    const PerBladeArray perBladeArrays[] = {
        {&buffers.Instances, sizeof(GrassBladeInstanceGPU),
         static_cast<uint32>(Rendering::BufferUsage::Storage) |
             static_cast<uint32>(Rendering::BufferUsage::TransferSrc),
         "TerrainGrass_Instances"},
        // Wind records take TransferDst for the zero fill before their first use, and TransferSrc for readback.
        {&buffers.BladeWind, sizeof(GrassBladeWindGPU),
         static_cast<uint32>(Rendering::BufferUsage::Storage) |
             static_cast<uint32>(Rendering::BufferUsage::TransferDst) |
             static_cast<uint32>(Rendering::BufferUsage::TransferSrc),
         "TerrainGrass_BladeWind"},
    };
    for (const PerBladeArray& array : perBladeArrays)
    {
        Rendering::BufferDesc desc{};
        desc.size = static_cast<size_t>(buffers.Capacity) * array.Stride;
        desc.usage = array.Usage;
        desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
        desc.debugName = array.Name;
        *array.Handle = m_Device->CreateBuffer(desc);
    }

    Rendering::BufferDesc argsDesc{};
    argsDesc.size = sizeof(GrassIndirectBlockGPU);
    argsDesc.usage = static_cast<uint32>(Rendering::BufferUsage::Storage)
        | static_cast<uint32>(Rendering::BufferUsage::Indirect)
        | static_cast<uint32>(Rendering::BufferUsage::TransferDst)
        | static_cast<uint32>(Rendering::BufferUsage::TransferSrc);
    argsDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    argsDesc.debugName = "TerrainGrass_IndirectArgs";
    buffers.IndirectArgs = m_Device->CreateBuffer(argsDesc);

    Rendering::BufferDesc countDesc{};
    countDesc.size = sizeof(uint32);
    countDesc.usage = static_cast<uint32>(Rendering::BufferUsage::Indirect)
        | static_cast<uint32>(Rendering::BufferUsage::TransferDst);
    countDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    countDesc.debugName = "TerrainGrass_IndirectCount";
    buffers.IndirectCount = m_Device->CreateBuffer(countDesc);

    Rendering::BufferDesc cellPlanDesc{};
    // Sized to the LARGEST window rather than to this frame's plan: the fit changes the cell span
    // whenever the author edits density or range, and a buffer that resized with it would retire
    // and reallocate ~1 MB per view on an edit. Device-local — nothing on the CPU reads it.
    cellPlanDesc.size = kGrassCellPlanBytes;
    // TransferDst: the ring histogram at the head of the buffer is cleared by the CPU each frame,
    // because the classify kernel accumulates into it and has no phase in which to zero it first.
    cellPlanDesc.usage = static_cast<uint32>(Rendering::BufferUsage::Storage)
        | static_cast<uint32>(Rendering::BufferUsage::TransferDst);
    cellPlanDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    cellPlanDesc.debugName = "TerrainGrass_CellPlan";
    buffers.CellPlan = m_Device->CreateBuffer(cellPlanDesc);

    buffers.PlaceParamsUBO = CreateUniformBuffer(*m_Device, sizeof(GrassPlaceParamsGPU),
                                                 "TerrainGrass_PlaceParams");
    buffers.DrawParamsUBO = CreateUniformBuffer(*m_Device, sizeof(GrassDrawParamsGPU),
                                                "TerrainGrass_DrawParams");
    buffers.WindParamsUBO = CreateUniformBuffer(*m_Device, sizeof(GrassWindParamsGPU), "TerrainGrass_WindParams");
    if (buffers.DrawParamsUBO.IsValid())
    {
        // SEEDED AT CREATION, not left to the first dispatch. These are host-visible UPLOAD
        // allocations with no zero-fill, and the draw only tests that the handle is valid, not that
        // anything has written it. A frame whose placement dispatch bails before the fill still
        // draws (TerrainGrassPlacementStats::Dropout::StaleArgs is exactly that case), so on the
        // first use of a frame slot the vertex stage would scale the range by uninitialised memory
        // — and at 0 the whole field collapses to a 1 m radius. 1.0 is the authored-range identity.
        const GrassDrawParamsGPU seed{};
        m_Device->UpdateBuffer(buffers.DrawParamsUBO, 0, sizeof(seed), &seed);
    }

    // All or none: a slot without one of its buffers declares no pass and emits no draw, so no binding gets an
    // invalid handle. The allocation is tried again on the next frame that uses the slot. The failure is logged once
    // until a later creation succeeds.
    if (!buffers.Instances.IsValid() || !buffers.BladeWind.IsValid() || !buffers.IndirectArgs.IsValid() ||
        !buffers.IndirectCount.IsValid() || !buffers.PlaceParamsUBO.IsValid() ||
        !buffers.DrawParamsUBO.IsValid() || !buffers.WindParamsUBO.IsValid() || !buffers.CellPlan.IsValid())
    {
        for (auto handle : {buffers.Instances, buffers.BladeWind, buffers.IndirectArgs, buffers.IndirectCount,
                            buffers.PlaceParamsUBO, buffers.DrawParamsUBO, buffers.WindParamsUBO, buffers.CellPlan})
        {
            if (handle.IsValid())
                m_Device->DestroyBuffer(handle);
        }
        buffers = {};
        if (!m_PlacementAllocationFailureLogged)
        {
            m_PlacementAllocationFailureLogged = true;
            Logger::Log::Error(
                "TerrainGrass: failed to allocate the placement buffers; a view without them draws no grass");
        }
        return nullptr;
    }

    m_PlacementAllocationFailureLogged = false;
    return &buffers;
}

void TerrainGrassRenderFeature::EnsureIndirectConstants(Rendering::CommandList& cmd,
                                                        PlacementBuffers& buffers) const
{
    const PlacementBuffers::IndirectConstants constants{true, m_BladeLods, buffers.Plan.Capacity};
    if (buffers.SeededConstants == constants)
        return;

    for (uint32 lod = 0; lod < kGrassLodCount; ++lod)
    {
        const auto& lodMesh = constants.Lods[lod];
        const uint64 base = static_cast<uint64>(lod) * sizeof(GrassIndirectDrawGPU);
        cmd.FillBuffer(buffers.IndirectArgs, base + offsetof(GrassIndirectDrawGPU, IndexCount),
                       sizeof(uint32), lodMesh.IndexCount);
        cmd.FillBuffer(buffers.IndirectArgs, base + offsetof(GrassIndirectDrawGPU, FirstIndex),
                       sizeof(uint32), lodMesh.FirstIndex);
        cmd.FillBuffer(buffers.IndirectArgs, base + offsetof(GrassIndirectDrawGPU, VertexOffset),
                       sizeof(uint32), static_cast<uint32>(lodMesh.VertexOffset));
        // The plan dispatch writes both first instances every frame; seeding them here is what
        // leaves the records DEFINED on a frame whose placement bails before dispatching at all.
        cmd.FillBuffer(buffers.IndirectArgs, base + offsetof(GrassIndirectDrawGPU, FirstInstance),
                       sizeof(uint32), 0u);
    }
    // The pool size rides in the block itself so both kernels and the readback measure against one
    // number.
    cmd.FillBuffer(buffers.IndirectArgs, offsetof(GrassIndirectBlockGPU, Capacity), sizeof(uint32),
                   constants.Capacity);
    // The plan dispatch writes the wind's group count on each frame that places. The seed is an empty dispatch, so the
    // block is a valid dispatch command also on a frame whose placement stops before the plan dispatch.
    cmd.FillBuffer(buffers.IndirectArgs, offsetof(GrassIndirectBlockGPU, WindGroupCountX), sizeof(uint32), 0u);
    cmd.FillBuffer(buffers.IndirectArgs, offsetof(GrassIndirectBlockGPU, WindGroupCountY), sizeof(uint32), 1u);
    cmd.FillBuffer(buffers.IndirectArgs, offsetof(GrassIndirectBlockGPU, WindGroupCountZ), sizeof(uint32), 1u);
    // Each LOD's draw reads its command count from here, and a record is exactly one command.
    cmd.FillBuffer(buffers.IndirectCount, 0, sizeof(uint32), 1u);

    buffers.SeededConstants = constants;
}

bool TerrainGrassRenderFeature::EnsurePlacementBuffersForViewRG(
    Engine::Renderer::RenderServices& rs, TerrainECS::TerrainRenderFeature& terrainFeature,
    Rendering::ViewId viewId, uint32 frameIndex, uint32 activeGrassCount)
{
    if (!m_Initialized || !m_Device || activeGrassCount == 0)
        return false;
    // Once per frame across views: retire buffers grown out of in-flight use BEFORE this frame
    // allocates (the retirement is monotonic-frame paced).
    FlushDeferredDestroys();
    auto* buffers = EnsurePlacementBuffers(viewId, frameIndex);
    if (!buffers)
        return false;
    // Resolve the plan HERE, not in the dispatch: the forward draw reads Capacity to size the
    // instance binding, and it is emitted before the placement pass executes. One resolve per
    // view per frame is what makes the two agree by construction.
    const uint32 paramsSlot = terrainFeature.GetLastTerrainParamsSlot();
    // A first declaration can precede registration of the forward contributor.
    EnsureBladeMesh(terrainFeature, paramsSlot);
    // Carried into the exec, which binds this slot's SSBO rather than re-reading the ring: the
    // budget bound below is computed over that array's summary, and a bound computed over one
    // array while the cells are classified against another is not a bound at all.
    buffers->ParamsSlot = paramsSlot;
    buffers->Plan = ResolvePlan(rs, terrainFeature, viewId, paramsSlot);
    // The GPU inputs go with it, for the same reason one step further on: the elision gate compares
    // them at declaration to decide whether the pass is added at all.
    if (!ResolvePlaceParams(rs, terrainFeature, viewId, paramsSlot,
                            terrainFeature.GetTerrainParamsCount(paramsSlot), buffers->Plan,
                            buffers->Place))
    {
        return false;
    }
    return buffers->Instances.IsValid() && buffers->BladeWind.IsValid() && buffers->IndirectArgs.IsValid() &&
           buffers->IndirectCount.IsValid() && buffers->PlaceParamsUBO.IsValid() &&
           buffers->DrawParamsUBO.IsValid() && buffers->WindParamsUBO.IsValid() && buffers->CellPlan.IsValid();
}

bool TerrainGrassRenderFeature::ResolvePlaceParams(
    Engine::Renderer::RenderServices& rs, TerrainECS::TerrainRenderFeature& terrainFeature,
    Rendering::ViewId viewId, uint32 paramsSlot, uint32 terrainParamsCount,
    const GrassPlacementPlan& plan, GrassPlaceParamsGPU& out) const
{
    out = GrassPlaceParamsGPU{};
    const auto* view = rs.Views().FindViewDesc(viewId);
    const auto* camera = view ? rs.Views().FindCameraData(view->cameraId) : nullptr;
    if (!camera)
        return false;

    // The eye, the planes, the cell window and the height range are in the frame of the draw's stages: relative to
    // the camera's render origin, so they are small near the camera at any distance from the world origin.
    const Mathematics::Vector3Int originSector = Engine::Renderer::CameraRenderOriginSector(*camera);
    const Mathematics::WorldPosition origin =
        Mathematics::WorldPosition::FromSector(originSector, Mathematics::Vector3{});

    Rendering::Vector4 planes[6]{};
    Rendering::ExtractFrustumPlanes(camera->viewProjRel, planes);
    // A view-projection that is not a real projection (a degenerate or unset camera) extracts
    // zero-length normals, and normalizing those yields NaN. NaN plane tests are not reliably
    // false on the GPU, so the cell cull would become undefined rather than merely permissive.
    // Substituting planes that accept everything keeps the failure mode defined: grass places
    // without frustum culling instead of flickering or vanishing.
    bool planesUsable = true;
    for (const auto& plane : planes)
    {
        if (!std::isfinite(plane.x) || !std::isfinite(plane.y) ||
        !std::isfinite(plane.z) || !std::isfinite(plane.w))
        {
        planesUsable = false;
        break;
        }
    }
    for (uint32 i = 0; i < 6; ++i)
    {
        out.FrustumPlanes[i][0] = planesUsable ? planes[i].x : 0.0f;
        out.FrustumPlanes[i][1] = planesUsable ? planes[i].y : 0.0f;
        out.FrustumPlanes[i][2] = planesUsable ? planes[i].z : 0.0f;
        out.FrustumPlanes[i][3] = planesUsable ? planes[i].w : 1.0f;
    }

    const Mathematics::Vector3 eye = Engine::Renderer::CameraEyeRelativeToOrigin(*camera);
    out.CameraPos[0] = eye.x;
    out.CameraPos[1] = eye.y;
    out.CameraPos[2] = eye.z;

    // Columns 0-2 of the column-major view (elements 0-2, 4-6, 8-10) are its rotation. The compute takes each position
    // relative to the eye, so the translation (12-14) stays out. The vertex stage reads the same rotation and projection
    // from Cam (camera_ubo_fields.glsl), so the compute's screen width is the draw's.
    for (uint32 i = 0; i < 3; ++i)
    {
        out.ViewRotCol0[i] = camera->view[0][i];
        out.ViewRotCol1[i] = camera->view[1][i];
        out.ViewRotCol2[i] = camera->view[2][i];
    }
    // proj[1][1] is row 1 of column 1 under the same convention.
    out.ViewRotCol2[3] = camera->proj[1][1];
    // The other half of the world-width-to-screen-width conversion, and per-view for the same
    // reason the matrix above is: a frame can place for several views at different sizes (a
    // Game View beside a Scene View, six reflection-probe cube faces), and a width sized for
    // the wrong viewport is wrong on screen. Snapshotted at the view's last world pass, so it
    // is one frame stale across a resize - the same staleness WorldColorSampleCount carries,
    // and harmless for the same reason: it shifts a sub-pixel width floor by the resize ratio
    // for one frame. 0 until the view's first world pass, which the compute reads as "size
    // unknown" and answers with no widening at all.
    //
    // ORTHOGRAPHIC VIEWS PUBLISH 0 DELIBERATELY. The compute's floor divides by clip.w to get
    // pixels per world unit, which is view z only under a perspective projection; an
    // orthographic one carries w = 1, so the same expression under-reads by a factor of z and
    // pins every blade past about a metre to the expansion ceiling. Camera::Perspective is
    // authorable, so this is reachable from the editor rather than hypothetical. 0 is the
    // "size unknown" value the compute already handles, which is exactly the pre-floor
    // behaviour: no widening, no ceiling, blades as authored.
    const bool orthographic = Engine::Renderer::IsOrthographicProjectionLH_ZO(camera->proj);
    const float viewportHeight = static_cast<float>(rs.Views().GetViewWorldViewportHeight(viewId));
    out.ViewRotCol0[3] = orthographic ? 0.0f : viewportHeight;
    // The ground footprint reads both projections: an orthographic view publishes its height negated.
    out.ViewRotCol1[3] = orthographic ? -viewportHeight : viewportHeight;
    const auto summary = terrainFeature.GetTerrainGrassPlacementSummary(paramsSlot);
    // The sample count picks only between the two dither modes, so it cannot make a view Blend.
    out.CellsNearestFirst =
        ResolveGrassDrawMode(summary.AllBlendMode, summary.AnyAlphaNeeded, 1u) == GrassDrawMode::Blend ? 0u : 1u;
    out.CameraPos[3] = summary.MaxRange > 0.0f
        ? plan.Params.FarRadius / summary.MaxRange
        : 0.0f;

    // The eye's cell, counted from the render origin's cell (GrassRenderOriginCell). A sector is a whole number of cells
    // and the eye's offset from the origin is a double subtraction, so the cell is exact at any distance.
    const Mathematics::Vector3F64 eyeInSector = Engine::Renderer::CameraEye(*camera).ExactOffsetFrom(origin);
    out.CellWindow[0] = static_cast<int32>(std::floor(eyeInSector.X / kGrassCellSize));
    out.CellWindow[1] = static_cast<int32>(std::floor(eyeInSector.Z / kGrassCellSize));
    out.CellWindow[2] = static_cast<int32>(plan.CellSpan);
    out.CellWindow[3] = static_cast<int32>(terrainParamsCount);

    // The origin ResolveCameraData uses for the draw.
    out.RenderOriginSector[0] = originSector.x;
    out.RenderOriginSector[1] = originSector.y;
    out.RenderOriginSector[2] = originSector.z;
    out.RenderOriginSector[3] = static_cast<int32>(Mathematics::kWorldSectorSize);

    // The height range of every blade root. The classify kernel adds the tallest blade for the range fit's
    // band box, and the blade reach for a cell's own box.
    out.Bounds[0] = static_cast<float32>(summary.WorldMinY - origin.Y);
    out.Bounds[1] = static_cast<float32>(summary.WorldMaxY - origin.Y);
    out.Bounds[2] = plan.Lod1StartDistance;
    // Cells are rejected on centre distance, so allow the half-diagonal before the cell's near
    // corner could still be inside the range.
    out.Bounds[3] = plan.Params.FarRadius + kGrassCellSize;
    // The budget fit the plan kernel re-runs on the GPU needs terms that dominate every
    // per-terrain value, or its per-ring total would stop being a bound on the per-cell sum.
    out.Summary[0] = summary.MaxNearDensity;
    out.Summary[1] = summary.MinFalloff;
    out.Summary[2] = summary.MinBladeWidth;
    out.Summary[3] = summary.MinBladeHeight;
    out.FloorThinning.x = summary.MaxBladeWidth;
    out.FloorThinning.y = summary.MinFarThinning;
    out.BladeReach = summary.MaxBladeReach;
    out.MaxBladeHeight = summary.MaxBladeHeight;
    return true;
}

bool TerrainGrassRenderFeature::ShouldSkipPlacement(TerrainECS::TerrainRenderFeature& terrainFeature,
                                                    const TerrainECS::TerrainPageFeature* pages,
                                                    Rendering::ViewId viewId, uint32 frameIndex)
{
    // Kill switches, read once (the house latch idiom the cull/scatter/cluster/SDSM families use):
    // GE_IDLE_ELISION=0 masters everything off, GE_IDLE_ELISION_GRASS=0 disables this family alone.
    // Both default ON — the gate is exact-input and fails toward recomputing.
    static const bool kAllowElision = []
    {
        const auto enabled = [](const char* name)
        {
            const char* v = std::getenv(name);
            return !v || std::strcmp(v, "0") != 0;
        };
        return enabled("GE_IDLE_ELISION") && enabled("GE_IDLE_ELISION_GRASS");
    }();

    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return false;
    PlacementBuffers& buffers = scratch->Frames[frameIndex];

    GrassPlacementElisionInputs inputs;
    inputs.PlaceParams = std::span<const uint8>(reinterpret_cast<const uint8*>(&buffers.Place),
                                                sizeof(buffers.Place));
    inputs.Plan = buffers.Plan;
    terrainFeature.CopyLastTerrainParamsAndMaterialBytes(buffers.TerrainParamsScratch,
                                                         buffers.TerrainMaterialScratch);
    inputs.TerrainParams = buffers.TerrainParamsScratch;
    inputs.TerrainMaterials = buffers.TerrainMaterialScratch;
    inputs.TerrainContentEpoch = terrainFeature.ContentVersion();

    SurfacePageSource surface{};
    if (pages != nullptr)
        ReadSurfacePageSource(*pages, terrainFeature, surface, nullptr);
    inputs.SurfacePageIdentity =
        surface.HeightWords.empty() ? 0u : (static_cast<uint64>(surface.Terrain) << 32) | surface.Generation;
    inputs.PageDeviceEpoch = surface.DeviceEpoch;
    if (!surface.HeightWords.empty())
    {
        // Only a change under the cell window re-places: pages stream all over the terrain while
        // the camera moves, and the bind follows every table version on its own (BindTableRing).
        const Mathematics::Rect window = PlacementWindowUV(surface, buffers.Place);
        inputs.PageWindowSerial = pages->ChangeSerialOver(surface.Terrain, window);
    }
    inputs.SurfacePlanes = surface.SurfacePlanes;
    buffers.PlacedTerrain = {inputs.TerrainContentEpoch, inputs.SurfacePageIdentity, inputs.PageDeviceEpoch,
                             inputs.PageWindowSerial};

    // The indirect fields the CPU seeds INSIDE the placement pass; an elided frame does not re-seed
    // them, so a blade-mesh rebuild or a capacity change has to be visible here. Gathered word by
    // word in the order EnsureIndirectConstants writes them: the struct that carries them has
    // padding, and padding bytes are indeterminate.
    uint32 seededWord = 0;
    for (uint32 lod = 0; lod < kGrassLodCount; ++lod)
    {
        buffers.SeededIndirectScratch[seededWord++] = m_BladeLods[lod].IndexCount;
        buffers.SeededIndirectScratch[seededWord++] = m_BladeLods[lod].FirstIndex;
        buffers.SeededIndirectScratch[seededWord++] = static_cast<uint32>(m_BladeLods[lod].VertexOffset);
    }
    buffers.SeededIndirectScratch[seededWord] = buffers.Plan.Capacity;
    inputs.SeededIndirectWords = buffers.SeededIndirectScratch;

    Rendering::ElisionInputBlob& blob = buffers.GateInputs;
    blob.Clear();
    BuildGrassPlacementElisionBlob(inputs, blob);

    // settleFrames 1: the gate is per (view, FRAME SLOT), so one match already means this slot's
    // own buffers were written under these exact inputs the last time it was visited. The stamp is
    // that slot's visit counter for the same reason — a view that stops being declared for a while
    // has not had its private buffers rewritten by anyone else in the meantime.
    ++buffers.VisitStamp;
    const Rendering::RecomputeElisionGate::Decision decision =
        buffers.Gate.Evaluate(buffers.VisitStamp, blob, kAllowElision, 1u);

    if (buffers.Gate.ShouldReportWindow(600) && Rendering::IdleElisionLoggingEnabled())
    {
        const Rendering::RecomputeElisionGate::Stats& st = buffers.Gate.GetStats();
        Logger::Log::Info(
            "[IdleElision] Grass window view {} slot {}: eval {} skip {} | first {} forced {} "
            "gap {} changed {} unsettled {} | content epoch {}",
            static_cast<uint32>(viewId), frameIndex, st.Evaluated, st.Skipped,
            st.CauseCounts[static_cast<size_t>(Rendering::ElisionCause::FirstEvaluate)],
            st.CauseCounts[static_cast<size_t>(Rendering::ElisionCause::Forced)],
            st.CauseCounts[static_cast<size_t>(Rendering::ElisionCause::EvaluationGap)],
            st.CauseCounts[static_cast<size_t>(Rendering::ElisionCause::InputsChanged)],
            st.CauseCounts[static_cast<size_t>(Rendering::ElisionCause::NotSettled)],
            inputs.TerrainContentEpoch);
    }
    if (Rendering::IdleElisionLoggingEnabled() && decision.Skip != buffers.GateLogState)
    {
        if (decision.Skip)
            Logger::Log::Info("[IdleElision] Grass engaged: view {} slot {} elided (inputs settled "
                              "{} frames)",
                              static_cast<uint32>(viewId), frameIndex,
                              buffers.Gate.ConsecutiveMatches());
        else
            Logger::Log::Info("[IdleElision] Grass disengaged: view {} slot {}: {}",
                              static_cast<uint32>(viewId), frameIndex,
                              Rendering::ElisionDisengageReason(decision.Cause, decision.Skip));
        buffers.GateLogState = decision.Skip;
    }
    return decision.Skip;
}

void TerrainGrassRenderFeature::DispatchPlacementForView(
    Rendering::RenderGraph::RGContext& ctx,
    Engine::Renderer::RenderServices& rs,
    TerrainECS::TerrainRenderFeature& terrainFeature,
    Rendering::ViewId viewId,
    uint32 frameIndex)
{
    DispatchPlacementBody(ctx.Cmd, ctx.GetDevice(), rs, terrainFeature, viewId, frameIndex);
}

bool TerrainGrassRenderFeature::BladeWindNeedsZero(Rendering::ViewId viewId, uint32 frameIndex) const
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch)
        return false;
    const PlacementBuffers& buffers = scratch->Frames[frameIndex];
    return buffers.BladeWind.IsValid() && !buffers.BladeWindZeroed;
}

void TerrainGrassRenderFeature::ZeroBladeWindForView(Rendering::RenderGraph::RGContext& ctx, Rendering::ViewId viewId,
                                                     uint32 frameIndex)
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!ctx.Cmd || !scratch)
        return;
    PlacementBuffers& buffers = scratch->Frames[frameIndex];
    if (!buffers.BladeWind.IsValid() || buffers.BladeWindZeroed)
        return;
    ctx.Cmd->FillBuffer(buffers.BladeWind, 0, static_cast<size_t>(buffers.Capacity) * sizeof(GrassBladeWindGPU), 0u);
    buffers.BladeWindZeroed = true;
}

TerrainGrassRenderFeature::PreviousEndpoint TerrainGrassRenderFeature::ResolvePreviousEndpoint(
    const TerrainECS::TerrainRenderFeature& terrainFeature, Rendering::ViewId viewId, uint32 frameIndex,
    uint64 graphFrameIndex, const Engine::Renderer::ViewTemporalSample* previousFrame)
{
    auto* scratch = m_PlacementScratch.Find(viewId);
    if (!scratch || !m_Device)
        return {};
    PlacementBuffers& buffers = scratch->Frames[frameIndex];
    GrassEndpointRecord current{};
    current.FrameIndex = graphFrameIndex;
    current.ParamsSlot = buffers.ParamsSlot;
    current.ParamsExtractionFrame = terrainFeature.GetTerrainParamsExtractionFrame(buffers.ParamsSlot);
    current.Terrain = buffers.PlacedTerrain;
    const std::optional<GrassEndpointRecord> previous = m_MotionHistory.Advance(
        viewId, current, previousFrame ? std::optional<uint64>(previousFrame->FrameIndex) : std::nullopt);

    // The deforming-motion pass declares after the grass, so whether it drew for the view in the previous frame
    // stands for this frame. A view it does not draw for (no reader of the motion vectors, a letterboxed,
    // multisampled or compatibility view) pays for no previous lean.
    PreviousEndpoint endpoint{};
    endpoint.Valid = previousFrame && previousFrame->DeformationMotionDrawn && previous.has_value() &&
                     GrassPreviousEndpointUsable(*previous, current,
                                                 terrainFeature.GetTerrainParamsExtractionFrame(previous->ParamsSlot));
    endpoint.ParamsSlot = endpoint.Valid ? previous->ParamsSlot : current.ParamsSlot;
    if (buffers.DrawParamsUBO.IsValid())
    {
        const uint32 valid = endpoint.Valid ? 1u : 0u;
        m_Device->UpdateBuffer(buffers.DrawParamsUBO, offsetof(GrassDrawParamsGPU, PreviousEndpointValid),
                               sizeof(valid), &valid);
    }
    return endpoint;
}

void TerrainGrassRenderFeature::DispatchBladeWindForView(Rendering::RenderGraph::RGContext& ctx,
                                                         Engine::Renderer::RenderServices& rs,
                                                         TerrainECS::TerrainRenderFeature& terrainFeature,
                                                         Rendering::ViewId viewId, uint32 frameIndex,
                                                         float32 timeSeconds, float32 prevTimeSeconds,
                                                         const PreviousEndpoint& previous)
{
    Rendering::CommandList* cmd = ctx.Cmd;
    Rendering::IDevice* device = ctx.GetDevice();
    if (!cmd || !device || !m_Initialized)
        return;
    PlacementBuffers* buffers = EnsurePlacementBuffers(viewId, frameIndex);
    if (!buffers || buffers->Plan.Capacity == 0)
        return;
    // The args block holds the wind's dispatch command only after placement seeded it.
    if (!buffers->SeededConstants.Written || !EnsureComputePipeline(rs))
        return;
    // The terrain table and the volume snapshot of the slot the placement and the draws use this frame.
    const uint32 paramsSlot = buffers->ParamsSlot;
    const uint32 terrainParamsCount = terrainFeature.GetTerrainParamsCount(paramsSlot);
    const Rendering::BufferHandle paramsSSBO = terrainFeature.GetTerrainParamsSSBO(paramsSlot);
    if (terrainParamsCount == 0 || !paramsSSBO.IsValid())
        return;

    // A slot with no uploaded buffer binds the shared zero record. If that buffer cannot be
    // made, the pass does not dispatch.
    const auto& windVolumes = terrainFeature.GrassWindVolumes();
    const Rendering::BufferHandle windVolumeBuffer = windVolumes.Buffer(paramsSlot);
    const Rendering::BufferHandle previousWindVolumeBuffer = windVolumes.Buffer(previous.ParamsSlot);
    if (!windVolumeBuffer.IsValid() || !previousWindVolumeBuffer.IsValid())
        return;
    // The terrain table of the previous element holds the wind settings the previous lean takes. Without one, the
    // previous lean takes this frame's settings.
    uint32 previousParamsCount = terrainFeature.GetTerrainParamsCount(previous.ParamsSlot);
    Rendering::BufferHandle previousParamsSSBO = terrainFeature.GetTerrainParamsSSBO(previous.ParamsSlot);
    if (previousParamsCount == 0 || !previousParamsSSBO.IsValid())
    {
        previousParamsCount = terrainParamsCount;
        previousParamsSSBO = paramsSSBO;
    }

    GrassWindParamsGPU params{};
    params.TimeSeconds = timeSeconds;
    params.PrevTimeSeconds = prevTimeSeconds;
    params.ResolvePrevious = previous.Valid ? 1u : 0u;
    params.Scene = windVolumes.SceneWind(paramsSlot);
    params.PrevScene = windVolumes.SceneWind(previous.ParamsSlot);
    params.VolumeMask = (windVolumes.Count(paramsSlot) ? 1u : 0u) |
                        (windVolumes.Count(previous.ParamsSlot) ? 2u : 0u);
    m_Device->UpdateBuffer(buffers->WindParamsUBO, 0, sizeof(params), &params);

    const Rendering::DescriptorSetHandle ds = device->CreateDescriptorSet(m_WindSet);
    if (!ds.IsValid())
        return;
    const uint32 capacity = buffers->Plan.Capacity;
    device->UpdateStorageBufferBinding(ds, 0, paramsSSBO, 0,
                                       static_cast<size_t>(terrainParamsCount) * sizeof(Terrain::TerrainGPUParams));
    device->UpdateStorageBufferBinding(ds, 1, buffers->Instances, 0,
                                       static_cast<size_t>(capacity) * sizeof(GrassBladeInstanceGPU));
    device->UpdateStorageBufferBinding(ds, 2, buffers->IndirectArgs, 0, sizeof(GrassIndirectBlockGPU));
    device->UpdateStorageBufferBinding(ds, 3, buffers->BladeWind, 0,
                                       static_cast<size_t>(capacity) * sizeof(GrassBladeWindGPU));
    device->UpdateStorageBufferBinding(ds, 4, windVolumeBuffer, 0,
                                       static_cast<size_t>(std::max(1u, windVolumes.Count(paramsSlot)))
                                           * sizeof(Rendering::WindVolumeGPU));
    device->UpdateBufferBinding(ds, 5, buffers->WindParamsUBO, 0, sizeof(GrassWindParamsGPU));
    device->UpdateStorageBufferBinding(ds, 6, previousWindVolumeBuffer, 0,
                                       static_cast<size_t>(std::max(1u, windVolumes.Count(previous.ParamsSlot)))
                                           * sizeof(Rendering::WindVolumeGPU));
    device->UpdateStorageBufferBinding(ds, 7, previousParamsSSBO, 0,
                                       static_cast<size_t>(previousParamsCount) * sizeof(Terrain::TerrainGPUParams));

    cmd->SetPipeline(m_WindPipeline);
    cmd->BindDescriptorSet(0, ds, m_WindPipeline);
    // The full profile samples the heightmap through the bindless set; the compat layout has no set 1.
    if (!rs.GetProfile().IsCompat())
        cmd->BindDescriptorSet(1, rs.Textures().BindlessTextureSet(), m_WindPipeline);
    // One invocation per slot of the two draw ranges. The plan kernel writes the group count.
    cmd->DispatchIndirect(buffers->IndirectArgs, offsetof(GrassIndirectBlockGPU, WindGroupCountX));
}

void TerrainGrassRenderFeature::DispatchPlacementBody(
    Rendering::CommandList* cmd,
    Rendering::IDevice* device,
    Engine::Renderer::RenderServices& rs,
    TerrainECS::TerrainRenderFeature& terrainFeature,
    Rendering::ViewId viewId,
    uint32 frameIndex)
{
    // GE_TERRAIN_GRASS_DEBUG: trace where the placement dispatch stops. Each logs once.
    static const bool kDbg = std::getenv("GE_TERRAIN_GRASS_DEBUG") != nullptr;
    auto once = [](bool& flag) { if (flag) return false; flag = true; return true; };

    // Every return below leaves this view's grass wrong for the frame, and each one's stop= trace
    // needs kDbg and fires once per process — so the counters are the only record a shipped editor
    // keeps of a dropped frame. Which side of the FillBuffer a return sits on decides what the
    // frame LOOKS like: before it, the args survive from a full ring ago (stale placement at a
    // healthy count); after it, they are zero (no grass at all).
    using Dropout = TerrainGrassPlacementStats::Dropout;

    if (!m_Initialized || !m_Device)
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        return;
    }
    if (!EnsureComputePipeline(rs))
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place stop=pipeline (compute pipeline not ready)");
        return;
    }

    if (!cmd || !device)
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        return;
    }

    auto* buffers = EnsurePlacementBuffers(viewId, frameIndex);
    if (!buffers)
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place stop=buffers (no placement buffers)");
        return;
    }

    // The slot the plan, the place params and the elision blob were all resolved against, carried
    // from declaration rather than re-read: the bound array has to be the one the budget bound was
    // computed over, or the plan hands out slots against one terrain table while the kernels read
    // another. Extraction runs before declare on the same thread today, so re-reading would give
    // the same answer — carrying it is what keeps that true if it ever stops being.
    const uint32 paramsSlot = buffers->ParamsSlot;
    const uint32 terrainParamsCount = terrainFeature.GetTerrainParamsCount(paramsSlot);
    const uint32 activeGrassCount = terrainFeature.GetTerrainGrassActiveCount(paramsSlot);
    if (terrainParamsCount == 0 || activeGrassCount == 0)
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place stop=counts slot={} params={} active={}",
                              paramsSlot, terrainParamsCount, activeGrassCount);
        return;
    }

    const auto paramsSSBO = terrainFeature.GetTerrainParamsSSBO(paramsSlot);
    if (!paramsSSBO.IsValid())
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place stop=buffers (params SSBO invalid, slot {})",
                              paramsSlot);
        return;
    }

    const GrassPlacementPlan& plan = buffers->Plan;
    if (plan.CellCount == 0)
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::StaleArgs);
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place stop=plan (no cells; density or range is zero)");
        return;
    }

    // The sub-mesh records and the pool size describe the blade mesh and the budget, not the frame,
    // so they are written once per slot and again only when one of them moves.
    EnsureIndirectConstants(*cmd, *buffers);
    // The ring histogram is the one thing the GPU accumulates into rather than writes, so it is the
    // one thing the frame has to clear. Its range is disjoint from the cell array the same dispatch
    // writes, so the two need no ordering against each other.
    cmd->FillBuffer(buffers->CellPlan, 0,
                    static_cast<uint64>(kGrassRingHistogramWords) * sizeof(uint32), 0u);
    // Nothing else needs resetting. Every instance count and every counter in the block is WRITTEN
    // by the plan dispatch rather than accumulated into, so a stale value cannot survive one; the
    // single accumulator left, AcceptedBlades, is zeroed by that same dispatch before the emit adds
    // to it. The barrier below publishes the constants above to the plan.
    cmd->Barrier(Rendering::ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64>(Rendering::PipelineStageMask::Transfer),
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::ResourceAccessMask::TransferWrite),
        static_cast<uint64>(Rendering::ResourceAccessMask::ShaderRead)
            | static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite)));

    // Per-view placement inputs. Written through the persistently-mapped UBO because a staging
    // copy on the transfer queue is not ordered against this frame's graphics-queue compute.
    // Resolved at declaration (EnsurePlacementBuffersForViewRG), because the elision gate
    // compares these exact bytes before deciding whether this pass runs at all.
    const GrassPlaceParamsGPU& place = buffers->Place;
    m_Device->UpdateBuffer(buffers->PlaceParamsUBO, 0, sizeof(place), &place);

    // The draw's copy of the same fit scale, written from the same plan in the same place, so the
    // two stages cannot be given different ideas of where the field ends. Only the scale: the
    // previous endpoint's validity is ResolvePreviousEndpoint's, written also when this pass is elided.
    const float rangeFitScale = place.CameraPos[3] > 0.0f ? place.CameraPos[3] : 1.0f;
    m_Device->UpdateBuffer(buffers->DrawParamsUBO, offsetof(GrassDrawParamsGPU, RangeFitScale), sizeof(rangeFitScale),
                           &rangeFitScale);

    const bool compat = rs.GetProfile().IsCompat();
    auto ds = device->CreateDescriptorSet(m_PlaceSet);
    if (!ds.IsValid())
    {
        m_PlacementStats.RecordDropout(viewId, Dropout::ZeroGrass);
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place stop=descriptorset (CreateDescriptorSet failed)");
        return;
    }

    // The paged terrain's tables and caches (the wide arm; the narrow arm publishes none).
    SurfacePageSource surface{};
    SurfaceBinding surfaceTextures{};
    if (const auto* pages = rs.GetFeature<TerrainECS::TerrainPageFeature>(); pages != nullptr && !compat)
        ReadSurfacePageSource(*pages, terrainFeature, surface, &surfaceTextures);

    device->UpdateStorageBufferBinding(ds, 0, paramsSSBO, 0,
        static_cast<size_t>(terrainParamsCount) * sizeof(Terrain::TerrainGPUParams));
    device->UpdateStorageBufferBinding(ds, 1, buffers->CellPlan, 0, kGrassCellPlanBytes);
    device->UpdateStorageBufferBinding(ds, 2, buffers->Instances, 0,
        static_cast<size_t>(buffers->Capacity) * sizeof(GrassBladeInstanceGPU));
    device->UpdateStorageBufferBinding(ds, 3, buffers->IndirectArgs, 0,
        sizeof(GrassIndirectBlockGPU));
    device->UpdateBufferBinding(ds, 6, buffers->PlaceParamsUBO, 0, sizeof(GrassPlaceParamsGPU));
    if (!compat)
    {
        // Every sampler is written every dispatch (the set is not partially bindable): white where no
        // terrain is paged or the terrain lacks the plane, which the shader then does not read.
        const SurfaceBinding bound =
            EnsureSurfaceBinding(rs.GetFeature<TerrainECS::TerrainPageFeature>(), surface, surfaceTextures, frameIndex);
        device->UpdateBufferBinding(ds, kGrassSurfaceParamsBinding, bound.ParamsUBO, 0, sizeof(GrassSurfaceParamsGPU));
        device->UpdateStorageBufferBinding(ds, kGrassPageTableBinding, bound.Table, bound.TableOffset,
                                           bound.TableBytes);
        const Rendering::TextureHandle white = rs.Textures().GetDefaultWhiteTexture();
        const Rendering::SamplerHandle clamp = rs.Textures().GetSampler(Rendering::SamplerPreset::LinearClamp);
        device->UpdateCombinedImageSamplerBinding(ds, kGrassPageCacheBinding,
                                                  bound.HeightCache.IsValid() ? bound.HeightCache : white, clamp);
        for (uint32 plane = 0; plane < bound.Planes.size(); ++plane)
            device->UpdateCombinedImageSamplerBinding(ds, kGrassSurfacePlaneBinding0 + plane,
                                                      bound.Planes[plane].IsValid() ? bound.Planes[plane] : white,
                                                      clamp);
        // From the params' own slot: a params entry names its materials by absolute table index. The
        // table is created with room for every layer role and zero-filled, so an empty one still
        // binds a record.
        const uint32 materialCount = std::max(1u, terrainFeature.GetTerrainMaterialCount(paramsSlot));
        device->UpdateStorageBufferBinding(ds, kGrassMaterialTableBinding,
                                           terrainFeature.GetTerrainMaterialTableSSBO(paramsSlot), 0,
                                           static_cast<size_t>(materialCount) * sizeof(Terrain::TerrainMaterialRecord));
    }

    if (compat)
    {
        // Named map bindings (the compat profile has no binding arrays). The set is not
        // partially-bindable, so every map is written every dispatch: white where a map is absent,
        // which the shader's existence bits (kTerrainFlagHas*) already treat as unbound.
        const Rendering::TextureHandle white = rs.Textures().GetDefaultWhiteTexture();
        Rendering::TextureHandle maps[kGrassCompatMaps.size()] = {};
        terrainFeature.TryGetUnifiedGrassMaps(maps[0], maps[1], maps[2], &maps[3]);
        for (uint32 i = 0; i < kGrassCompatMaps.size(); ++i)
            device->UpdateImageBinding(ds, kGrassCompatMaps[i].Binding, maps[i].IsValid() ? maps[i] : white);
        device->UpdateSamplerBinding(ds, kGrassCompatMapSamplerBinding,
                                     rs.Textures().GetSampler(Rendering::SamplerPreset::LinearClamp));
    }

    // Compat carries its maps in set 0 (named bindings), so there is no bindless set to bind.
    // Both pipelines share this one set: the plan reads the terrain params and writes the cell
    // ranges, the emit reads those ranges and writes the pool.
    const Rendering::DescriptorSetHandle bindlessSet =
        compat ? Rendering::DescriptorSetHandle{} : rs.Textures().BindlessTextureSet();

    {
        static bool logged = false;
        if (kDbg && once(logged))
            Logger::Log::Info("TerrainGrass.Place DISPATCH cells={} span={} range={} nearDensity={} "
                              "capacity={} planned={}",
                              plan.CellCount, plan.CellSpan, plan.Params.FarRadius,
                              plan.Params.NearDensity, plan.Capacity, plan.PlannedCandidates);
    }
    // One invocation per cell: the frustum test and the terrain footprint walk are per-cell work
    // with nothing to carry between cells, so they run as a grid.
    constexpr uint32 kClassifyWorkgroupSize = 64u;
    cmd->SetPipeline(m_ClassifyPipeline);
    cmd->BindDescriptorSet(0, ds, m_ClassifyPipeline);
    if (bindlessSet.IsValid())
        cmd->BindDescriptorSet(1, bindlessSet, m_ClassifyPipeline);
    cmd->Dispatch((plan.CellCount + kClassifyWorkgroupSize - 1u) / kClassifyWorkgroupSize, 1, 1);
    // The plan reads the histogram and the verdicts the classify just wrote.
    cmd->Barrier(Rendering::ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite),
        static_cast<uint64>(Rendering::ResourceAccessMask::ShaderRead)
            | static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite)));

    // ONE workgroup: a prefix sum over the window has to be carried somewhere, and shared memory is
    // cheaper than another dispatch's worth of round trips through device memory.
    cmd->SetPipeline(m_PlanPipeline);
    cmd->BindDescriptorSet(0, ds, m_PlanPipeline);
    if (bindlessSet.IsValid())
        cmd->BindDescriptorSet(1, bindlessSet, m_PlanPipeline);
    cmd->Dispatch(1, 1, 1);
    // The emit reads every cell range the plan just wrote, and adds to the counter it just zeroed.
    cmd->Barrier(Rendering::ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite),
        static_cast<uint64>(Rendering::ResourceAccessMask::ShaderRead)
            | static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite)));
    // One workgroup per cell of the window: a cell the plan did not admit reads its own plan entry
    // and returns, which is what a frustum-culled cell already cost before.
    cmd->SetPipeline(m_ComputePipeline);
    cmd->BindDescriptorSet(0, ds, m_ComputePipeline);
    if (bindlessSet.IsValid())
        cmd->BindDescriptorSet(1, bindlessSet, m_ComputePipeline);
    cmd->Dispatch(plan.CellCount, 1, 1);
    cmd->Barrier(MakeGrassPlaceReadyBarrier());
}

bool TerrainGrassRenderFeature::ReadSurfacePageSource(const TerrainECS::TerrainPageFeature& pages,
                                                      const TerrainECS::TerrainRenderFeature& terrainFeature,
                                                      SurfacePageSource& source, SurfaceBinding* textures)
{
    source = {};
    const std::optional<TerrainECS::TerrainInstanceInfo> drawn = terrainFeature.GetDrawnTerrain();
    uint64 heightVersion = 0;
    if (!drawn || !pages.CacheTexture().IsValid() ||
        !pages.LatchedTable(drawn->Handle.Index, source.HeightWords, heightVersion))
        return false;
    source.Terrain = drawn->Handle.Index;
    source.Generation = drawn->Handle.Generation;
    source.DeviceEpoch = pages.DeviceEpoch();
    source.WorldOriginXZ = Mathematics::Vector2(drawn->Corner.Float32X(), drawn->Corner.Float32Z());
    source.WorldSizeXZ = Mathematics::Vector2(drawn->SizeX, drawn->SizeZ);
    if (textures != nullptr)
        textures->HeightCache = pages.CacheTexture();
    // The planes the terrain fragment reads: none unless the splat and the normal are both there
    // (CBTRenderFeature::PagedSurfacePlanes).
    constexpr std::array<uint32, 4> kPlaneBits = {
        CBTTerrain::kCBTSurfacePlaneSplat, CBTTerrain::kCBTSurfacePlaneNormal, CBTTerrain::kCBTSurfacePlaneGrass,
        CBTTerrain::kCBTSurfacePlaneColor};
    constexpr uint32 kRequired = CBTTerrain::kCBTSurfacePlaneSplat | CBTTerrain::kCBTSurfacePlaneNormal;
    static_assert(kPlaneBits.size() == TerrainECS::kSurfacePlanes.size());
    std::span<const uint32> surfaceWords;
    uint64 surfaceVersion = 0;
    if (!pages.LatchedSurfaceTable(drawn->Handle.Index, surfaceWords, surfaceVersion))
        return true;
    uint32 planes = 0;
    std::array<Rendering::TextureHandle, 4> planeTextures{};
    for (std::size_t plane = 0; plane < kPlaneBits.size(); ++plane)
    {
        planeTextures[plane] = pages.SurfacePlaneTexture(drawn->Handle.Index, TerrainECS::kSurfacePlanes[plane]);
        if (planeTextures[plane].IsValid())
            planes |= kPlaneBits[plane];
    }
    if ((planes & kRequired) != kRequired)
        return true;
    source.SurfaceWords = surfaceWords;
    source.SurfacePlanes = planes;
    if (textures != nullptr)
        textures->Planes = planeTextures;
    return true;
}

TerrainGrassRenderFeature::SurfaceBinding
TerrainGrassRenderFeature::EnsureSurfaceBinding(TerrainECS::TerrainPageFeature* pages, const SurfacePageSource& source,
                                                const SurfaceBinding& textures, uint32 frameIndex)
{
    SurfaceBinding out{};
    out.ParamsUBO = m_SurfaceParamsUBO[frameIndex];
    out.Table = m_DefaultPageTable;
    out.TableBytes = sizeof(uint32);

    const GrassSurfaceParamsGPU params = BuildSurfaceParams(source);
    const bool paged = pages != nullptr && params.PagedTerrainRow != kGrassNoPagedTerrain;
    if (paged)
    {
        const TerrainECS::TerrainPageTableRing::Slot ring = pages->BindTableRing(source.Terrain, source.Generation);
        assert(ring.Buffer.IsValid() && "LatchedTable answers true only for tables that the ring holds");
        out.Table = ring.Buffer;
        out.TableOffset = ring.Offset;
        out.TableBytes = ring.Bytes;
        out.HeightCache = textures.HeightCache;
        out.Planes = textures.Planes;
    }
    const GrassSurfaceParamsGPU written = paged ? params : GrassSurfaceParamsGPU{};
    if (out.ParamsUBO.IsValid())
        m_Device->UpdateBuffer(out.ParamsUBO, 0, sizeof(written), &written);
    return out;
}

void TerrainGrassRenderFeature::EnsureBladeMesh(const TerrainECS::TerrainRenderFeature& terrainFeature, uint32 paramsSlot)
{
    const uint32 bladeSegments = std::clamp(terrainFeature.GetTerrainGrassMaxBladeSegments(paramsSlot),
        Components::kMinTerrainGrassBladeSegments, Components::kMaxTerrainGrassBladeSegments);
    if (bladeSegments != m_BladeSegments || !m_BladeVB.IsValid() || !m_BladeIB.IsValid())
        CreateBladeMesh(bladeSegments);

    const auto lodSegments = BladeLodSegments(m_BladeSegments);
    // GrassBladeHalfWidth is zero at the tip, even with the pixel floor, so the last triangle
    // joins two coincident vertices. A single active card row sets MinBladeWidth to zero and
    // needs the full quad. Keep the shared buffers intact when the draw ranges change.
    const auto summary = terrainFeature.GetTerrainGrassPlacementSummary(paramsSlot);
    const uint32 omittedIndices = summary.MinBladeWidth > 0.0f ? 3u : 0u;
    for (uint32 lod = 0; lod < kGrassLodCount; ++lod)
        m_BladeLods[lod].IndexCount = lodSegments[lod] * 6u - omittedIndices;
}

void TerrainGrassRenderFeature::CreateBladeMesh(uint32 bladeSegments)
{
    if (!m_Device)
        return;

    bladeSegments = std::clamp(bladeSegments,
        Components::kMinTerrainGrassBladeSegments,
        Components::kMaxTerrainGrassBladeSegments);

    if (m_BladeVB.IsValid())
        m_Device->DestroyBuffer(m_BladeVB);
    if (m_BladeIB.IsValid())
        m_Device->DestroyBuffer(m_BladeIB);
    m_BladeVB = {};
    m_BladeIB = {};
    m_BladeLods = {};
    m_BladeSegments = 0;

    const auto lodSegments = BladeLodSegments(bladeSegments);
    std::vector<BladeVertex> vertices;
    std::vector<uint32> indices;
    for (uint32 lod = 0; lod < kGrassLodCount; ++lod)
    {
        const uint32 segments = lodSegments[lod];
        BladeLodMesh& mesh = m_BladeLods[lod];
        mesh.VertexOffset = static_cast<int32>(vertices.size());
        mesh.FirstIndex = static_cast<uint32>(indices.size());
        mesh.IndexCount = segments * 6u;

        // Rows crowd toward the tip, where the droop bends the leaf (GrassBladeRowHeight).
        for (uint32 row = 0; row <= segments; ++row)
        {
            const float t = GrassBladeRowHeight(row, segments);
            vertices.push_back(BladeVertex{-1.0f, t});
            vertices.push_back(BladeVertex{ 1.0f, t});
        }
        // Indices are LOD-local; the draw record's vertexOffset rebases them into the shared VB.
        for (uint32 row = 0; row < segments; ++row)
        {
            const uint32 l0 = row * 2 + 0;
            const uint32 r0 = row * 2 + 1;
            const uint32 l1 = (row + 1) * 2 + 0;
            const uint32 r1 = (row + 1) * 2 + 1;
            indices.push_back(l0);
            indices.push_back(r0);
            indices.push_back(l1);
            indices.push_back(r0);
            indices.push_back(r1);
            indices.push_back(l1);
        }
    }

    m_BladeVB = Rendering::CreateVertexBuffer(m_Device, vertices.data(),
        vertices.size() * sizeof(BladeVertex), "TerrainGrass_BladeVB");
    m_BladeIB = Rendering::CreateIndexBuffer(m_Device, indices.data(),
        indices.size() * sizeof(uint32), "TerrainGrass_BladeIB");
    m_BladeSegments = bladeSegments;
}

void TerrainGrassRenderFeature::DeferBufferDestroy(Rendering::BufferHandle buf)
{
    if (!buf.IsValid())
        return;
    m_DeferredDestroys.push_back({buf, m_MonotonicFrame});
}

void TerrainGrassRenderFeature::FlushDeferredDestroys()
{
    if (!m_Device)
        return;
    // Advance the retirement clock once per REAL frame: this is called from
    // both arms' per-view entry points, and multi-view frames must not
    // shrink the in-flight window below FramesInFlight. The device frame
    // index cycles, so detect change and count on our own monotonic clock.
    const uint32 deviceFrame = m_Device->GetFrameIndex();
    if (deviceFrame == m_LastFlushDeviceFrame)
        return; // same frame: this flush already ran
    m_LastFlushDeviceFrame = deviceFrame;
    // RETIRE CONDITION: a deferred buffer's last possible GPU read is the
    // frame that deferred it (growth swaps the slot the SAME frame, so no
    // later frame ever binds the old handle). It is safe to call
    // DestroyBuffer once that frame's submission completes — i.e. after
    // FramesInFlight real frames; one extra frame absorbs the declaration-
    // vs-submission gap. The device-frame-keyed clock above guarantees
    // these are REAL frames. DestroyBuffer itself is additionally
    // timeline-deferred by the device, so this ring is belt-and-braces,
    // not the sole safety mechanism.
    constexpr uint32 kRetireAfterFrames = Rendering::IDevice::kMaxSupportedFramesInFlight + 1;
    ++m_MonotonicFrame;
    auto it = m_DeferredDestroys.begin();
    while (it != m_DeferredDestroys.end())
    {
        if (m_MonotonicFrame - it->FrameRetired >= kRetireAfterFrames)
        {
            if (it->Buffer.IsValid())
                m_Device->DestroyBuffer(it->Buffer);
            it = m_DeferredDestroys.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void TerrainGrassRenderFeature::DestroyGpuResources()
{
    if (!m_Device)
        return;

    for (auto& d : m_DeferredDestroys)
    {
        if (d.Buffer.IsValid())
            m_Device->DestroyBuffer(d.Buffer);
    }
    m_DeferredDestroys.clear();

    if (m_BladeVB.IsValid())
        m_Device->DestroyBuffer(m_BladeVB);
    if (m_BladeIB.IsValid())
        m_Device->DestroyBuffer(m_BladeIB);

    m_BladeVB = {};
    m_BladeIB = {};
    m_BladeLods = {};

    for (auto& ubo : m_SurfaceParamsUBO)
    {
        if (ubo.IsValid())
            m_Device->DestroyBuffer(ubo);
        ubo = {};
    }
    if (m_DefaultPageTable.IsValid())
        m_Device->DestroyBuffer(m_DefaultPageTable);
    m_DefaultPageTable = {};

    m_PlacementStats.Destroy(m_Device);
}

void TerrainGrassRenderFeature::OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                                                   const Rendering::IDevice::GpuSyncToken& token)
{
    m_PlacementStats.OnFrameSubmitted(frame, token);
}

void TerrainGrassRenderFeature::OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame)
{
    m_PlacementStats.OnFrameStreamRetired(frame);
}

// The rebuild freed every buffer and concrete pipeline the grass holds: forget them, never destroy them. The gates
// clear, so the node's next declare runs Initialize and the lazy paths make the rest; the interned ids survive. Each
// placement slot is reset whole, as EnsurePlacementBuffers resets it: its fast path reads IsValid() alone.
void TerrainGrassRenderFeature::OnDeviceRebuilt(Rendering::IDevice* device)
{
    if (!device)
        return;
    m_PlacementStats.OnDeviceRebuilt(device);
    m_Initialized = false;
    m_BladeVB = {};
    m_BladeIB = {};
    m_BladeLods = {};
    m_BladeSegments = 0;
    for (Rendering::BufferHandle& ubo : m_SurfaceParamsUBO)
        ubo = {};
    m_DefaultPageTable = {};
    m_ClassifyPipeline = {};
    m_PlanPipeline = {};
    m_ComputePipeline = {};
    m_WindPipeline = {};
    m_ComputePipelineAttempted = false;
    for (auto& [viewId, scratch] : m_PlacementScratch)
    {
        for (PlacementBuffers& buffers : scratch.Frames)
            buffers = {};
    }
    m_DeferredDestroys.clear();
}

} // namespace GameEngine::TerrainGrass
