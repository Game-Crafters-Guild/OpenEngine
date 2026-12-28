#pragma once

#include "Engine/Rendering/IRenderFeature.h"
#include "CBTTerrain/HeightChangeCells.h"
#include "CBTTerrain/HeightChangeSets.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/GrassWindVolumeRing.h"
#include "TerrainECS/TerrainCorner.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainMaterialLibraryCache.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/DeviceFrameCounter.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/RenderGraph/RGTypes.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace GameEngine::Rendering
{
class IDevice;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::TerrainECS
{

class GpuSplatBakePasses;

// Cached terrain instance data extracted by TerrainExtractionSystem and consumed by
// the CBT renderer (via GetActiveTerrains): world bounds, height scale, and the
// heightmap/splatmap/normalmap bindless indices CBT + grass sample.
struct TerrainInstanceInfo
{
    // The footprint corner (lattice sample (0, 0)): the exact corner and the 32-bit corner.
    TerrainCorner Corner;
    float32 WorldOriginY;
    // The lattice's extent: a tiled terrain's covers whole tiles, past its authored size.
    float32 SizeX;
    float32 SizeZ;
    // The authored size (Terrain::SizeX/Z): the terrain draws, casts and answers inside it.
    float32 AuthoredSizeX = 0.0f;
    float32 AuthoredSizeZ = 0.0f;
    float32 HeightScale;
    // The world heights the terrain's samples span (SurfaceHeightQuery::HeightRange). A lowered
    // terrain reaches below WorldOriginY, a raised one above WorldOriginY + HeightScale.
    float32 WorldMinY = 0.0f;
    float32 WorldMaxY = 0.0f;
    // TerrainGrass.FarThinning, clamped to [0, 1]; 1 when the terrain has no grass.
    float32 GrassFarThinning = 1.0f;
    float32 LODRangeScale;
    uint32 LODLevels;
    float32 MaterialTiling = 10.0f;
    TerrainHandle Handle;
    Rendering::TextureHandle HeightmapTexture; // cached from UploadHeightmap
    uint32 HeightmapBindlessIndex = 0;         // bindless descriptor index for current frame (0 = not registered)
    Rendering::TextureHandle SplatmapTexture;  // cached from UploadSplatmap
    uint32 SplatmapBindlessIndex = 0;          // bindless descriptor index (0 = not registered)
    uint32 NormalmapBindlessIndex = 0;         // bindless descriptor index for R16G16_FLOAT normal map

    bool IsTiled = false;
    // Terrain.CastShadows: whether the terrain shadows the directional light (its clearance map).
    bool CastShadows = true;
    // Terrain.RenderLayers: a view draws the terrain when its layers share one with these.
    Rendering::RenderLayerMask RenderLayers;

    // Phase E resident-window atlas (design §3). When AtlasBacked, the CBT height sample
    // resolves terrain UV -> tile -> slot through AtlasRows + AtlasHeightTexture instead of
    // sampling a unified heightmap (HeightmapBindlessIndex is 0 for these — no unified
    // texture is created, which is what removes the 8193/axis cap). The geometry mirrors the
    // AtlasGeometry the extraction system packed the slots with.
    bool AtlasBacked = false;
    Rendering::TextureHandle AtlasHeightTexture;
    Rendering::TextureHandle AtlasCoarseTexture; // out-of-window fallback field
    uint32 AtlasCoarseDim = 0;
    // Quality-sweep slice 1: the surface samples splat/normal per-pixel through the atlas resolve
    // via these bindless indices (0 = unregistered). Resident tiles tap AtlasSplat/AtlasNormal at
    // the resolved slot UV; out-of-window tiles tap AtlasSplatCoarse/AtlasNormalCoarse at terrain UV.
    uint32 AtlasSplatBindlessIndex = 0;
    uint32 AtlasNormalBindlessIndex = 0;
    uint32 AtlasSplatCoarseBindlessIndex = 0;
    uint32 AtlasNormalCoarseBindlessIndex = 0;
    // Grass placement samples the atlas height (R32F) + coarse-height fields BINDLESS (via the
    // same GE_BTEX path CBT's compute binds directly at binding 18): the grass compute has no
    // fixed sampler-ring binding, so height rides the bindless set exactly like splat/normal.
    uint32 AtlasHeightBindlessIndex = 0;
    uint32 AtlasCoarseBindlessIndex = 0;
    bool GrassRegionsActive = false;
    uint32 AtlasGrassBindlessIndex = 0;
    uint32 AtlasGrassCoarseBindlessIndex = 0;
    // The regional grass control field as extraction resolved it this tick. The bindless
    // index is the unified map's (0 on an atlas terrain, which reads the two above), and
    // SuppressedPlacement is the admission gate having refused to place grass because a
    // required field was not yet uploaded and published. Diagnostics only: the placement
    // path reads none of these, and without them "is the region live?" has no answer
    // short of a screenshot.
    uint32 GrassControlBindlessIndex = 0;
    bool GrassControlsSuppressedPlacement = false;
    // The colour map's bindless indices: the unified map (TerrainGPUParams::ColorMapBindless), or
    // the atlas map and its coarse map on an atlas-backed terrain. 0 = no map bound.
    uint32 ColorMapBindlessIndex = 0;
    uint32 AtlasColorBindlessIndex = 0;
    uint32 AtlasColorCoarseBindlessIndex = 0;
    uint32 AtlasDim = 0;
    uint32 AtlasSlotStride = 0;
    uint32 AtlasSlotsPerRow = 0;
    uint32 AtlasTileRes = 0;
    uint32 AtlasTilesPerAxisX = 0;
    uint32 AtlasTilesPerAxisZ = 0;
    uint64 AtlasTableVersion = 0;     // bumps on any slot (re)assignment (indirection upload gate)
    // Indirection table snapshot as opaque 16-B TileAtlasSlot rows (kept as bytes so this
    // widely-included header does not pull in TerrainAtlas.h). AtlasRowCount rows; the CBT
    // render feature uploads them verbatim to the indirection SSBO ring.
    std::vector<uint8_t> AtlasRowBytes;
    uint32 AtlasRowCount = 0;

    uint32 PatchGridSize = 32;
    bool MorphRangesComputed = false;
    float32 VisRanges[Terrain::kMaxLODLevels] = {};
    float32 MorphStart[Terrain::kMaxLODLevels] = {};
    float32 MorphEnd[Terrain::kMaxLODLevels] = {};
};

// The per-terrain maps the bake composes on the CPU and the extraction uploads beside the splat:
// the grass control field (RG8: height, density) and the colour map (RGBA8, sRGB-encoded
// premultiplied colour and a linear weight; TerrainColorMap.h).
enum class TerrainField : uint8 { GrassControl, Color, Count };

// Where a field lives on the GPU: one map on the terrain's unified lattice, or, for an
// atlas-backed terrain, the resident atlas (the splat's slot geometry) and the coarse map the
// surface reads out of the resident window.
enum class TerrainFieldMap : uint8 { Unified, Atlas, Coarse };

// The height textures the CBT renderer samples: the unified heightmap, or the resident atlas and
// its out-of-window coarse field for an atlas-backed terrain.
enum class TerrainCbtHeightTexture : uint8 { Heightmap, AtlasHeight, AtlasCoarse };

// Owns the GPU-side terrain textures + params SSBO the CBT renderer and grass consume.
// Created via RenderServices::EnsureFeature<TerrainRenderFeature>(). Renderer-agnostic:
// the CDLOD render core was deleted at the CBT cutover; this feature keeps the shared
// heightmap/normalmap/splatmap uploads, the per-terrain params SSBO, and the extracted
// ActiveTerrains list.
class TerrainRenderFeature : public Engine::Renderer::IRenderFeature
{
public:
    TerrainRenderFeature();
    ~TerrainRenderFeature() override;

    bool Initialize(Rendering::IDevice* device);
    bool IsInitialized() const { return m_Initialized; }

    // Release GPU heightmap/splatmap/normalmap resources for a terrain handle.
    void ReleaseTerrainResources(TerrainHandle handle);

    // After an in-place device rebuild every texture, view, bindless slot, buffer, sampler and
    // pipeline this feature holds died with the old device. Forgets them without destroying them
    // (a stale handle could name a new resource), recreates the samplers and material tables
    // Initialize makes, and advances GetDeviceResourceEpoch so the extraction uploads every
    // terrain again from the terrain service's CPU data.
    void OnDeviceRebuilt(Rendering::IDevice* device) override;
    // Advances once per device rebuild (OnDeviceRebuilt). The extraction compares it with the
    // value it last restored for and, on a change, re-uploads every terrain's heights, surface
    // maps and grass fields from the CPU state the terrain service holds.
    uint64 GetDeviceResourceEpoch() const { return m_DeviceResourceEpoch.load(std::memory_order_acquire); }

    // Advanced by every ReleaseTerrainResources call and by a device rebuild — the "a terrain texture set was retired"
    // signal an in-place re-provision (SamplesPerMeter/size edit) raises. The CBT renderer samples
    // the unified heightmap through its OWN descriptor ring (a path bindless-slot invalidation does
    // not cover), so it polls this each frame and, on a bump, deterministically drops the retired
    // views from every ring element BEFORE this feature's frames-in-flight quarantine frees the
    // image. Cross-thread (extraction bumps, render reads); the value only needs to differ across
    // frames, so relaxed load/acquire is sufficient.
    uint64 GetTerrainTextureRetireGeneration() const
    {
        return m_TerrainTextureRetireGeneration.load(std::memory_order_acquire);
    }
    // The GetTerrainTextureRetireGeneration value the ReleaseTerrainResources call that last retired
    // the terrain at `handleIndex` advanced it to, or 0 if that index was never retired. Tells a
    // consumer that draws one terrain a retire of that terrain from a retire of any other.
    uint64 GetTerrainRetireGeneration(uint32 handleIndex) const;

    // Monotonic count of every change to the terrain TEXTURE content (height, splat, normal and colour,
    // unified or atlas) and of every texture retirement, bumped where the write is QUEUED: a reader during
    // this frame's declare sees the change its flush applies. Grass placement and reflection probes read it.
    //
    // That content has no CPU-side bytes to compare, so the count stands in for them. It is conservative:
    // a queued upload bumps it whether or not the texels differ. The CBT tree's split and merge for the
    // camera write no terrain texture and do not move it.
    uint64_t ContentVersion() const override { return m_ContentVersion.load(std::memory_order_acquire); }

    // The terrain params array and the material table published with it, as last uploaded, for a
    // caller that must compare content rather than trust a version. Both are copied under one lock,
    // so they always come from the same upload. Fills the caller's buffers rather than returning,
    // so a per-frame caller can hoist them instead of allocating; empty when nothing has been
    // uploaded yet.
    void CopyLastTerrainParamsAndMaterialBytes(std::vector<uint8>& params, std::vector<uint8>& materials) const;

    // ---- Per-terrain GPU heightmap textures ----

    // Destination row band for a partial texture upload (full-width horizontal band).
    // RowCount == 0 means "upload the whole texture".
    struct UploadBand
    {
        uint32 DstRow = 0;
        uint32 RowCount = 0;
    };

    void UploadHeightmap(TerrainHandle handle,
                         const float32* samples, uint32 width, uint32 height);
    void UploadHeightmap(TerrainHandle handle,
                         const float32* samples, uint32 width, uint32 height,
                         const UploadBand& band);

    Rendering::TextureHandle GetHeightmapTexture(TerrainHandle handle) const;
    // The first active NON-atlas terrain's unified source maps, for consumers that bind them as
    // named textures (the compat grass placement; bindless targets read per-terrain indices
    // instead). Single-terrain shape. Returns false when
    // no non-atlas terrain is active; individual handles may still be invalid.
    bool TryGetUnifiedGrassMaps(Rendering::TextureHandle& height, Rendering::TextureHandle& normal,
                                Rendering::TextureHandle& splat, Rendering::TextureHandle* controls = nullptr) const;
    Rendering::SamplerHandle GetHeightmapSampler() const { return m_HeightmapSampler; }
    // The shared REPEAT sampler the compat profile binds for the layer maps (see CreateSamplers).
    Rendering::SamplerHandle GetLayerSampler() const { return m_LayerSampler; }
    uint32 GetHeightmapBindlessIndex(TerrainHandle handle) const;
    // Publishes the texture's global bindless slot — immediately when FlushPendingUploads has
    // recorded its GPU-side initialization OR is certain to record it this frame ahead of every
    // consumer, and not at all while neither holds (see RegisterBindless). Idempotent, and
    // designed to be re-called every frame: a registration refused because nothing is draining
    // the upload queue succeeds on the first frame after something does.
    void RegisterHeightmapBindless(TerrainHandle handle,
                                   Engine::Renderer::RenderServices& rs);

    // ---- Per-terrain GPU splatmap textures (RGBA8: 4 material layer weights) ----

    void UploadSplatmap(TerrainHandle handle,
                        const uint8* rgba8Data, uint32 width, uint32 height);
    void UploadSplatmap(TerrainHandle handle,
                        const uint8* rgba8Data, uint32 width, uint32 height,
                        const UploadBand& band);
    Rendering::TextureHandle GetSplatmapTexture(TerrainHandle handle) const;
    uint32 GetSplatmapBindlessIndex(TerrainHandle handle) const;
    void RegisterSplatmapBindless(TerrainHandle handle,
                                  Engine::Renderer::RenderServices& rs);

    // ---- Per-terrain GPU normal maps (R16G16_FLOAT: the slope dh/dx, dh/dz) ----

    void UploadNormalmap(TerrainHandle handle,
                         const uint8* rg8Data, uint32 width, uint32 height);
    void UploadNormalmap(TerrainHandle handle,
                         const uint8* rg8Data, uint32 width, uint32 height,
                         const UploadBand& band);
    uint32 GetNormalmapBindlessIndex(TerrainHandle handle) const;
    void RegisterNormalmapBindless(TerrainHandle handle,
                                   Engine::Renderer::RenderServices& rs);

    // ---- Unified tiled-terrain textures (C8) ----
    //
    // A tiled terrain renders through ONE unified heightmap/splatmap/normalmap
    // sized to the full terrain, keyed by its global GPU handle. Per-tile bakes
    // patch sub-rects via the graphics-queue band path (FlushPendingUploads) —
    // no transfer-queue uploads, so the transfer-queue barrier hazard is gone.
    // CBT and the surface sample it exactly like a single (untiled) terrain, so
    // the renderer stays completely tile-unaware.

    // Create/resize the unified textures to (width,height) and zero-initialize
    // them (a full discard upload, so subsequent region patches preserve). All
    // three share one resolution. Idempotent when already at the requested size.
    // Returns true only on a frame that (re)created the set — the caller re-marks
    // every resident tile dirty so the whole texture refills that frame. A
    // re-provision's VRAM staging barrier otherwise withholds the set for several
    // frames while tiles integrate; those uploads are dropped (no texture yet) but
    // the tiles are still cleared, so they never re-upload and freeze at the fresh
    // texture's zero-cleared content. Returns false while the set is withheld (or on
    // allocation failure): the caller must keep the tiles dirty and retry next frame.
    bool EnsureUnifiedTiledTextures(TerrainHandle handle, uint32 width, uint32 height);

    // Patch a tile's srcW*srcH block into the unified textures at destination
    // texel origin (dstX,dstY), preserving the rest (content-preserving copy).
    // No-op when the unified texture is missing or the rect exceeds it.
    void UploadHeightmapRegion(TerrainHandle handle, const float32* src,
                               uint32 srcW, uint32 srcH, uint32 dstX, uint32 dstY);
    void UploadSplatmapRegion(TerrainHandle handle, const uint8* src,
                              uint32 srcW, uint32 srcH, uint32 dstX, uint32 dstY);
    void UploadNormalmapRegion(TerrainHandle handle, const uint8* src,
                               uint32 srcW, uint32 srcH, uint32 dstX, uint32 dstY);

    // ---- Phase E resident-window atlas height texture (past the 8193 unified cap) ----
    //
    // One square R32_FLOAT atlas per tiled terrain, sized to the slot grid (AtlasDim^2),
    // NOT the world. The CBT compute binds it directly (binding 18) — never bindless — so
    // VertexEval resolves terrain UV -> tile -> slot -> atlas texel (design §3). A resident
    // tile's pre-packed slot block (apron + edge/corner ownership already applied CPU-side,
    // PackTileHeightIntoSlot) is uploaded via the same graphics-queue region path as the
    // unified textures (no transfer queue — C8). This scales to any world size: only the
    // window is resident, so a 50 km terrain fits the same fixed VRAM as an 8 km one.

    // Create/resize the atlas to atlasDim^2 and GPU-zero it (idempotent when already sized).
    void EnsureAtlasHeightTexture(TerrainHandle handle, uint32 atlasDim);
    // Patch one slot's slotStride^2 pre-packed block at atlas texel origin (dstX,dstY).
    void UploadAtlasHeightSlot(TerrainHandle handle, const float32* slotData,
                               uint32 slotStride, uint32 dstX, uint32 dstY);
    // Region variant: patch only a regionW*regionH sub-rect of a slot (a brush dab), content-
    // preserving, at absolute atlas texel origin (dstX,dstY). `data` is tightly-packed R32F bytes
    // (PackTileEditRegionIntoSlot). This is what makes a 16-texel edit cost a 16-texel upload
    // instead of a whole-slot (slotStride^2) re-upload.
    void UploadAtlasHeightSlotRegion(TerrainHandle handle, const uint8* data,
                                     uint32 regionW, uint32 regionH, uint32 dstX, uint32 dstY);
    // The layer-material textures a profile with no binding arrays binds by name. Only the first
    // two role slots: cbt_surface's compat arm clamps the layer ordinal to two bound layers and
    // wraps 2-3 onto the last, so these are the only ones a shader can address there. Role slot r
    // is a fixed per-terrain mapping (params.LayerRole[r]), which is what makes them bindable at
    // all — the blend ordinal is the role slot, not a per-pixel choice.
    struct CompatLayerTextures
    {
        Rendering::TextureHandle Albedo[2];
        Rendering::TextureHandle Normal[2];
        Rendering::TextureHandle Orm[2];
        // The blade's own maps. They ride here rather than on the grass feature because this is
        // where the extraction system already resolves terrain-adjacent texture GUIDs, and the
        // grass surface reads them from the same set the ground layers come from.
        Rendering::TextureHandle GrassAlbedo;
        Rendering::TextureHandle GrassAlpha;
        Rendering::TextureHandle GrassNormal;
    };
    void SetCompatLayerTextures(const CompatLayerTextures& textures);
    void SetCompatGrassTextures(Rendering::TextureHandle albedo, Rendering::TextureHandle alpha,
                                Rendering::TextureHandle normal);
    CompatLayerTextures GetCompatLayerTextures() const;

    // The maps a profile with no binding arrays binds by name rather than by bindless index.
    Rendering::TextureHandle GetNormalmapTexture(TerrainHandle handle) const;
    Rendering::TextureHandle GetAtlasNormalTexture(TerrainHandle handle) const;
    Rendering::TextureHandle GetAtlasNormalCoarseTexture(TerrainHandle handle) const;
    Rendering::TextureHandle GetAtlasSplatTexture(TerrainHandle handle) const;
    Rendering::TextureHandle GetAtlasSplatCoarseTexture(TerrainHandle handle) const;

    // The per-terrain coarse height field (design §8 Risk 3): a small square R32F downsample
    // of the whole terrain an out-of-window tile resolves to. Whole-texture upload (it is tiny),
    // done only when its content changed (extraction gates on a version).
    void EnsureAtlasCoarseTexture(TerrainHandle handle, uint32 coarseDim);
    void UploadAtlasCoarse(TerrainHandle handle, const float32* data, uint32 coarseDim);
    // Marks a tile's terrain-UV footprint in the TexelCells of the terrain's height changes when the atlas arm changes
    // its slot, its residency row or the coarse field: the height the bisectors sample changed. The unified texture's
    // readers do not run on the atlas arm. Safe from any thread: takes m_Mutex.
    void MarkHeightChangeUV(TerrainHandle handle, float32 minU, float32 minV,
                            float32 maxU, float32 maxV);
    // Adds a terrain's changed height pages (TerrainPages::HeightChanges) to the page cells of its height changes.
    // Safe from any thread: takes m_Mutex.
    void AccumulateHeightChanges(TerrainHandle handle, const CBTTerrain::HeightChangeCells& cells);

    // ---- Phase E atlas splat + normal surface sources (quality-sweep slice 1) ----
    //
    // Splat (RGBA8, 4 layer weights) and normal (R16G16_FLOAT, the slope dh/dx, dh/dz) ride the SAME slot
    // geometry / apron / edge ownership as the height atlas (AtlasDim^2), packed CPU-side by the
    // multi-component PackTileComponentsIntoSlot. Unlike the compute-bound height atlas, these are
    // sampled PER-PIXEL by the surface fragment, so they are registered BINDLESS (GE_BTEX) exactly
    // like the per-terrain splatmap/normalmap; the surface resolves terrain UV -> slot UV and taps
    // them there, or the coarse field below out of the resident window.
    void EnsureAtlasSplatTexture(TerrainHandle handle, uint32 atlasDim);
    void UploadAtlasSplatSlot(TerrainHandle handle, const uint8* rgba8Data,
                              uint32 slotStride, uint32 dstX, uint32 dstY);
    // Region variant (see UploadAtlasHeightSlotRegion): patch a RGBA8 sub-rect of a slot.
    void UploadAtlasSplatSlotRegion(TerrainHandle handle, const uint8* data,
                                    uint32 regionW, uint32 regionH, uint32 dstX, uint32 dstY);
    void EnsureAtlasNormalTexture(TerrainHandle handle, uint32 atlasDim);
    void UploadAtlasNormalSlot(TerrainHandle handle, const uint8* rg16Data,
                               uint32 slotStride, uint32 dstX, uint32 dstY);
    // Region variant (see UploadAtlasHeightSlotRegion): patch a R16G16F sub-rect of a slot.
    void UploadAtlasNormalSlotRegion(TerrainHandle handle, const uint8* data,
                                     uint32 regionW, uint32 regionH, uint32 dstX, uint32 dstY);
    // Out-of-window coarse splat (RGBA8) + normal (R16G16_FLOAT) fields — the frontier fallback,
    // continuous with resident content (design §8 Risk 3). Whole-texture uploads (tiny).
    void EnsureAtlasSplatCoarseTexture(TerrainHandle handle, uint32 coarseDim);
    void UploadAtlasSplatCoarse(TerrainHandle handle, const uint8* rgba8Data, uint32 coarseDim);
    void EnsureAtlasNormalCoarseTexture(TerrainHandle handle, uint32 coarseDim);
    void UploadAtlasNormalCoarse(TerrainHandle handle, const uint8* rg16Data, uint32 coarseDim);
    // Register all four atlas surface textures with the global bindless set (once-only per
    // (re)creation) and read their GE_BTEX indices (0 = unregistered). The surface reads these
    // from CBTSurfaceParams: resident slot taps use atlas splat/normal, out-of-window taps use coarse.
    // Also registers the atlas HEIGHT + coarse-height (R32F) textures bindless — grass samples
    // those (not just splat/normal), and the compute has no fixed sampler-ring binding for them.
    void RegisterAtlasSurfaceBindless(TerrainHandle handle, Engine::Renderer::RenderServices& rs);
    uint32 GetAtlasSplatBindlessIndex(TerrainHandle handle) const;
    uint32 GetAtlasNormalBindlessIndex(TerrainHandle handle) const;
    uint32 GetAtlasSplatCoarseBindlessIndex(TerrainHandle handle) const;
    uint32 GetAtlasNormalCoarseBindlessIndex(TerrainHandle handle) const;
    uint32 GetAtlasHeightBindlessIndex(TerrainHandle handle) const;
    uint32 GetAtlasCoarseBindlessIndex(TerrainHandle handle) const;

    // The optional field textures (TerrainField): created on first use, patched through
    // TerrainUpload; publication follows the existing initialization gate. A grass control
    // texel is 2 bytes, a colour texel 4 (its rgb is sRGB-encoded; the image decodes it).
    bool EnsureFieldTexture(TerrainField field, TerrainHandle handle, TerrainFieldMap map, uint32 width,
                            uint32 height);
    bool UploadField(TerrainField field, TerrainHandle handle, TerrainFieldMap map, const uint8* data,
                     uint32 width, uint32 height, uint32 dstX = 0, uint32 dstY = 0);
    Rendering::TextureHandle GetFieldTexture(TerrainField field, TerrainHandle handle, TerrainFieldMap map) const;
    uint32 GetFieldBindlessIndex(TerrainField field, TerrainHandle handle, TerrainFieldMap map) const;
    void RegisterFieldsBindless(TerrainHandle handle, Engine::Renderer::RenderServices& rs);
    bool FieldCanBeSampled(TerrainField field, TerrainHandle handle, TerrainFieldMap map) const;
    // A height texture the CBT renderer samples, once its zero-clear or first whole-texture copy
    // has been recorded; invalid until then. The CBT renderer binds these raw handles through its
    // own descriptor ring, which carries no render-graph edge from the upload pass, so a texture
    // published in the frame its initializer is queued is sampled ahead of it: undefined contents,
    // and an undefined layout for the atlas textures (the heightmap is created in ShaderResource).
    // Every height texture published to the CBT renderer goes through this getter.
    Rendering::TextureHandle GetInitializedCbtHeightTexture(TerrainHandle handle, TerrainCbtHeightTexture source) const;
    void ReleaseFieldResources(TerrainField field, TerrainHandle handle);

    // ---- Unified-texture height dirty-region accumulator (CBT streaming re-eval) ----
    //
    // Every UploadHeightmapRegion unions its patched sub-rect (in UV [0,1], from the
    // unified texture dims) into a per-terrain dirty AABB and bumps a monotonic version.
    // CBTUpdateSystem drains this each frame into Classify's dirty rect so the CBT
    // bisectors overlapping a streamed / re-baked tile are flagged MODIFIED and VertexEval
    // re-samples their now-current heights. Without it the quiescence gate freezes those
    // bisectors' cached corners at whatever the texture held when they were last
    // split / merged / edited — the permanent floating-shard / sky-hole corruption. Height
    // only: gVertex caches geometry, which VertexEval writes from the height texture;
    // normals / splat are sampled fresh per-pixel every frame (no per-bisector cache), so
    // their re-uploads reach the screen without a reclassify.

    // Moves the height changes marked for `handle` into `changes` and clears them; false, with `changes` untouched,
    // when none was marked since the last take. Always writes `version`, the change counter. Safe from any thread:
    // takes m_Mutex.
    bool TakeHeightChanges(TerrainHandle handle, CBTTerrain::HeightChangeSets& changes, uint64& version);
    // Non-destructive read of the same height changes (tests). Same contract as TakeHeightChanges.
    bool PeekHeightChanges(TerrainHandle handle, CBTTerrain::HeightChangeSets& changes, uint64& version) const;

    // ---- Deferred texture uploads ----

    bool HasPendingUploads() const;

    // Returns true exactly once per distinct rgFrameIndex — the render graph's
    // MONOTONIC per-frame index (shared across every window's graph in one engine
    // frame, so the first graph claims the flush and the rest are refused), NOT the
    // device's cyclic slot. Records which graph won the flush so a consumer in a
    // different graph (the multi-graph ordering hazard) can be detected.
    bool TryClaimHeightmapUploadFrameRG(uint64_t rgFrameIndex, const void* graph);

    // Cross-graph ordering tripwire: true iff the heightmap upload flush was claimed
    // THIS frame (by rgFrameIndex) by a render graph OTHER than `graph`. The edge-less
    // upload carries no cross-graph GPU sync, so a CBT.Update that samples the
    // heightmap from a different graph than the one flushing the copy could commit its
    // dirty rect against pre-copy texels (freezing one-shot streamed uploads). The
    // monotonic index self-invalidates a stale stamp (a later frame never matches), so
    // an upload-less frame cannot mis-fire. Today this never fires: the terrain-owning
    // RenderServices builds exactly one graph per frame.
    bool HeightmapUploadClaimedInOtherGraph(uint64_t rgFrameIndex, const void* graph) const;

    // Records the "TerrainUpload" pass the claim winner actually declared. Ignored unless
    // (rgFrameIndex, graph) still match the live claim, so a losing graph cannot overwrite it.
    void RecordHeightmapUploadPassRG(uint64_t rgFrameIndex, const void* graph,
                                     Rendering::RenderGraph::RGPassId pass);

    // The "TerrainUpload" flush pass declared in `graph` for `rgFrameIndex`, or kInvalidId when
    // that graph declared none this frame — nothing was pending, or the claim went to another
    // graph, and a pass id only means anything inside the graph that produced it.
    //
    // Every consumer that samples the uploaded textures pulls this and adds an ordering edge
    // from it to its own pass. THAT EDGE IS THE ORDERING GUARANTEE. The upload pass shares no
    // declared resource access with its consumers (the textures are bindless, never
    // RenderGraph-imported), so without an edge it is its own one-pass component: the scheduler
    // ranks whole components by the minimum (phase, pass id) within them and emits a winning
    // component entirely before reconsidering, so a consumer component holding any earlier
    // kEarlySetup pass drains — consumers included — ahead of the upload, whatever its phase.
    Rendering::RenderGraph::RGPassId GetHeightmapUploadPassRG(uint64_t rgFrameIndex,
                                                             const void* graph) const;

    // Record barrier + copy commands for all pending uploads into the command list.
    void FlushPendingUploads(Rendering::CommandList* cl);

    // ---- Per-terrain GPU params SSBO + material table (shared across views) ----

    // Writes this frame's ring element and publishes it as GetLastTerrainParamsSlot, which is
    // how every reader below names the element to read — readers never derive it themselves.
    //
    // The params array and the material table are published TOGETHER, under one element, by this
    // one call: a params entry names its materials by absolute table index, so a reader that took
    // the slot must see both from the same frame. Two upload calls would let a table from frame N
    // be indexed by params from frame N-1 for the width of one draw, which resolves to another
    // material rather than to a detectable error.
    //
    // `deviceFrameIndex` is a CHANGE TOKEN, not the element: IDevice::GetFrameIndex() reports a
    // slot in [0, framesInFlight), a domain too narrow to name the last of kParamsRingSlots elements,
    // so reducing its value directly would cap the rotation at the device's pacing and leave
    // that element allocated but never written. The rotation is one element per device frame
    // instead (m_ParamsFrameCounter), which is what makes the reuse distance kParamsRingSlots: the
    // write to element k lands at frame F and k was last read at F-kParamsRingSlots. This call runs
    // in the extraction tick — the application UPDATE phase — where the newest frame the device
    // has PROVEN complete is only F-framesInFlight-1, not F-framesInFlight
    // (FrameBufferAllocator::BeginFrame states the rule). The ring must therefore EXCEED the
    // device's pacing; it is sized from kMaxSupportedFramesInFlight so the relation holds on a
    // backend that paces deeper than today's three, rather than by matching the current pacing.
    // A view also reads the element of its previous rendered frame, up to
    // kTerrainParamsMaxPreviousFrameGap frames back, so the ring holds that many elements more.
    // The buffer carries no BufferCreateFlags::FrameSlotted: that flag diagnoses any write
    // outside an acquired frame, which is the right question only for a ring sized AT the
    // pacing, and would fire on every legitimate write to this one.
    // `infos` holds one row per params row, in the same order (asserted): the grass summary reads
    // each terrain's height extent there.
    void UploadTerrainParamsArray(std::span<const Terrain::TerrainGPUParams> params,
                                  std::span<const TerrainInstanceInfo> infos,
                                  std::span<const Terrain::TerrainMaterialRecord> materials,
                                  uint32 deviceFrameIndex);
    // `paramsSlot` is a published element index (GetLastTerrainParamsSlot); the modulo is a
    // bounds guard, not a rotation.
    Rendering::BufferHandle GetTerrainParamsSSBO(uint32 paramsSlot) const { return m_TerrainParamsSSBO[paramsSlot % kParamsRingSlots]; }
    // Wind volumes the grass shaders sample, addressed by the same published slot as the
    // params. The extraction tick uploads them right after UploadTerrainParamsArray.
    GrassWindVolumeRing& GrassWindVolumes() { return m_GrassWindVolumes; }
    const GrassWindVolumeRing& GrassWindVolumes() const { return m_GrassWindVolumes; }
    // The material table every terrain surface indexes through TerrainGPUParams::LayerRole.
    // Valid from Initialize onward (a zero-filled minimum table is created there), because an
    // unbound set-2 SSBO is a null descriptor and a device fault rather than a missing texture.
    Rendering::BufferHandle GetTerrainMaterialTableSSBO(uint32 paramsSlot) const { return m_TerrainMaterialTableSSBO[paramsSlot % kParamsRingSlots]; }
    uint32 GetTerrainMaterialCount(uint32 paramsSlot) const { return m_TerrainMaterialCount[paramsSlot % kParamsRingSlots]; }
    // The parsed material libraries extraction authors that table from. Owned by the table's
    // owner; main-thread only, like the extraction pass that reads it.
    TerrainMaterialLibraryCache& MaterialLibraries() { return m_MaterialLibraries; }
    uint32 GetTerrainParamsCount(uint32 paramsSlot) const { return m_TerrainParamsCount[paramsSlot % kParamsRingSlots]; }
    uint32 GetTerrainGrassActiveCount(uint32 paramsSlot) const { return m_TerrainGrassActiveCount[paramsSlot % kParamsRingSlots]; }
    uint32 GetTerrainGrassMaxBladeSegments(uint32 paramsSlot) const { return m_TerrainGrassMaxBladeSegments[paramsSlot % kParamsRingSlots]; }
    // Aggregates over the grass-enabled rows of a params slot, reduced at upload time because the
    // params themselves live only on the GPU. Grass placement is camera-relative, so its CPU side
    // needs the WORST case across terrains to size one dispatch window and one instance budget:
    // the densest request, the longest range, the flattest falloff (which spends the most of the
    // budget far out), and the vertical extent every cell's frustum AABB must cover.
    struct GrassPlacementSummary
    {
        float32 MaxNearDensity = 0.0f; // blades per square metre at the camera
        float32 MaxRange = 0.0f;
        float32 MinFalloff = 0.0f;
        // Meters: the tallest authored blade. The range fit's band box takes it above the highest ground.
        float32 MaxBladeHeight = 0.0f;
        // Meters: the farthest any blade vertex lies from its root (Terrain::TerrainGrassBladeReach).
        float32 MaxBladeReach = 0.0f;
        // The thinnest blade (0 when a terrain draws cards), the shortest and the widest: the GPU budget
        // fit bounds the floor-band thinning of every terrain with them.
        float32 MinBladeWidth = 0.0f;
        float32 MinBladeHeight = 0.0f;
        float32 MaxBladeWidth = 0.0f;
        // The lowest far-thinning dial: the ring bound needs the lowest value, and the per-view block carries one.
        float32 MinFarThinning = 1.0f;
        float32 WorldMinY = 0.0f;
        float32 WorldMaxY = 0.0f;
        // Both flags are reduced once per params UPLOAD, over every ACTIVE grass row in the array.
        // That array is not frustum-filtered and every view reads the same published slot, so
        // these are world-wide facts, not per-view ones — a terrain no view can see still sets them.
        //
        // True when EVERY active grass row authored TerrainGrassRenderMode::Blend. Blades from
        // every terrain share one draw per LOD band, so the drawn mode is never per terrain:
        // mixed authoring resolves to Dither, the depth-correct choice.
        bool AllBlendMode = false;
        // True when ANY active grass row binds a blade texture whose alpha is not uniformly
        // opaque. Reduced the opposite way to AllBlendMode and for the same reason one draw
        // serves every terrain: the alpha path has to survive if a single row still needs it.
        // All-clear is what lets the draw take the opaque fast path (see ResolveGrassDrawMode).
        bool AnyAlphaNeeded = false;
    };
    GrassPlacementSummary GetTerrainGrassPlacementSummary(uint32 paramsSlot) const
    {
        return m_TerrainGrassPlacement[paramsSlot % kParamsRingSlots];
    }
    uint32 GetLastTerrainParamsSlot() const { return m_LastTerrainParamsSlot.load(std::memory_order_acquire); }
    // The extraction frame that wrote element `paramsSlot`: the params uploads counted from the first, one per frame.
    // A reader that kept an element's slot and this number can tell whether the element still holds that frame.
    uint32 GetTerrainParamsExtractionFrame(uint32 paramsSlot) const
    {
        return m_TerrainParamsExtractionFrame[paramsSlot % kParamsRingSlots];
    }

    // ---- Active terrain instances (extracted from ECS) ----

    // Return the old rows so extraction can reuse their storage on the next update.
    std::vector<TerrainInstanceInfo> SetActiveTerrains(std::vector<TerrainInstanceInfo> terrains);
    // The active terrains in DrawOrderKey order: the first is the drawn one.
    std::vector<TerrainInstanceInfo> GetActiveTerrains() const;  // returns by value under lock
    // The drawn terrain, the only one the CBT and its grass draw; empty when no terrain is active.
    std::optional<TerrainInstanceInfo> GetDrawnTerrain() const;
    // Copies the drawn terrain into `out` under lock so callers reuse `out.AtlasRowBytes` capacity across frames.
    // Returns false when no terrain is active.
    bool CopyDrawnTerrain(TerrainInstanceInfo& out) const;
    // Finds the active terrain row index matching `terrainIndex` under lock without copying the active vector.
    bool FindActiveTerrainRow(uint32_t terrainIndex, uint32_t& outRow) const;
    // The height textures and handle index of the drawn terrain, copied under the lock without the rest of
    // its info. Present is false when no terrain is active.
    struct ActiveHeightSource
    {
        bool Present = false;
        Rendering::TextureHandle HeightmapTexture;
        bool AtlasBacked = false;
        Rendering::TextureHandle AtlasHeightTexture;
        uint32_t TerrainIndex = 0u;
    };
    ActiveHeightSource GetActiveHeightSource() const;
    // Whether a view whose effective layers are `viewLayers` draws the first active terrain, the one the
    // CBT renderer draws: false when no terrain is active or their layers share none.
    bool ViewDrawsActiveTerrain(Rendering::RenderLayerMask viewLayers) const;
    // Whether a view of `purpose` draws the terrain from a pipeline node: a Game, Scene or preview view. A
    // capture view does not; a reflection probe face gets the terrain through the forward emit.
    static bool PurposeDrawsTerrain(Rendering::ViewPurpose purpose)
    {
        return purpose == Rendering::ViewPurpose::Game || purpose == Rendering::ViewPurpose::EditorScene ||
               purpose == Rendering::ViewPurpose::EditorPreview;
    }

    // ---- Frame lifecycle ----

    // Retires deferred GPU-resource destroys at most once per frame (thread-safe), and stamps
    // the "the TerrainUpload pass is live" signal the bindless gate reads (see
    // m_UploadPassSeenExtractionFrame). Reaching this function IS that signal, because
    // TerrainUploadNode::DeclareForView is its only caller.
    // `rs` frees the global bindless slot of each retired terrain texture (the
    // heightmap/splat/normal + atlas sources are all bindless-registered) before the
    // underlying image is destroyed — without it the slot leaks and its descriptor
    // dangles at freed VRAM until reissued, the class of fault a resolution change's
    // texture teardown otherwise reopened.
    void TryCleanupStaleViews(uint32 frameIndex, Engine::Renderer::RenderServices& rs);

private:
    // Deepest pacing any backend reports, plus the update-phase slot: the frames a retired resource
    // waits, because UploadTerrainParamsArray runs in the extraction tick.
    static constexpr uint32 kMaxFrames =
        Rendering::IDevice::kMaxSupportedFramesInFlight + 1u;
    // Depth of the params ring: kMaxFrames, so the tick writes an element no frame in flight can still be
    // reading, plus the elements a view keeps for its previous rendered frame.
    static constexpr uint32 kParamsRingSlots = kMaxFrames + kTerrainParamsMaxPreviousFrameGap;
    static_assert(GrassWindVolumeRing::kSlots == kParamsRingSlots,
                  "wind volumes are addressed by the params slot");

    void CreateSamplers(Rendering::IDevice* device);

    Rendering::IDevice* m_Device = nullptr;
    bool m_Initialized = false;

    // One GPU terrain texture, indexed by terrain slot index. Shared shape for
    // the heightmap (R32F), splatmap (RGBA8), and normal map (R16G16F).
    struct TextureEntry
    {
        Rendering::TextureHandle Texture;
        uint32 Width = 0;
        uint32 Height = 0;
        uint32 BindlessIndex = 0;
        // GPU-allocated byte size of Texture (0 for entries not tracked by the unified/atlas
        // VRAM accounting). Carried into the deferred-destroy record so the running live total
        // is decremented only when the image is actually freed after the quarantine.
        size_t Bytes = 0;
        // Storage-image view for compute imageStore (atlas height GPU bake only; empty
        // for sampled-only entries). Created alongside the texture when UAV usage is set.
        Rendering::TextureViewHandle StorageView;
    };
    CompatLayerTextures m_CompatLayerTextures{};
    std::vector<TextureEntry> m_Heightmaps;
    Rendering::SamplerHandle m_HeightmapSampler;
    Rendering::SamplerHandle m_LayerSampler{};
    std::vector<TextureEntry> m_Splatmaps;
    std::vector<TextureEntry> m_Normalmaps;
    // One texture set per field, indexed [TerrainField][TerrainFieldMap].
    std::array<std::array<std::vector<TextureEntry>, 3>, static_cast<size_t>(TerrainField::Count)> m_Fields;
    void ReleaseFieldResourcesLocked(TerrainField field, TerrainHandle handle);
    // Retires one texture set entry: defers the image destroy (with its tracked bytes) and the
    // storage view behind the frames-in-flight quarantine, then resets the entry, so a recycled
    // handle index starts with nothing of the retired set. Safe on an empty entry.
    void RetireTextureEntry(TextureEntry& entry);
    // Releases the entry's storage view and image to the device without the feature's quarantine,
    // for the destructor.
    static void DestroyTextureEntry(Rendering::IDevice& device, const TextureEntry& entry);
    // Phase E: one square R32F atlas per terrain (bound directly by CBT compute, not bindless).
    std::vector<TextureEntry> m_AtlasHeights;
    // The per-terrain coarse height field (out-of-window fallback), one small square R32F each.
    std::vector<TextureEntry> m_AtlasCoarse;
    // Phase E atlas splat/normal surface sources (RGBA8 / R16G16F, AtlasDim^2) + their coarse
    // fields (small squares). Registered bindless — the surface samples them per-pixel.
    std::vector<TextureEntry> m_AtlasSplats;
    std::vector<TextureEntry> m_AtlasNormals;
    std::vector<TextureEntry> m_AtlasSplatCoarse;
    std::vector<TextureEntry> m_AtlasNormalCoarse;
    // Every per-terrain texture set above that shares the terrain's lifetime. The fields are not
    // in it: they retire per field (ReleaseFieldResourcesLocked).
    static constexpr size_t kTerrainTextureSetCount = 9;
    std::array<std::vector<TextureEntry>*, kTerrainTextureSetCount> TerrainTextureSets();

    // Per-terrain accumulated height changes (see TakeHeightChanges), indexed by handle slot.
    // Version is monotonic across marks.
    struct HeightChangeAccumulator
    {
        CBTTerrain::HeightChangeSets Changes;
        uint64 Version = 0;
    };
    std::vector<HeightChangeAccumulator> m_HeightChanges;

    // Marks a patched texel rect in the texel cells of the terrain's height changes, padded one texel each side for
    // the half texel that CBT's linear-clamp sample reaches past it, and bumps the version. Caller holds m_Mutex.
    void MarkHeightChangeTexels(TerrainHandle handle, uint32 dstX, uint32 dstY,
                                uint32 srcW, uint32 srcH, uint32 texW, uint32 texH);

    GrassWindVolumeRing m_GrassWindVolumes;
    // Per-frame terrain params SSBO (array of TerrainGPUParams, one per terrain).
    Rendering::BufferHandle m_TerrainParamsSSBO[kParamsRingSlots] = {};
    uint32 m_TerrainParamsCapacity[kParamsRingSlots] = {};
    uint32 m_TerrainParamsCount[kParamsRingSlots] = {};
    // Per-frame material table (array of TerrainMaterialRecord), rotating on the SAME element as
    // the params array above so the two are always read as a pair.
    Rendering::BufferHandle m_TerrainMaterialTableSSBO[kParamsRingSlots] = {};
    uint32 m_TerrainMaterialCapacity[kParamsRingSlots] = {};
    uint32 m_TerrainMaterialCount[kParamsRingSlots] = {};
    // Grows element `fi`'s material table to `capacity` records, zero-filling a freshly created
    // buffer so an unwritten entry shades black rather than sampling whatever the memory held.
    // Caller holds m_Mutex.
    void EnsureMaterialTableBuffer(uint32 fi, uint32 capacity);
    // The authored side of that table: parsed libraries, dropped on reload. Not guarded by
    // m_Mutex — extraction is its only reader and shares a thread with the reload dispatch.
    TerrainMaterialLibraryCache m_MaterialLibraries;
    uint32 m_TerrainGrassActiveCount[kParamsRingSlots] = {};
    uint32 m_TerrainGrassMaxBladeSegments[kParamsRingSlots] = {};
    GrassPlacementSummary m_TerrainGrassPlacement[kParamsRingSlots] = {};
    uint32 m_TerrainParamsExtractionFrame[kParamsRingSlots] = {};
    std::atomic<uint32> m_LastTerrainParamsSlot{0};
    // Unwraps the device's wrapped frame slot so all kParamsRingSlots params elements rotate.
    // Ticked only by UploadTerrainParamsArray — the ring's single writer, once per extraction
    // — so the rotation is exactly one element per frame.
    Rendering::DeviceFrameCounter m_ParamsFrameCounter;

    // Terrain instances extracted from ECS (written by extraction, read by the CBT renderer).
    std::vector<TerrainInstanceInfo> m_ActiveTerrains;

    std::atomic<uint32> m_LastCleanupFrame{UINT32_MAX};
    // Bumped by ReleaseTerrainResources (see GetTerrainTextureRetireGeneration): the re-provision
    // signal the CBT renderer polls to purge the retired heightmap from its own descriptor ring.
    std::atomic<uint64> m_TerrainTextureRetireGeneration{0};
    // Per handle index, the retire generation of its last ReleaseTerrainResources (see
    // GetTerrainRetireGeneration). Guarded by m_Mutex; written after the global bump, so a reader
    // that loaded the global value first sees a per-index value no older than it.
    std::vector<uint64> m_RetireGenerationByIndex;
    // Bumped wherever a terrain texture write is QUEUED, and by ReleaseTerrainResources (see
    // ContentVersion). Two queues reach those textures: staged copies drain through
    // m_PendingUploads, which only QueueBandUpload and QueueRegionUpload fill, and atlas bakes
    // drain through m_PendingBakes, which only QueueGpuHeightBake fills. Those three, plus
    // EnsureUnifiedEntry's clear and the retirement, cover the whole surface rather than each
    // caller having to remember.
    std::atomic<uint64> m_ContentVersion{0};
    // See GetDeviceResourceEpoch.
    std::atomic<uint64> m_DeviceResourceEpoch{0};
    // The params array and its material table as last published, kept so a reader can compare
    // CONTENT instead of trusting the ring slot, which rotates every frame whether or not anything
    // changed. Guarded by m_Mutex.
    std::vector<uint8> m_LastTerrainParamsBytes;
    std::vector<uint8> m_LastTerrainMaterialBytes;
    mutable std::mutex m_Mutex;

    // Monotonic frame counter for deferred destruction (device GetFrameIndex cycles).
    uint32 m_MonotonicFrame = 0;

    struct DeferredBufferDestroy
    {
        Rendering::BufferHandle Buffer;
        uint32 FrameRetired = 0;
    };
    std::vector<DeferredBufferDestroy> m_DeferredDestroys;
    void DeferBufferDestroy(Rendering::BufferHandle buf);

    struct DeferredTextureDestroy
    {
        Rendering::TextureHandle Texture;
        uint32 FrameRetired = 0;
        // Unified/atlas VRAM bytes to reclaim from the live total when this image is actually
        // freed (0 for textures outside the accounting, e.g. single-tile heightmaps).
        size_t Bytes = 0;
    };
    std::vector<DeferredTextureDestroy> m_DeferredTextureDestroys;
    void DeferTextureDestroy(Rendering::TextureHandle tex, size_t bytes = 0);

    // Running live + high-water byte totals for the unified/atlas texture sets (see the
    // GetUnifiedTexture*Bytes accessors). Written under m_Mutex on allocate and once-per-frame
    // on the deferred-destroy flush — the same non-overlapping extract/render phasing the
    // monotonic-frame counter already relies on. Not a per-frame hot path (re-provision only).
    size_t m_UnifiedTextureBytesLive = 0;
    size_t m_UnifiedTextureBytesPeak = 0;

    // Feature-wide re-provision VRAM staging barrier: monotonic frame past which the most
    // recently retired unified set has cleared its frames-in-flight quarantine (and been freed).
    // Set to (monotonic frame + kMaxFrames) whenever ReleaseTerrainResources retires a set;
    // EnsureUnifiedTiledTextures withholds the new world-sized allocation until the frame passes
    // it, so the old set is freed before the new one is allocated — capping the transient peak at
    // max(old, new) instead of old + new. Feature-wide (not per-slot) because a re-provision
    // recycles the tiled terrain but assigns the new global GPU handle a FRESH index, so there is
    // no stable per-slot key spanning the old and new sets. Zero = no re-provision pending. The
    // bindless-slot-0 sentinel covers the brief no-texture window (flat terrain, the same
    // transient the pre-existing clear-to-zero already shows on any re-provision).
    uint32 m_UnifiedReprovisionDrainFrame = 0;

    struct DeferredViewDestroy
    {
        Rendering::TextureViewHandle View;
        uint32 FrameRetired = 0;
    };
    std::vector<DeferredViewDestroy> m_DeferredViewDestroys;
    void DeferTextureViewDestroy(Rendering::TextureViewHandle view);

    void FlushDeferredDestroys(Engine::Renderer::RenderServices& rs);

    // Pending texture uploads queued by the Upload*/Upload*Region paths, flushed
    // into a render graph command list by FlushPendingUploads. A copy places a
    // tightly-packed CopyWidth*CopyHeight staging block at destination texel
    // origin (DstX,DstY). FullTexture drives the pre-copy layout: Undefined
    // (discard) for whole-texture rewrites, ShaderResource (preserve) for bands
    // and tile sub-rects.
    struct PendingTextureUpload
    {
        Rendering::BufferHandle StagingBuffer;
        Rendering::TextureHandle Texture;
        uint32 CopyWidth = 0;
        uint32 CopyHeight = 0;
        size_t RowPitchBytes = 0;
        uint32 DstX = 0;
        uint32 DstY = 0;
        bool FullTexture = true;
    };
    std::vector<PendingTextureUpload> m_PendingUploads;

    // Unified textures (re)created this frame that need a one-time GPU zero-clear in
    // FlushPendingUploads before their region patches — no CPU/staging buffer needed.
    struct PendingTextureClear { Rendering::TextureHandle Texture; float32 Value = 0.0f; };
    std::vector<PendingTextureClear> m_PendingClears;

    // ---- GPU-initialization gate ----
    //
    // A freshly created image holds no contents and, but for the heightmap (created in
    // ShaderResource), sits in VK_IMAGE_LAYOUT_UNDEFINED. It
    // becomes samplable only when FlushPendingUploads records its zero-clear or its first
    // whole-texture copy, and that call has exactly one caller: the render graph's
    // "TerrainUpload" pass (TerrainUploadNode). A pipeline that binds terrain params without
    // declaring that pass would otherwise point shaders at an image nothing ever wrote —
    // undefined behaviour that fails silently and differently per driver (MoltenVK reads zero,
    // which reads downstream as flat terrain and zero grass blades rather than as an error).
    //
    // The gate narrows that hole to the BINDLESS taps: a texture is held here from creation
    // until its initialization is recorded, and RegisterBindless publishes its slot only once
    // that initialization is recorded or certain to be recorded this frame ahead of every
    // consumer (see UploadPassIsLive). Keyed by raw handle id (generation included), erased on
    // creation-time replacement and on deferred destroy.
    //
    // It does NOT cover the CBT height sample: CBTRenderFeature::BuildFrameParams binds the
    // heightmap into the CBT descriptor ring directly (CBTInstance::SetHeightSource), not
    // through a bindless index, so a pipeline with no "TerrainUpload" pass still samples an
    // image nothing has written there. WarnIfUploadPassMissing is what reports that case.
    std::unordered_set<Rendering::Detail::HandleType> m_TexturesAwaitingGpuInit;
    void MarkAwaitingGpuInit(Rendering::TextureHandle tex);
    bool AwaitsGpuInit(Rendering::TextureHandle tex) const
    {
        return m_TexturesAwaitingGpuInit.count(tex.id) != 0;
    }
    // True while `tex`'s zero-clear or whole-texture copy is queued and undrained — the
    // initializer a flush would record. Asked per texture rather than inferred from
    // HasPendingUploads() so a texture whose staging allocation failed (QueueBandUpload bails
    // without queuing) keeps its slot withheld instead of being published against an image
    // nothing is going to write. Pinned by TerrainBindlessSlotWaitsForTheUploadFlush's
    // staging-failure arm, which uses FailNextStagingAllocationForTests.
    bool HasQueuedGpuInit(Rendering::TextureHandle tex) const;

    // Set only by FailNextStagingAllocationForTests; consumed by the next QueueBandUpload.
    bool m_FailNextStagingAllocation = false;

    // Shared body of the three public Register*Bindless entry points.
    void RegisterBindless(std::vector<TextureEntry>& entries, TerrainHandle handle,
                          Engine::Renderer::RenderServices& rs);

    // ---- "the TerrainUpload pass is live" signal ----
    //
    // Frame order inside one engine frame: the ECS extraction wave runs first (Application's
    // loop calls EngineCore::Update before Render). TerrainExtractionSystem::Update creates the
    // textures, queues their initializers, calls Register*Bindless, and closes with
    // UploadTerrainParamsArray. The render graph is declared after the wave joins, and
    // TerrainUploadNode::DeclareForView — the only caller of TryCleanupStaleViews — adds the
    // "TerrainHeightmapUpload" pass whenever HasPendingUploads().
    //
    // That the flush then EXECUTES before its consumers is the ordering edge's doing, not the
    // phase's: the upload pass shares no declared access with them, so it is a scheduling
    // component of one, and components are emitted whole in rank order. The CBT update and the
    // grass placement each pull the pass (GetHeightmapUploadPassRG) and add an edge from it to
    // their own; the CBT surface and the world draws inherit the order through the buffers those
    // two produce. A consumer that samples these textures without adding that edge can and does
    // schedule ahead of the flush.
    //
    // So a slot may be published for a still-uninitialized texture exactly when the pass
    // declared since the previous extraction tick: it will declare again this frame and flush
    // before anything samples the image. m_ExtractionFrame is the READER's own clock and still
    // holds the previous tick's value while Register*Bindless runs, which is what makes equality
    // mean "declared since then". Deliberately NOT m_MonotonicFrame: that advances only inside
    // the declare that would stamp it, so a pipeline which LOSES the pass mid-session (a
    // rendergraph edit) freezes both and the stamp would keep matching forever, reopening the
    // hole this gate exists to close.
    //
    // Accepted residual, one frame wide: a blueprint change is applied in the declare step
    // (FrameOrchestrator::EnsureActiveRenderPipelineBlueprint, reached only from
    // BuildFrameGraph), which is AFTER that frame's extraction. A texture created in the very
    // frame the pass disappears therefore publishes under a stamp that still matches, and
    // RegisterBindless will not revisit it because a non-zero BindlessIndex returns early — so
    // that one texture's slot stays published until a pass returns. It heals rather than rots:
    // its initializer is still queued (only FlushPendingUploads drains the queues), so the flush
    // defines the image the moment a pass declares again. Every LATER creation re-arms, because
    // the extraction clock has moved past the frozen stamp by then.
    static constexpr uint32 kUploadPassNeverDeclared = UINT32_MAX;
    // Extraction frame TerrainUploadNode last declared on. Written by TryCleanupStaleViews off
    // m_Mutex (the deferred-destroy path deliberately runs unlocked) and read by the registrars
    // under it, hence atomic; relaxed because the ECS wave join already orders extraction against
    // the declare. A clock value can only collide with the sentinel after 2^32 pass-less
    // extraction ticks, and then for that one tick — the next value re-arms the gate.
    std::atomic<uint32> m_UploadPassSeenExtractionFrame{kUploadPassNeverDeclared};
    // Device-frame-idempotent extraction clock: the counter m_ParamsFrameCounter produces, so a
    // second world's UploadTerrainParamsArray inside one device frame does not advance it — and
    // it freezes exactly when the device stops advancing frames, which is the state in which
    // nothing declares (a minimized window skips the render half; extraction keeps ticking).
    std::atomic<uint32> m_ExtractionFrame{0};
    bool UploadPassIsLive() const
    {
        return m_UploadPassSeenExtractionFrame.load(std::memory_order_relaxed) ==
               m_ExtractionFrame.load(std::memory_order_relaxed);
    }

    // FlushPendingUploads calls that reached a command list. Zero forever means no pass is
    // draining the queue, which is the one condition the missing-pass diagnostic reports.
    uint64 m_FlushCount = 0;

    // Consecutive extraction frames (UploadTerrainParamsArray ticks) that found textures still
    // awaiting initialization with m_FlushCount == 0. A pipeline that declares TerrainUpload
    // flushes on its first declared frame and disarms this permanently, so the diagnostic
    // cannot false-fire on startup ordering or on a mid-session texture (re)creation.
    //
    // Keyed on m_FlushCount, NOT on m_UploadPassSeenExtractionFrame: extraction ticks with no
    // render behind it whenever the render half is skipped (a minimized editor window's 0x0
    // framebuffer, a swapchain acquire failure, a Player scene with no enabled camera), at
    // uncapped loop rate, so a stamp-keyed limit would report a healthy pipeline.
    uint32 m_FramesAwaitingUploadPass = 0;
    bool m_MissingUploadPassReported = false;
    // Reports the missing "TerrainUpload" pass once. Call with m_Mutex held, once per frame.
    void WarnIfUploadPassMissing();

    // Full-width horizontal band (or whole-texture) upload of a full-size source.
    void QueueBandUpload(Rendering::TextureHandle texture,
                         const uint8* srcBytes, uint32 width, uint32 height,
                         size_t rowPitchBytes, const UploadBand& band,
                         bool forceFullTexture, const char* stagingName);

    // Content-preserving 2D sub-rect upload of a standalone srcW*srcH block into
    // an existing texture at (dstX,dstY). Used for unified tiled-terrain patches.
    void QueueRegionUpload(Rendering::TextureHandle texture,
                           const uint8* srcBytes, uint32 srcW, uint32 srcH,
                           size_t bytesPerTexel, uint32 dstX, uint32 dstY,
                           const char* stagingName);

    // Creates an upload buffer of `bytes` and copies `srcBytes` into it, counted in m_StagingTotals.
    // An invalid handle when the device refuses the buffer. Call with m_Mutex held.
    Rendering::BufferHandle StageUpload(const uint8* srcBytes, size_t bytes, const char* stagingName);

    // Shared body of EnsureUnifiedTiledTextures for one texture entry. When needsStorage,
    // the texture also carries UnorderedAccess usage + a storage view (for the compute
    // height bake's imageStore); sampled-only entries pass false. Returns true when it
    // allocated a NEW texture this call (create/resize), false when it reused the existing
    // one or the allocation failed.
    bool EnsureUnifiedEntry(std::vector<TextureEntry>& entries, TerrainHandle handle,
                            uint32 width, uint32 height, uint32 textureFormat,
                            size_t bytesPerTexel, const char* debugName,
                            bool needsStorage = false, float32 clearValue = 0.0f);

    // Once-per-frame stamp for the heightmap-upload pass. UINT64_MAX = none claimed yet.
    uint64_t m_RGHeightmapUploadFrame = UINT64_MAX;
    // The render graph (RGFrame) that won the current frame's upload-flush claim, so a
    // CBT.Update declared in a different graph can be caught (see the header methods).
    const void* m_RGHeightmapUploadGraph = nullptr;
    // The pass that graph declared for the claim, for consumers to order themselves after.
    // Reset by every claim, so last frame's id can never be handed out for this frame.
    Rendering::RenderGraph::RGPassId m_RGHeightmapUploadPass = Rendering::RenderGraph::kInvalidId;

    // ---- GPU height bake ----
public:
    // Storage-image view of the atlas height texture (empty if not created).
    Rendering::TextureViewHandle GetAtlasHeightStorageView(TerrainHandle handle) const;
    Rendering::TextureViewHandle GetAtlasNormalStorageView(TerrainHandle handle) const;
    Rendering::TextureViewHandle GetAtlasSplatStorageView(TerrainHandle handle) const;

    // Queue one bake's GPU work: the shared priority-sorted modifier rows + one dispatch per
    // baked tile (slot + rect + params + tile index). Recorded by the extraction system;
    // flushed by TerrainUploadNode before CBT VertexEval. When `settle`, each dispatched tile's
    // slot rect is copied GPU->CPU after the bake so the CPU heightfield can be refreshed. The
    // splat pass runs after the normal pass when `splatEligible`, compositing `surfaceRules` (whose
    // conditions are addressed into `surfaceRuleConditions`) on top; it is skipped for a
    // paint-carrying bake so the CPU-composited splat stands until settle.
    void QueueGpuHeightBake(TerrainHandle handle, std::vector<ModifierGpu> modifiers,
                            std::vector<GpuHeightBakeDispatch> dispatches, bool settle,
                            bool splatEligible,
                            std::vector<SurfaceRuleGpu> surfaceRules,
                            std::vector<SurfaceRuleConditionGpu> surfaceRuleConditions);
    bool HasPendingBakes() const;

    /// The GPU splat bake's work, for the debug server: the tiles whose splat passes were recorded
    /// since the feature started, and the tiles of the queued bakes that will run them. Thread-safe.
    struct GpuSplatBakeCounts
    {
        uint64 TilesRecorded = 0;
        uint32 TilesPending = 0;
    };
    GpuSplatBakeCounts GetGpuSplatBakeCounts() const;

    // The splat bake's scratch between its passes: the row weights over each dispatch's window and
    // the border box's row sums, sized for the largest dispatch of the pending bakes.
    struct SplatBakeScratch
    {
        Rendering::BufferHandle Weights;
        size_t WeightBytes = 0;
        Rendering::BufferHandle RowSums;
        size_t RowSumBytes = 0;
    };
    // The bytes of SplatBakeScratch the pending bakes need, 0 when none runs a splat. The pass
    // that flushes the bakes declares two buffers of these sizes. Thread-safe.
    SplatBakeScratch PendingSplatBakeScratchBytes() const;

    // Records the bake dispatches and any settle readback copies right after FlushPendingUploads in the same pass, so
    // the uploads come before the height imageStore. A bake whose splat needs more than `scratch` keeps the CPU splat.
    void FlushPendingBakes(Rendering::CommandList* cl, const SplatBakeScratch& scratch);

    // Drain settle readbacks for `handle` whose GPU copy has completed (>= kMaxFrames monotonic
    // ticks old). For each, invokes cb(tileX, tileZ, samples, rectW, rectH, rectMinX, rectMinZ)
    // with the read-back interior height rect so the caller can refresh the CPU heightfield.
    using ReadbackApply = std::function<void(int32 tileX, int32 tileZ, const float32* samples,
                                             uint32 rectW, uint32 rectH,
                                             int32 rectMinX, int32 rectMinZ)>;
    void DrainReadyHeightReadbacks(TerrainHandle handle, const ReadbackApply& cb);

    // Test seams for the re-provision drop-on-retire oracle. A settle readback is normally
    // created only inside FlushPendingBakes (needs a device); the seam injects one with an
    // invalid buffer handle so ReleaseTerrainResources' drain is observable without a GPU.
    void SeedPendingReadbackForTests(TerrainHandle handle);
    uint32 GetPendingReadbackCountForTests() const;

    // Live / peak byte accounting for the world-sized unified + resident-window atlas texture
    // sets (the sets a SamplesPerMeter/size re-provision reallocates). GPU-allocated bytes are
    // counted from CreateTexture until the deferred-destroy quarantine actually frees them, so
    // the peak captures the transient window where the old (quarantined) and new sets coexist.
    size_t GetUnifiedTextureLiveBytes() const;
    size_t GetUnifiedTexturePeakBytes() const;

    /// The upload buffers the queued texture copies created since the feature started, and the bytes
    /// copied into them. Both only grow; a caller reads them before and after its uploads.
    struct StagingTotals
    {
        uint64 BuffersCreated = 0;
        uint64 BytesStaged = 0;
    };
    StagingTotals GetStagingTotals() const;

    // Frame past which the most recently retired unified set has drained (re-provision VRAM
    // staging barrier). Zero before any re-provision. Test seam for the gate-arming oracle
    // (arming is device-free; maturation needs per-frame render ticks).
    uint32 GetReprovisionDrainFrameForTests() const;

    // Test seam (no production caller): sends the next QueueBandUpload down CreateUploadBuffer's
    // failure return. That path leaves a freshly created texture marked as awaiting GPU
    // initialization with no initializer queued FOR IT, which is the one case the bindless gate
    // must keep withholding even while the upload pass is live — otherwise the slot would be
    // published against an image no flush is ever going to write. One-shot.
    void FailNextStagingAllocationForTests();

private:
    bool EnsureGpuBakePipeline();

    Rendering::PipelineHandle m_GpuBakePipeline{};
    bool m_GpuBakePipelineAttempted = false;
    StagingTotals m_StagingTotals; // written by StageUpload under m_Mutex
    // Slice-2 normal-derive pipeline (KERNEL_NORMAL variant): reads the height atlas storage
    // image, writes the RG16F normal atlas. Attempted lazily alongside the height pipeline.
    Rendering::PipelineHandle m_GpuNormalPipeline{};
    // The three splat passes. Attempted lazily alongside the height/normal pipelines; the splat bake
    // runs only when all three pipelines exist.
    std::unique_ptr<GpuSplatBakePasses> m_GpuSplatBake;
    // Splat tiles recorded since the feature started, and whether a short scratch was logged.
    uint64 m_GpuSplatTilesRecorded = 0;
    bool m_SplatScratchShortLogged = false;

    struct PendingBake
    {
        TerrainHandle Handle;
        std::vector<ModifierGpu> Modifiers;
        std::vector<GpuHeightBakeDispatch> Dispatches;
        bool Settle = false;
        bool SplatEligible = false;
        std::vector<SurfaceRuleGpu> SurfaceRules;
        std::vector<SurfaceRuleConditionGpu> SurfaceRuleConditions;
    };
    std::vector<PendingBake> m_PendingBakes;

    // Records the three splat passes of `bake` after its height pass: the weights, which read the bake's modifiers in
    // `modifierBuffer` past each tile's edge, the border box's row sums, and the composite into `splatView`. A bake
    // that needs more than `scratch` holds records nothing and logs once: the CPU splat stays until settle.
    void RecordGpuSplatBake(Rendering::CommandList* cl, const PendingBake& bake, Rendering::TextureViewHandle heightView,
                            Rendering::TextureViewHandle splatView, Rendering::BufferHandle modifierBuffer,
                            size_t modifierBytes, const SplatBakeScratch& scratch);

    struct PendingReadback
    {
        Rendering::BufferHandle Buffer;
        TerrainHandle Handle;
        int32 TileX = 0;
        int32 TileZ = 0;
        uint32 RectW = 0;
        uint32 RectH = 0;
        int32 RectMinX = 0;
        int32 RectMinZ = 0;
        uint32 ReadyFrame = 0; // monotonic frame at/after which the copy is guaranteed complete
    };
    std::vector<PendingReadback> m_PendingReadbacks;
};

} // namespace GameEngine::TerrainECS
