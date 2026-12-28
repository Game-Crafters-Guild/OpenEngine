// GPU texture residency and binding service, owned by RenderServices and
// reached via RenderServices::Textures(). Owns the GUID-keyed GPU texture
// cache, the async load/upload pump, the cook and upload of embedded images, the
// bindless SAMPLED_IMAGE array (manager, descriptor set, index cache), the
// standard sampler cache, the default fallback textures, the .cube LUT GPU
// cache, and the material<->texture reference tracking that drives hot-reload
// rebinds.

#pragma once

#include "AssetCore/Asset.h"         // SharedPtr<Asset> in PendingGpuUpload
#include "Assets/AssetManager.h"     // AssetLoadHandle in m_TextureLoadHandles
#include "Assets/Textures/EmbeddedTextureUses.h"
#include "Engine/Rendering/CpuTextureSource.h"
#include "Engine/Rendering/MaterialBindingCache.h"
#include "Engine/Rendering/TextureGPUCache.h"
#include "JobSystem/JobCounter.h"
#include "Rendering/Core/BindlessResourceManager.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RendererProfile.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>
#include "Rendering/Utils/CubeLut/CubeLutGpuBinding.h"

namespace GameEngine
{
class SceneLoadTracker;
struct EmbeddedImage;
struct EmbeddedTextureLoad;
struct MaterialDocument;
// Forward-declared, not included: Assets/TextureAsset.h drags in GameEngine::TextureFormat, which
// collides with GameEngine::Rendering::TextureFormat in every TU that reaches RenderServices.h.
// Definitions live in Assets/TextureAsset.h and Assets/TextureCook.h.
enum class TextureColorSpace : uint8;
enum class TextureCookUsage : uint8;
struct TextureCookSettings;
class TextureAsset;

namespace Rendering
{
class NamedPushConstantWriter;
struct StagedTextureUpload;
struct TextureMipUploadEntry;
}

namespace Engine::Renderer
{
using ::GameEngine::Rendering::BindlessResourceManager;
using ::GameEngine::Rendering::BindlessTextureDesc;
using ::GameEngine::Rendering::BindlessTextureHandle;
using ::GameEngine::Rendering::DescriptorSetHandle;
using ::GameEngine::Rendering::IDevice;
using ::GameEngine::Rendering::SamplerHandle;
using ::GameEngine::Rendering::SamplerPreset;
using ::GameEngine::Rendering::TextureAspect;
using ::GameEngine::Rendering::TextureHandle;
using ::GameEngine::Rendering::TextureViewHandle;

class Material;
enum class SlotDefaultTexture : uint8_t;
class MaterialRegistry;
struct PostProcessSettings;

using ::GameEngine::Rendering::CubeLutGpuBindingState;

// Where the service records a texture tag that it works out: for this session only (a material
// bind), or in the project's asset database (a declaration, which the export reads).
enum class TextureTagTarget : uint8_t
{
    Session,
    Store,
};

// One texture the service holds on the GPU: its GUID, then the device's row for the texture
// and for its normal-variance companion. Companion.Bytes is 0 when it has no companion.
struct ResidentTextureInfo
{
    GUID Guid;
    Rendering::DebugResourceInfo Texture;
    Rendering::DebugResourceInfo Companion;
};

class TextureService
{
  public:
    TextureService();
    ~TextureService();

    // Creates the bindless manager + global texture set (sized from device
    // caps), the default fallback textures, and the identity LUTs. `materials`
    // is the registry the async bind sweep resolves Material* from; it must
    // outlive this service. `profile` is the renderer profile resolved from
    // `device`; the preset samplers take their descriptions from it.
    bool Initialize(IDevice* device, MaterialRegistry& materials,
                    const Rendering::RendererProfile& profile);

    // Destroys every GPU resource this service owns (cached textures, embedded
    // uploads, LUTs, defaults, samplers, bindless set/manager). Pending async
    // loads are cancelled. Call before device teardown.
    void Shutdown();

    // Cancel in-flight AssetManager loads and drop the pending queues + ref maps.
    // Early-shutdown phase: call before the material registry tears down;
    // Shutdown() also runs it.
    void CancelPendingLoads();

    // Q6 device-lost re-provision (design §8 bindless row / F6). The in-place
    // device rebuild freed every GPU object this service created (bindless set,
    // sampler array, default textures + LUTs, cached uploads). Recreate them on
    // the rebuilt device, CLEAR the id-keyed bindless cache (a stale entry would
    // COLLIDE with a reissued handle id, not miss), re-bake every material's
    // default bindless indices, and replay the retained material<->texture ref
    // graph to re-upload real textures from the (RAM-resident) AssetManager. The
    // ref graph is PRESERVED (unlike Shutdown). Runs on the render thread inside
    // the rebuild callback, with the device usable.
    void ReprovisionAfterDeviceRebuild();

    // Engine-owned CPU image publication for pipeline inputs. Duplicate live
    // (world, reset, name) publishers are rejected. Creation/publication do not
    // touch the GPU; the ordinary upload drain commits complete revisions.
    CpuTextureSource CreateCpuTextureSource(const CpuTextureSourceDesc& desc);
    // World-owning render-loop boundary, before BeginWorldDrawFrame. New leases
    // stay unavailable until this acknowledges their exact world/reset scope.
    void ObserveCpuTextureWorld(CpuTextureScope scope);
    // Engine post-simulation boundary only, before graph declaration. Commits
    // CPU revisions published by late hooks without re-running asset reloads.
    // A captured frame binding must never outlive a subsequent drain.
    void FlushCpuTextureUploads();
    // Render-thread only. Borrowed for this frame; never retain across a drain.
    CpuTextureBinding GetCpuTextureForView(uint64_t worldId, StringId name) const;

    // ── Material indexing ─────────────────────────────────────────────────
    // How material textures reach shaders on this device. Bindless indexes one
    // global unbounded array per instance; Classic (the compatibility profile,
    // no descriptor indexing) binds a per-material set built by
    // MaterialBindingCache. Material params ride the shared SSBO either way.
    enum class MaterialIndexingMode { Bindless, Classic };
    static MaterialIndexingMode SelectMaterialIndexingMode(const Rendering::RenderingDeviceCapabilities& caps);
    MaterialIndexingMode GetMaterialIndexingMode() const { return m_IndexingMode; }

    bool IsBindlessEnabled() const { return m_BindlessEnabled.load(std::memory_order_relaxed); }
    DescriptorSetHandle BindlessTextureSet() const { return m_BindlessTextureSet; }
    static Rendering::DescriptorSetLayoutDesc GetBindlessTextureSetLayout();
    static Rendering::DescriptorSetLayoutDesc GetBindlessTextureSetLayout(uint32_t maxTextures);
    uint32_t ResolveDefaultBindlessIndex(StringId slotName) const;
    // The same per-slot default as a handle, for the classic (non-bindless) path
    // where a descriptor write needs the texture itself rather than its index.
    // Takes the raw binding name: unlike the bindless path this also serves shader
    // bindings that are not well-known material slots.
    TextureHandle ResolveDefaultTexture(std::string_view bindingName) const;

    // Classic mode: the set-1 bind group `material` samples its textures
    // through, built on first use and rebuilt after any slot rebind. Returns an
    // invalid handle in Bindless mode — callers there bind BindlessTextureSet().
    DescriptorSetHandle MaterialTextureSet(const Material& material);
    // Classic mode: the all-defaults set, for draws with no material in hand.
    DescriptorSetHandle DefaultMaterialTextureSet();

    // Register a texture in the global bindless SAMPLED_IMAGE array and return its index.
    // Deduped by texture (+ view: arraySlice/mipLevel/aspect); the sampler is selected
    // per-draw shader-side from the shared sampler array, so it's not part of the key.
    // Returns 0 on failure (bindless disabled, invalid handle).
    uint32_t GetBindlessIndex(TextureHandle tex);
    // Advanced: full BindlessTextureDesc (array slices, mip levels, aspect).
    uint32_t GetBindlessIndex(const BindlessTextureDesc& desc);

    // Evict all bindless cache entries for a texture (all view variants) and free
    // the descriptor slots. Thread-safe.
    //
    // PRECONDITION: callers must FIRST repair every Material::m_BindlessTextureIndices
    // entry that points at a slot owned by this texture, redirecting it to a
    // default via ResolveDefaultBindlessIndex (or a freshly-uploaded replacement).
    // Slots are parked for delayed reuse but eventually get re-issued; a material
    // still holding the old index would then sample the new occupant. Evict()
    // honours this contract by walking the material bindings first — any new
    // caller must do the same.
    void InvalidateBindless(TextureHandle tex);

    // Park a dynamically created texture — plus every bindless cache entry that
    // references it — for destruction on the render thread's FlushPendingUploads
    // drain. The worker-safe counterpart of InvalidateBindless + IDevice
    // DestroyTexture for textures the caller created directly (video frames):
    // it takes only m_BindlessMutex and appends to a queue, so ECS wave workers
    // may call it.
    //
    // What deferral buys is ORDER, not mutual exclusion — IDevice's own destroy
    // entry points are already deferred and mutex-guarded. Retiring the bindless
    // slot is the part that cannot happen mid-tick: DestroyBindlessTexture parks
    // the descriptor index against BindlessResourceManager's generation counter,
    // and the drain runs on the render thread AFTER the tick that repaired the
    // materials pointing at it. Same PRECONDITION as InvalidateBindless: repair
    // every material bindless index pointing at this texture FIRST.
    void DiscardTextureDeferred(TextureHandle tex);

    /// A texture from a mip chain in memory, uploaded with one submit on the render thread; release it with
    /// DiscardTextureDeferred. Precondition: each level's Pixels holds SizeBytes bytes, and level 0 is inside the
    /// device's 2D extent limit. Invalid, with nothing left on the device, when RefuseMipChain refuses `levels`
    /// (`refusal` names the cause and the fix) or the device refuses the texture (`refusal` names the cause).
    TextureHandle CreateTextureFromMips(Rendering::TextureFormat format,
                                        std::span<const Rendering::TextureMipUploadEntry> levels,
                                        const char* debugName, std::string& refusal);

    // ── Samplers + defaults ───────────────────────────────────────────────
    // Retrieve (or lazily create) the cached sampler for a standard preset, built from
    // ResolveSamplerPreset(preset, profile) with the profile Initialize received.
    SamplerHandle GetSampler(SamplerPreset preset);

    // Default textures (1x1 fallbacks bound when a material slot has no texture assigned).
    TextureHandle GetDefaultWhiteTexture() const { return m_DefaultWhiteTexture; }
    TextureHandle GetDefaultBlackTexture() const { return m_DefaultBlackTexture; }
    TextureHandle GetDefaultFlatNormalTexture() const { return m_DefaultFlatNormalTexture; }
    TextureHandle GetDefaultLensFlareTexture() const { return m_DefaultLensFlareTexture; }
    // Shape defaults for a sampled-image slot nothing provides (MaterialBinder): a slot's default
    // has the slot's view dimension, or a backend that validates the whole bind group (WebGPU)
    // rejects it. A 1x1 white one-layer 2D-array view, and a 1x1 black cube (a missing
    // environment adds no light).
    TextureHandle GetDefaultWhiteArrayTexture() const { return m_DefaultWhiteArrayTexture; }
    TextureHandle GetDefaultBlackCubeTexture() const { return m_DefaultBlackCubeTexture; }
    // The black stand-ins of the other view dimensions, for an unwired set-0 image of a pipeline node
    // (Pipeline::Nodes::Detail::Set0BlackImages): a 1x1 one-layer 2D-array view and a 1x1x1 3D image.
    TextureHandle GetDefaultBlackArrayTexture() const { return m_DefaultBlackArrayTexture; }
    TextureHandle GetDefaultBlackVolumeTexture() const { return m_DefaultBlackVolumeTexture; }
    // Bindless indices of the default textures (0 when bindless is disabled).
    uint32_t DefaultWhiteBindlessIndex() const { return m_DefaultWhiteBindlessIndex; }
    uint32_t DefaultBlackBindlessIndex() const { return m_DefaultBlackBindlessIndex; }
    uint32_t DefaultFlatNormalBindlessIndex() const { return m_DefaultFlatNormalBindlessIndex; }
    // Bindless index of the default an UNASSIGNED slot at `ordinal` samples
    // (UnassignedSlotDefault in Material.h).
    uint32_t UnassignedSlotBindlessIndex(uint32_t ordinal) const;

    // ── GPU texture cache ─────────────────────────────────────────────────
    // Declare a texture's color space and cook usage for a consumer that binds it by GUID, not
    // through a material slot (the terrain material table, the ocean's normal and foam textures).
    // No slot classifies such a texture, so an untagged normal map would upload as sRGB.
    //
    // Call it BEFORE GetOrUpload; the export reads only stored tags. A write stores the value that
    // applies, as a write drops a bind's session value. An explicit color space wins; the usage only
    // widens. A repeat that the stored tags serve reads them only. Unknown and Auto mean "no opinion".
    //
    // Callable from ECS extraction workers: a newly tagged texture that is already resident is
    // refreshed through RequestReupload (parked for the render thread), never through Evict,
    // whose material-registry walk and DestroyTexture are render-thread only.
    void DeclareTextureClassification(const GUID& textureGuid, TextureColorSpace colorSpace,
                                      TextureCookUsage usage);

    // Cached GPU texture handle for `textureGuid`, or invalid until uploaded or after failure.
    // Import-cook sources load asynchronously via AssetManager and upload in FlushPendingUploads.
    // KTX2, SVG, and any texture when no engine runs upload synchronously on the calling thread.
    TextureHandle GetOrUpload(const GUID& textureGuid);

    // After GetOrUpload gave an invalid handle: true while the upload is scheduled, false when
    // the texture cannot be uploaded (a failure is cached as no texture until its file changes).
    bool IsUploadPending(const GUID& textureGuid) const;

    // True when this texture's sampled alpha is provably 1.0 over every texel, so a consumer's
    // alpha path (cutout, screen-door, alpha-to-coverage) has nothing to resolve and can be
    // skipped outright. Answers the cutoff-INDEPENDENT question: "is there any alpha here at
    // all", not "does it discard at threshold T".
    //
    // Conservative on every uncertainty — an unresolvable GUID, an undecodable container, or a
    // decode deferred by the probe's concurrency cap all report false, which keeps the caller's
    // alpha path. Only a definite answer turns it off, so a wrong reading can cost work, never
    // correctness.
    //
    // Cached per (GUID, load epoch) so a hot-reloaded texture is re-probed rather than answered
    // from the pre-edit file; a deferred probe is never cached. Callable from ECS extraction
    // workers.
    bool AlphaIsUniformlyOpaque(const GUID& textureGuid);

    // Resolve a material texture reference (authored GUID string + optional
    // source-relative path companion) to the canonical asset GUID, mirroring the
    // scene loader's guid-then-path ladder. Non-GUID sentinels ("__embedded:N")
    // yield Null and route to embedded handling. A texture that is found by its path is
    // noted for `material` (ReferencesFoundByPath), once. A null `material` notes nothing.
    GUID ResolveTextureRefGuid(const GUID& material, const std::string& guidStr, const std::string& pathStr) const;
    // The same resolution against `registry`: the engine's registry for a Player, the staged textures for the
    // export's variant cook, so that both resolve a material's texture to one GUID.
    static GUID ResolveTextureRefGuid(AssetRegistry& registry, const std::string& guidStr, const std::string& pathStr);

    // Drop a single texture from the GPU + bindless caches so the next
    // GetOrUpload reloads (skybox HDRI swaps, hot-reload paths). Repairs
    // material bindings to defaults first and re-queues them for rebind.
    void Evict(const GUID& textureGuid);
    // An asset event on `textureGuid`. While its asset stays loaded the texture is uploaded again
    // and everything that samples it keeps the old one until then (RequestReupload). Once the
    // asset left memory, or its file is gone, the texture is evicted. Render thread.
    void OnAssetChanged(const GUID& textureGuid);
    // The file of `textureGuid` was created or written. A shown texture that the AssetManager does not hold
    // is evicted, so its slots load the file again; one it holds waits for its AssetReloaded. A failed load,
    // or one that has not landed and can have read the file before the write, loads again. Render thread.
    void OnFileWritten(const GUID& textureGuid);
    // Thread-safe, non-blocking request to re-upload a texture (e.g. after an
    // import-setting change). The swap runs on the render thread at the next
    // FlushPendingUploads — materials keep sampling the old texture until the
    // new one is ready (no default-texture gap).
    void RequestReupload(const GUID& textureGuid);
    // Re-run the asset decode + import cook for a loaded texture (async, via
    // AssetManager::StartAsyncReload) so a cook-setting change (compression /
    // usage / mips meta) rebuilds the cached artifact; the reload's
    // AssetReloaded event then uploads it again (OnAssetChanged). No-op while the asset
    // isn't resident — the next load cooks with fresh meta anyway. `priority`: High for a
    // person's setting edit, Low for a usage re-key a material bind starts.
    void RequestRecook(const GUID& textureGuid, AssetLoadPriority priority);
    // Hand a reloaded model's embedded images to the materials that sample it,
    // then release the embedded textures no model references any more. Every
    // material slot ResolveEmbeddedTextures bound from this model and still
    // binding one of its textures is rebound to the
    // same image index of `images` first, or to its awaited default when
    // `images` lacks it (empty: the model left memory), so no material binds a
    // texture when it is destroyed. A tracked slot still awaiting its image
    // takes it once `images` supplies it, unless an asset texture bind owns the
    // slot. Called by the Model hot-reload subscriber.
    // Render thread only.
    void ReloadEmbeddedForModel(const GUID& modelGuid, std::span<const EmbeddedImage> images);

    // Ends each bindless park whose frames are over; its element then shows the default white texture.
    // Render thread only: once per frame, after the device's BeginFrame (the spine's per-frame stage).
    void RetireBindlessParks();

    // GPU-upload all completed async loads and bind them to waiting materials.
    // Render thread only — called once per frame from BeginWorldDrawFrame.
    void FlushPendingUploads();

    // ── Material texture binding ──────────────────────────────────────────
    // Assign a texture + its bindless index to a material slot in one call. An
    // invalid handle is a texture that failed to upload: the slot takes its
    // awaited default (BindAwaitedTexture). The texture binds with no variance companion.
    void BindMaterialTexture(Material* mat, StringId slotName, TextureHandle tex);
    // An ASSIGNED slot whose texture is not resident (its load is pending, it
    // was evicted for a reload, or it failed): binds AwaitedSlotDefault's
    // bindless index and marks the slot awaited on the material
    // (Material::MarkTextureAwaited), so the Classic bind group and the DDGI map
    // atlas, which read the slot's texture, treat it the same way.
    void BindAwaitedTexture(Material* mat, StringId slotName);

    // Return a slot to its authored binding after a runtime override (video
    // texture) ends: re-binds the texture the material's document declared for
    // the slot (the tracked BindMaterialTextureRef edge), or clears the slot to
    // its bindless default when the document declares none. An authored texture
    // that is not resident binds once its load lands; this never waits for it.
    // Callable from ECS wave workers.
    void RestoreMaterialTextureBinding(Material* mat, const GUID& matGuid, StringId slotName);

    // Queue a (material, slot, texture) bind and kick off an async load if one
    // isn't already in flight. The upload + bind happen on the render thread in
    // FlushPendingUploads. `replaces`: the texture takes the place of the one the cache holds, as a
    // hot swap does; a load that fails then leaves the old one.
    void ScheduleMaterialTextureLoad(const GUID& texGuid, const GUID& matGuid, StringId slotName,
                                     bool replaces = false);

    // One texture of a material document, whose reference resolved to an asset.
    struct MaterialTextureRef
    {
        StringId SlotName;
        GUID TexGuid;
    };
    // BindMaterialTextureRef for all textures of one document. Every slot tags its texture before the first load
    // starts: a texture in two slots (occlusion with metallic-roughness) then loads once, under the settings that
    // serve both.
    void BindMaterialTextureRefs(Material* mat, const GUID& matGuid, std::span<const MaterialTextureRef> refs,
                                 std::optional<float> maskCutoff);

    // Tag the texture's import settings and bind it to the slot: at once when resident, else when
    // its load lands; records the edge for hot reload. `maskCutoff` is the material's
    // MaterialDocument::MaskCutoff, which turns on alpha coverage for an opacity slot's texture.
    void BindMaterialTextureRef(Material* mat, const GUID& matGuid, StringId slotName,
                                const GUID& texGuid, std::optional<float> maskCutoff);

    // One material slot names no image file: drop its tracked edge, the bind that waits for it, and the claim of
    // an embedded image.
    void UntrackMaterialTextureRef(const GUID& matGuid, StringId slotName);

    // Resolve embedded texture references ("__embedded:N") on a material using
    // the model's embedded images. Call after RegisterMaterialFromDocument.
    void ResolveEmbeddedTextures(Material* mat, const MaterialDocument& doc,
                                 const GUID& modelGuid,
                                 const Vector<EmbeddedImage>& embeddedImages);

    // Update a material's texture bindings from a MaterialDocument without
    // recompiling the pipeline. Binds as registration does (BindMaterialTextureRef):
    // a resident upload at once, otherwise once its worker load lands, so the
    // editor's texture assign never decodes on the calling thread. Render thread.
    void UpdateMaterialTextures(const GUID& materialGuid, const MaterialDocument& doc);

    // True when no texture decode is still pending for this material — every
    // referenced slot either bound synchronously or completed its async decode
    // + bind. Thumbnail consumers poll this to defer GPU readback.
    bool IsMaterialTextureBindingComplete(const GUID& matGuid) const;

    // The first texture slot of `doc` that names a texture which does not exist: a non-empty reference
    // that is not an embedded one and resolves (ResolveTextureRefGuid) to no registered asset. Such a
    // slot binds its declared default with no failure, so a consumer that must not take a default (the
    // far form's bake) asks here. Empty when every slot resolves or is empty.
    std::string FindMissingTextureSlot(const MaterialDocument& doc) const;

    // The same question asked of the whole world rather than one material: how
    // many (material, slot) bindings are still waiting on a decode. Non-zero
    // means at least one material is rendering a bindless default in place of
    // an authored texture, so a frame captured now is a transient state that
    // looks exactly like a binding failure. A first bind tags the texture's
    // cook usage, so on a cold derived cache this stays non-zero for as long as
    // the block-compression encode takes — seconds to minutes, not frames.
    // Reported by get_editor_state and on every take_screenshot response, which
    // is what lets a capture harness tell "not bound yet" from "never binds".
    size_t PendingMaterialTextureBindCount() const;

    // Report the pending binds, from the request through decode and upload to the slot
    // bind, as the render.texture-upload gate.
    void ReportLoadingWork(SceneLoadTracker& tracker);

    // The distinct textures those pending bindings wait on: what the editor's status bar
    // counts, since several materials and slots can wait on one texture.
    size_t PendingMaterialTextureCount() const;

    // Debug: calls `fn` once for each cached texture that is live on the device. Failed
    // loads (cached without a texture) are skipped. Empty on a backend that does not implement
    // IDevice::DebugDescribeTexture (only Metal does).
    void DebugEnumerateResidentTextures(const std::function<void(const ResidentTextureInfo&)>& fn) const;

    // Drop all reference tracking for a material being unregistered (installed
    // as the MaterialRegistry pre-unregister callback).
    void OnMaterialUnregistered(const GUID& matGuid);

    // ── Resolve .cube LUTs ────────────────────────────────────────────────
    // Resolve the LUT GPU textures + domain metadata for a post-process state.
    // Returns false only if the device is missing; out is always usable
    // (identity fallbacks).
    bool TryGetCubeLutGpuBinding(const PostProcessSettings& pp, CubeLutGpuBindingState& out) const;
    // Writes a push member the uploaded LUT owns (lutInputEncoding, lutSize3d, lutFlags, the domains)
    // by name, for any pass that samples the LUT; false for a name it does not own.
    static bool TryWriteCubeLutPushMember(const std::string& name,
                                          const CubeLutGpuBindingState& lut,
                                          Rendering::NamedPushConstantWriter& pcw);
    // Drop a single LUT so it re-parses/re-uploads on next use.
    void EvictCubeLut(const GUID& lutGuid);

    // Test-only hooks for verifying hot-reload propagation in isolation.
    void TrackMaterialTextureRefForTesting(const GUID& matGuid, StringId slotName, const GUID& texGuid);
    size_t CountMaterialsReferencingTextureForTesting(const GUID& texGuid) const;
    bool MaterialTextureRefForTesting(const GUID& matGuid, StringId slotName, GUID& outTexGuid) const;

  private:
    friend struct TextureCoverageUploadTestAccess;
    friend struct TextureUploadBatchTestAccess;
    friend struct EmbeddedLoadTestAccess;
    friend struct FarRepresentationTestAccess;
    friend struct TextureFileComesBackTestAccess;
    // Widen the texture's cook usage to serve `usage` for the slot (materialGuid, slotName), or for
    // a declaration when materialGuid is null, in `target`. Returns true when it recorded a new tag.
    bool EnsureTextureCookUsageTagged(const GUID& texGuid, TextureCookUsage usage, const GUID& materialGuid,
                                      StringId slotName, TextureTagTarget target);
    // Record the coverage default for this session on a texture that a Mask material with `maskCutoff`
    // reads through an opacity slot, or lower its cutoff (MaskedTextureCoverageCutoff). Returns true
    // when it recorded a new value.
    bool EnsureMaskedTextureCoverageTagged(const GUID& texGuid, StringId slotName, std::optional<float> maskCutoff,
                                           const GUID& materialGuid);
    // What a texture reads as before a surface's `linear` declaration makes it data.
    enum class ColorRead : uint8_t
    {
        Data,      // Nothing marks it as color.
        SrgbRow,   // Its color space is set to sRGB.
        ColorSlot, // A color slot binds it (its cook usage is Color).
    };
    static ColorRead FindColorRead(const GUID& texGuid);
    // Warns once per texture that the bind of `reader` made it data where it was color (`before`) for this session.
    void ReportColorTurnedIntoData(const GUID& texGuid, std::string_view reader, ColorRead before);
    // Records what one slot reads of the texture: color space, cook usage, then the Mask coverage policy,
    // whose check reads the usage. Each flag is true when that tag is new.
    struct NewTextureTags
    {
        bool Color = false;
        bool Cook = false; // usage or coverage, both folded into the cook key
    };
    NewTextureTags TagTextureForSlot(const GUID& texGuid, Material* mat, const GUID& matGuid, StringId slotName,
                                     std::optional<float> maskCutoff);
    // TagTextureForSlot for every slot that binds the texture, with the cutoff the slot kept. False when none does.
    bool TagTextureForBoundSlots(const GUID& texGuid);

    // Creates (or re-creates, after a device-lost rebuild) every device-scoped
    // resource: the active indexing mode's material plumbing plus the sampler
    // cache, default textures and identity LUTs both modes share. Called by
    // Initialize and ReprovisionAfterDeviceRebuild.
    bool CreateDeviceScopedResources();
    void CreateBindlessResources();
    void CreateDefaultTexturesAndLuts(IDevice* dev);
    void PublishBindlessDefaults();
    void InitializeMaterialBindingCache();

    // Single write point for a material texture slot: keeps the CPU handle, the
    // bindless index and the Classic bind group consistent. Every repair path
    // (upload flush, hot swap, eviction) routes through it so no mode can be
    // updated without the others. A normal slot also takes the entry's variance companion.
    void ApplyMaterialSlotBinding(Material* mat, StringId slotName, const TextureGPUCache::Entry& entry,
                                  uint32_t bindlessIndex);
    // BindMaterialTexture for a cache entry: the texture and its normal-variance companion.
    void BindCachedMaterialTexture(Material* mat, StringId slotName, const TextureGPUCache::Entry& entry);
    // GetOrUpload's whole cache entry.
    TextureGPUCache::Entry GetOrUploadEntry(const GUID& textureGuid);
    // Free an entry's textures: their bindless slots first, then the textures. The caller has
    // already repointed every material that bound them (the InvalidateBindless precondition).
    void RetireCacheEntry(const TextureGPUCache::Entry& entry);

    uint32_t DefaultBindlessIndex(SlotDefaultTexture texture) const;
    TextureHandle DefaultTexture(SlotDefaultTexture texture) const;

    // Re-upload a texture and atomically swap every material slot bound to it,
    // then destroy the old texture (no default-texture gap, unlike Evict).
    // Render-thread only; called from FlushPendingUploads.
    void HotSwapTexture(const GUID& textureGuid);
    // The new cache entry a hot swap binds: the AssetManager's `resident` instance, whose payload is
    // the one of the last reload, re-uploaded under the current color space; with none, a texture that
    // no cook reads, through GetOrUploadEntry. Render-thread only.
    TextureGPUCache::Entry UploadForHotSwap(const GUID& textureGuid, SharedPtr<TextureAsset> resident);
    // Repoint every material slot bound to `textureGuid` from `oldEntry` to `newEntry`, which the
    // cache now holds, then free `oldEntry`. Render-thread only.
    void SwapBoundTexture(const GUID& textureGuid, const TextureGPUCache::Entry& oldEntry,
                          const TextureGPUCache::Entry& newEntry);

    // Park a GPU texture this thread uploaded but lost the race to publish, for
    // the render thread to destroy in FlushPendingUploads. Callable from any
    // thread; see m_PendingGpuDiscards.
    void ParkDuplicateTexture(TextureHandle texture);

    // Every field the registered view is built from. A field the view depends on
    // but the key omits aliases two different views onto one slot — mipCount is
    // in here because a single-level view and a full-mip-chain view of the same
    // slice are not interchangeable (BindlessTextureDesc::mipCount).
    struct BindlessCacheKey
    {
        uint64_t textureId;
        uint32_t arraySlice = 0;
        uint32_t mipLevel = 0;
        uint32_t mipCount = 1;
        TextureAspect aspect = TextureAspect::Color;
        bool operator==(const BindlessCacheKey& o) const
        {
            return textureId == o.textureId && arraySlice == o.arraySlice &&
                   mipLevel == o.mipLevel && mipCount == o.mipCount && aspect == o.aspect;
        }
    };
    struct BindlessCacheKeyHash
    {
        size_t operator()(const BindlessCacheKey& key) const
        {
            uint64_t hash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, key.textureId);
            hash = Hashing::Fnv1a64Value(hash, key.arraySlice);
            hash = Hashing::Fnv1a64Value(hash, key.mipLevel);
            hash = Hashing::Fnv1a64Value(hash, key.mipCount);
            hash = Hashing::Fnv1a64Value(hash, key.aspect);
            return static_cast<size_t>(hash);
        }
    };
    struct BindlessCacheEntry
    {
        uint32_t bindlessIndex = 0;
        BindlessTextureHandle bindlessHandle = Rendering::kInvalidBindlessTexture;
        // Custom-view path: when slice/aspect/mip diverge from defaults a
        // TextureView is created and destroyed with the cache entry.
        TextureViewHandle bindlessView{};
    };
    BindlessCacheEntry RegisterTextureBindless(const BindlessTextureDesc& desc);

    // Record modelGuid -> derivedGuid (dedup within the parent) and bump the
    // shared-content refcount on first reference. See m_EmbeddedContentRefs.
    void TrackEmbeddedDerived(const GUID& modelGuid, const GUID& derivedGuid);
    // Tags `textureGuid` for its slots (with the Mask cutoff each kept at its bind) and evicts it, so they load it
    // again. No effect on a texture with no slot.
    void TagSlotsAndLoadAgain(const GUID& textureGuid);

    // One bind owns a slot, the last one. ClaimSlotForImage and ReleaseSlotLocked are the two changes of its
    // owner: each drops the bind that waits for the slot. The caller changes what the slot shows before it returns.

    // Image `imageIndex` of `modelGuid`'s embedded images takes `matGuid`'s slot, read by a material with
    // `maskCutoff` (MaterialDocument::MaskCutoff). A file's tracked edge stays (m_MaterialTextureRefs).
    void ClaimSlotForImage(const GUID& matGuid, const GUID& modelGuid, StringId slotName, uint32_t imageIndex,
                           std::optional<float> maskCutoff);
    // An image file, or no texture, takes `matGuid`'s slot: an embedded image that owned it does not own it now.
    void ReleaseSlotLocked(const GUID& matGuid, StringId slotName);
    // Drop the bind that waits for `matGuid`'s slot, so its texture does not land there.
    void DropWaitingBindLocked(const GUID& matGuid, StringId slotName);

    // The document of `mat` names the embedded image `reference` ("__embedded:N") for the slot: the image takes
    // the slot. The model is the one whose image a slot of `mat` took before (ResolveEmbeddedTextures). Without
    // one, the slot shows its default.
    void RebindEmbeddedImage(Material* mat, StringId slotName, std::string_view reference,
                             std::optional<float> maskCutoff);
    // RebindEmbeddedImage for a model that left memory: binds the texture that the service holds or loads for the
    // image. False when it has none; the slot is then unchanged.
    bool BindHeldEmbeddedImage(Material* mat, StringId slotName, const GUID& modelGuid, uint32_t imageIndex);

    // For a slot that an embedded image owns: true when it shows one of `imageTextures` or awaits a texture, so
    // the image that replaces those textures takes it. False when it shows a runtime texture (a video) or none.
    static bool ShowsEmbeddedImage(const Material& mat, StringId slotName,
                                   std::span<const TextureHandle> imageTextures);

    // Bind `mat`'s slot to `images[imageIndex]`, or to the slot's awaited
    // default when that image is missing or has no bytes. Returns whether the
    // image bound. The slot is claimed for the image (ClaimSlotForImage), with this `maskCutoff`.
    bool BindEmbeddedImage(Material* mat, StringId slotName, const GUID& modelGuid, uint32_t imageIndex,
                           std::span<const EmbeddedImage> images, std::optional<float> maskCutoff);

    struct EmbeddedImageUse;
    // The use of the model's image that serves `mat`'s slot, widened for it (AddEmbeddedTextureUse). When
    // its key changes, the model's other slots that take the image as the same class move to the new key.
    const EmbeddedImageUse& WidenEmbeddedImageUse(const Material* mat, StringId slotName, const GUID& modelGuid,
                                                  uint32_t imageIndex, const EmbeddedImage& image,
                                                  std::optional<float> maskCutoff);
    // Bind every slot that shows the model's image `imageIndex` as `textureClass` (ShowsEmbeddedImage) to `key`:
    // at once when it is resident, else at the drain, with the slot's default until then. Then the model releases
    // `previousKey`.
    void MoveEmbeddedImageSlots(const GUID& modelGuid, uint32_t imageIndex, EmbeddedTextureClass textureClass,
                                const GUID& previousKey, const GUID& key);

    struct PendingTextureBind
    {
        GUID MaterialGuid;
        StringId SlotName{};
        GUID TextureGuid;
        // An embedded image's bind: its key is no asset, so it is not tracked for asset
        // eviction, and an Evict of that GUID drops it.
        bool Embedded = false;
    };
    struct ResolvedBind;
    bool TakeResolvedBindLocked(const PendingTextureBind& bind, std::pmr::vector<ResolvedBind>& resolved);

    // The CPU half of a texture upload (TextureService.cpp): an adopted cooked container, or a
    // raw decode with its mip chain built. Built off the render thread for the async paths.
    struct PreparedTextureUpload;
    struct PendingGpuUpload
    {
        GUID TextureGuid;
        SharedPtr<Asset> TextureAsset; // keeps decoded pixels alive until upload runs
        uint32_t Epoch = 0;
        // Set when an upload job already ran the CPU half on a worker, on its own instance; null
        // runs it at the drain (an AssetManager instance, which only the render thread reads).
        std::shared_ptr<const PreparedTextureUpload> Prepared;
        // Log the upload's timing (an assign's upload); an AssetManager load's stays quiet.
        bool LogTiming = false;
        // A hot swap started the load: the upload takes the place of the texture that the cache holds.
        bool Replaces = false;
    };

    // How a slot bind loads a texture that is not resident on the GPU.
    enum class TextureLoadRoute
    {
        // An AssetManager load: adopts a cooked artifact or cooks on a miss (registration).
        AssetManagerLoad,
        // The editor's texture assign and a restored override: a cook source takes the
        // AssetManager load too (it cooks on a miss); any other texture runs an upload job that
        // decodes it and builds its mips on a worker.
        UploadJob,
    };
    void BindMaterialTextureSlots(Material* mat, const GUID& matGuid, std::span<const MaterialTextureRef> refs,
                                  std::optional<float> maskCutoff, TextureLoadRoute route);
    // Records what the slot needs of the texture's import settings, before an upload or a load reads them.
    void TagMaterialTexture(Material* mat, const GUID& matGuid, const MaterialTextureRef& ref,
                            std::optional<float> maskCutoff);
    // Binds the texture to the slot under the import settings that it has now.
    void BindMaterialTextureSlot(Material* mat, const GUID& matGuid, const MaterialTextureRef& ref,
                                 TextureLoadRoute route);
    // Queues the (material, slot, texture) bind and runs the CPU half of the upload on a job on a
    // texture instance of its own; FlushPendingUploads submits it. A cook source is handed to
    // ScheduleMaterialTextureLoad instead. A texture the AssetManager
    // already holds is queued for the drain instead, which prepares it on the render thread: its
    // instance is shared, and a reload swaps the payload in place. Thread-safe.
    void ScheduleTextureUploadJob(const GUID& texGuid, const GUID& matGuid, StringId slotName);
    void RunTextureUploadJob(const GUID& texGuid, uint32_t epoch, const std::shared_ptr<std::atomic<bool>>& cancel);
    // Queues the embedded bind and, once per key, a load of the image through the import cook
    // (AssetManager::LoadEmbeddedTexture). FlushPendingUploads starts the load, then uploads and binds. Render thread.
    void ScheduleEmbeddedLoad(const GUID& key, const GUID& matGuid, StringId slotName, const GUID& modelGuid,
                              uint32_t imageIndex, const EmbeddedImage& image, const EmbeddedTextureUses& uses);
    // Starts the loads that wait in m_DeferredEmbeddedLoads. Render thread.
    void StartDeferredEmbeddedLoads();
    // Ends an embedded load: prepares the upload of `texture` (null: the load failed or was cancelled) from
    // `prepared`, which holds its path and color space, and queues it. Any thread.
    void FinishEmbeddedLoad(const GUID& key, uint32_t epoch, const std::shared_ptr<std::atomic<bool>>& cancel,
                            const TextureCookSettings& settings, std::shared_ptr<PreparedTextureUpload> prepared,
                            SharedPtr<TextureAsset> texture);
    // A job's result, queued for the drain, which uploads it or publishes its failure. Takes the lock.
    void CompleteUploadJob(const GUID& texGuid, uint32_t epoch, const std::shared_ptr<std::atomic<bool>>& cancel,
                           std::shared_ptr<const PreparedTextureUpload> prepared);
    // Gives up an upload job that ended without CompleteUploadJob, because it threw: the next bind of the texture
    // loads it again, and no bind waits for it. No effect on a job that completed or was cancelled.
    void AbandonUploadJob(const GUID& texGuid, const std::shared_ptr<std::atomic<bool>>& cancel);
    struct UploadJobEnd;
    // Cancels every upload job and waits for the running ones to finish (Shutdown, destructor).
    void DrainUploadJobs();
    // The CPU half: adopt `resident` (or load the texture, adopting a cooked artifact when one
    // matches) and, for a raw decode, expand, swizzle and build the mip chain. Only reads the
    // asset. Any thread for an instance of its own; an AssetManager instance (`resident`) only on
    // the render thread, where reloads swap its payload. Checks `cancel` (may be null) between
    // stages. Null when cancelled.
    static std::shared_ptr<const PreparedTextureUpload> PrepareUpload(const GUID& textureGuid,
                                                                      SharedPtr<TextureAsset> resident,
                                                                      const std::atomic<bool>* cancel,
                                                                      bool logTiming);
    // PrepareUpload's half after the load: `texAsset`'s container as it is, or its raw pixels
    // expanded, swizzled by the settings of `prepared->Path` and mipped under `cookSettings`.
    // `prepared` holds the path, the color space and the load time. Null when cancelled.
    static std::shared_ptr<const PreparedTextureUpload> PrepareLoadedUpload(SharedPtr<TextureAsset> texAsset,
                                                                            std::shared_ptr<PreparedTextureUpload> prepared,
                                                                            const TextureCookSettings& cookSettings,
                                                                            const std::atomic<bool>* cancel);
    // The upload half: create, upload and publish (or publish the failure), in a submission of its
    // own. GetOrUpload's path (an extraction worker) and the hot swap; FlushPendingUploads batches.
    TextureGPUCache::Entry SubmitPreparedUpload(const GUID& textureGuid, const PreparedTextureUpload& prepared);
    // Creates a ready upload's texture and its normal-variance companion, fills a staging buffer for
    // each and appends them to `batch`, the companion after its texture. No texture, with `refusal`
    // set, when the device refuses the format, the texture or the buffer; the companion is optional.
    TextureGPUCache::Entry StagePreparedUpload(const PreparedTextureUpload& prepared,
                                               std::vector<Rendering::StagedTextureUpload>& batch,
                                               const char*& refusal);
    // A texture that does not upload (the device refuses it, or its prepare fails) fails as a failed
    // load does: one error line with `reason` (none for an empty one: the load logged its error), and
    // the texture cached as no texture until an Evict or a reupload, so its binds take the slot
    // default and leave the pending set, and GetOrUpload does not try again.
    TextureGPUCache::Entry PublishFailedUpload(const GUID& textureGuid, const std::filesystem::path& path,
                                               const char* reason);
    // Logs the load and mip times of an upload that asked for timing, and `stepMs` under the name
    // `step`: "upload" for a submission of its own, "stage" for a texture of a batched flush.
    void LogUploadTiming(const PreparedTextureUpload& prepared, const char* step, double stepMs) const;
    // Publish uploaded textures under their GUID; an entry another thread published first wins,
    // and these are parked for the render thread to destroy. Returns the published entry.
    TextureGPUCache::Entry PublishUploadedEntry(const GUID& textureGuid, const TextureGPUCache::Entry& uploaded);

    struct CubeLutGpuCacheKey
    {
        GUID AssetGuid{};
        Rendering::TextureFormat Format = Rendering::TextureFormat::R32G32B32A32_FLOAT;
        bool operator==(const CubeLutGpuCacheKey& other) const
        {
            return AssetGuid == other.AssetGuid && Format == other.Format;
        }
    };
    struct CubeLutGpuCacheKeyHash
    {
        size_t operator()(const CubeLutGpuCacheKey& key) const
        {
            const uint64_t formatHash = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, key.Format);
            return static_cast<size_t>(Hashing::HashCombine(std::hash<GUID>{}(key.AssetGuid), formatHash));
        }
    };

    // Record a material-references-texture edge for hot-reload propagation.
    // Caller must hold m_PendingTexturesMutex.
    void TrackMaterialTextureRefLocked(const GUID& matGuid, StringId slotName, const GUID& texGuid);
    void UntrackMaterialTextureRefLocked(const GUID& matGuid, StringId slotName);
    void UntrackAllMaterialTextureRefsLocked(const GUID& matGuid);
    // The Mask cutoff an opacity slot kept at its bind (m_MaskCutoffsByMaterial). Caller holds m_PendingTexturesMutex.
    void KeepMaskCutoffLocked(const GUID& matGuid, StringId slotName, std::optional<float> maskCutoff);
    std::optional<float> KeptMaskCutoffLocked(const GUID& matGuid, StringId slotName) const;

    // The cancel flags of upload jobs and embedded loads, by texture.
    using UploadCancels = FastHashMap<GUID, std::shared_ptr<std::atomic<bool>>>;
    // Withdraw every in-flight texture load so no completion callback runs after
    // the queues it writes into are cleared.
    // Caller must hold m_PendingTexturesMutex, and give the result to WithdrawEmbeddedLoads.
    [[nodiscard]] UploadCancels WithdrawTextureLoadsLocked();
    // Ends the cancelled embedded loads that wait for the asset decode gate. Caller must not hold
    // m_PendingTexturesMutex: a load that ends here takes it.
    static void WithdrawEmbeddedLoads(const UploadCancels& cancelled);

    IDevice* m_Device = nullptr;
    std::unique_ptr<CpuTextureSources> m_CpuTextureSources;
    MaterialRegistry* m_Materials = nullptr;

    std::unique_ptr<BindlessResourceManager> m_Bindless;
    // Atomic so a GetBindlessIndex caller off the render thread reads a well-defined
    // value while Reprovision flips it: SystemManager can fork a run of two or more
    // systems of one wave that are not exclusive onto JobSystem workers. It is
    // set false BEFORE the bindless teardown so a concurrent reader bails at its
    // lockless gate instead of dereferencing the half-reset manager, and true again
    // only after CreateBindlessAndDefaults has rebuilt the manager. Relaxed: it
    // gates access, it does not publish other state (m_BindlessMutex does that).
    std::atomic<bool> m_BindlessEnabled{false};
    MaterialIndexingMode m_IndexingMode = MaterialIndexingMode::Bindless;
    // Classic mode only; left uninitialized (and never consulted) on Bindless.
    MaterialBindingCache m_MaterialBindings;
    // Global bindless texture descriptor set (persistent, holds all registered textures).
    DescriptorSetHandle m_BindlessTextureSet{};
    // Bindless index cache keyed by (texture, array slice, mip level, aspect). The
    // sampler is NOT part of the key: post image/sampler split a texture occupies
    // one SAMPLED_IMAGE slot regardless of filter.
    FastHashMap<BindlessCacheKey, BindlessCacheEntry, BindlessCacheKeyHash> m_BindlessTextureIndexCache;
    // Protects m_BindlessTextureIndexCache and m_SamplerCache (the manager has its own mutex).
    mutable std::mutex m_BindlessMutex;

    // Cached standard samplers, created lazily by GetSampler() from
    // ResolveSamplerPreset(preset, m_Profile). Never carry a mip bias: TAAU
    // texture-sharpness compensation is a per-view uniform applied at the material
    // sampling sites (adapter_forward's GE_MaterialTexture overloads), so these
    // descriptors stay valid across live render-scale changes.
    SamplerHandle m_SamplerCache[static_cast<size_t>(SamplerPreset::kCount)]{};
    // The renderer profile Initialize received; read-only afterwards, so record
    // workers read it without the mutex.
    Rendering::RendererProfile m_Profile{};

    // Duplicates produced when two threads registered the same key concurrently
    // (GetBindlessIndex / GetSampler / GetOrUpload). The losing thread is
    // routinely an ECS extraction worker, and the IDevice destroy paths are
    // render-thread-only, so the loser's objects are parked here and retired by
    // FlushPendingUploads.
    struct PendingGpuDiscard
    {
        BindlessTextureHandle Bindless = Rendering::kInvalidBindlessTexture;
        TextureViewHandle View{};
        SamplerHandle Sampler{};
        TextureHandle Texture{};
    };
    std::vector<PendingGpuDiscard> m_PendingGpuDiscards; // guarded by m_BindlessMutex

    // Thread that owns the device-touching paths (captured in Initialize, which
    // runs on the render thread). Debug asserts only: the registration entry
    // points are deliberately callable from ECS extraction workers, but the
    // retirement drain must land back on this thread.
    std::thread::id m_RenderThreadId{};

    // Default fallback textures (1x1 pixels, created during Initialize).
    TextureHandle m_DefaultWhiteTexture{};
    TextureHandle m_DefaultBlackTexture{};
    TextureHandle m_DefaultFlatNormalTexture{};
    TextureHandle m_DefaultLensFlareTexture{};
    TextureHandle m_DefaultWhiteArrayTexture{};
    TextureHandle m_DefaultBlackCubeTexture{};
    TextureHandle m_DefaultBlackArrayTexture{};
    TextureHandle m_DefaultBlackVolumeTexture{};
    TextureHandle m_IdentityLut3D{};
    TextureHandle m_IdentityLut1DStrip{};
    // Bindless indices for default textures (valid when m_BindlessEnabled).
    uint32_t m_DefaultWhiteBindlessIndex = 0u;
    uint32_t m_DefaultBlackBindlessIndex = 0u;
    uint32_t m_DefaultFlatNormalBindlessIndex = 0u;

    // GPU-uploaded texture cache (GUID -> TextureHandle). Avoids re-uploading.
    // Guarded internally: GetOrUpload runs on ECS extraction workers while the
    // render thread uploads and evicts through the same entries.
    TextureGPUCache m_TextureGPUCache;
    mutable FastHashMap<CubeLutGpuCacheKey, CubeLutGpuBindingState, CubeLutGpuCacheKeyHash> m_CubeLutGpuCache;
    mutable FastHashSet<GUID> m_CubeLutWarnedFailureGuids;

    // Parent ModelAsset GUID -> keys of the embedded images it references (EmbeddedTextureKey);
    // ReloadEmbeddedForModel takes the entry of the model it reloads (the parent GUID itself
    // never keys m_TextureGPUCache).
    FastHashMap<GUID, std::vector<GUID>> m_DerivedTextureGuidsByParent;
    // Distinct-parent refcount per key: keys are shared across models whose images have the same
    // content and uses, so eviction only destroys with the last parent.
    FastHashMap<GUID, uint32_t> m_EmbeddedContentRefs;
    // Material GUID -> the model whose embedded images its slots take, and the image of each slot: what a model
    // reload rebinds before it releases the old textures. Under m_PendingTexturesMutex, as m_MaterialTextureRefs,
    // whose edges do not tell whether the file or the image came last: OwnsSlot does.
    struct EmbeddedSlot
    {
        StringId SlotName{};
        uint32_t ImageIndex = 0;
        std::optional<float> MaskCutoff;
        // False after a file, or no texture, took the slot (ReleaseSlotLocked). The entry stays, so the image
        // takes the slot back when the document names it again (RebindEmbeddedImage).
        bool OwnsSlot = true;
    };
    struct EmbeddedMaterialSlots
    {
        GUID ModelGuid;
        std::vector<EmbeddedSlot> Slots;
    };
    FastHashMap<GUID, EmbeddedMaterialSlots> m_EmbeddedSlotsByMaterial;
    // One embedded image of one model as one class: what the model's slots that read it so need of its
    // cook, and the key that gives. A bind of other bytes at the same index (a caller that hands the
    // model new images without a reload) starts the uses again.
    struct EmbeddedImageUse
    {
        uint64_t ContentHash = 0;
        EmbeddedTextureUses Uses;
        GUID Key;
        // The uses that a package's export recorded (kModelEmbeddedTextureUsesMetaKey): they stay as recorded.
        bool Recorded = false;
    };
    using EmbeddedImageUsesByClass = std::array<EmbeddedImageUse, kEmbeddedTextureClassCount>;
    // Model GUID -> its images' uses, by image index. A model reload starts them again. Render thread.
    FastHashMap<GUID, std::vector<EmbeddedImageUsesByClass>> m_EmbeddedImageUsesByModel;
    // The uses that the export of a package recorded for each image of the model, as the package
    // mount holds them; empty for a model whose source cooks (an editor's project or package).
    std::vector<EmbeddedImageUsesByClass> RecordedEmbeddedImageUses(const GUID& modelGuid) const;

    // Textures whose conflicting cook-usage bindings were already reported. A conflict repeats
    // for as long as the content does (every material load binds again, and the ocean declares
    // its textures every frame), so each texture warns once per service lifetime. Written from
    // the main thread and from ECS extraction workers (DeclareTextureClassification).
    FastHashSet<GUID> m_ReportedUsageConflicts;
    std::mutex m_ReportedUsageConflictsMutex;
    // Textures that a `linear` declaration made data where they were color, already reported
    // (ReportColorTurnedIntoData). Each texture warns once per service lifetime.
    FastHashSet<GUID> m_ReportedColorReads;
    std::mutex m_ReportedColorReadsMutex;

    // Async texture loading pipeline:
    //  1. ScheduleMaterialTextureLoad records the (material, slot, texture)
    //     bind and calls AssetManager::LoadAsset (deduped by
    //     m_TextureLoadsKicked).
    //  2. The worker-thread completion callback enqueues a PendingGpuUpload,
    //     holding the loaded asset alive via shared_ptr.
    //  3. FlushPendingUploads (render thread) drains the queue, creates the
    //     GPU texture, then binds anything now resolvable.
    // m_PendingTexturesMutex guards all queues + ref maps below; mutable so
    // const queries (IsMaterialTextureBindingComplete) can lock.
    mutable std::mutex m_PendingTexturesMutex;
    std::vector<PendingGpuUpload> m_PendingGpuUploads;
    std::vector<PendingTextureBind> m_PendingTextureBinds;
    // The render.texture-upload gate; null until ReportLoadingWork. It reads the binds
    // above, so it is declared after them and destroyed before them.
    struct LoadReport;
    std::shared_ptr<LoadReport> m_LoadReport;
    // GUIDs requested for re-upload from another thread; drained + hot-swapped
    // on the render thread at the start of FlushPendingUploads.
    std::vector<GUID> m_PendingTextureReupload;
    // GUIDs with an in-flight AssetManager load (prevents redundant LoadAsset
    // calls when many materials reference the same texture).
    FastHashSet<GUID> m_TextureLoadsKicked;
    // Live AssetLoadHandle per in-flight load — kept so teardown and eviction can
    // withdraw a request whose completion callback has not started.
    FastHashMap<GUID, AssetLoadHandle> m_TextureLoadHandles;
    // What a texture load callback reaches this service through: Shutdown and the destructor
    // clear it (DetachLoadCallbacks), so a callback past its withdrawal check finds no service
    // instead of a freed one. Its mutex is taken before m_PendingTexturesMutex, never inside it.
    struct LoadCallbackTarget;
    std::shared_ptr<LoadCallbackTarget> m_LoadCallbackTarget;
    void DetachLoadCallbacks();
    // The load callback's work, run while the callback holds the target's mutex. Any thread.
    void FinishTextureLoad(const GUID& texGuid, uint32_t capturedEpoch, bool replaces,
                           Result<SharedPtr<Asset>, AssetError> r);
    // Per-GUID load epoch. Evict and OnAssetChanged bump this on hot-reload; the upload drain
    // discards results whose captured epoch no longer matches.
    FastHashMap<GUID, uint32_t> m_TextureEpochByGuid;
    // Cancel flag of each upload job in flight (ScheduleTextureUploadJob) and each embedded load
    // (ScheduleEmbeddedLoad), set by Evict, CancelPendingLoads and Shutdown; the job checks it between
    // its stages. A job holds its own copy of the pointer, never an element of this map.
    UploadCancels m_UploadJobCancels;
    // Upload jobs and embedded loads still running: DrainUploadJobs waits on it so none outlives the service.
    JobSystem::JobCounter m_UploadJobCounter;
    bool m_UploadJobsEverSubmitted = false; // the pool is touched only once a job ran
    bool m_UploadJobsStopped = false;       // set by DrainUploadJobs; no new job starts
    // Embedded loads start at the next flush, after every material of a model has bound its images:
    // the image's key then holds all of its uses, and no cook runs for a key that a later slot replaces.
    // Render thread.
    std::vector<EmbeddedTextureLoad> m_DeferredEmbeddedLoads;

    // The cutoff-independent alpha fact behind AlphaIsUniformlyOpaque, one decode per texture per
    // load epoch. Stamped with the epoch it was probed at rather than invalidated by Evict, so a
    // hot-reload needs no second bookkeeping path: a stale stamp simply re-probes.
    struct AlphaOpacityEntry
    {
        uint32_t Epoch = 0;
        bool UniformlyOpaque = false;
    };
    FastHashMap<GUID, AlphaOpacityEntry> m_AlphaOpacityCache;
    // Its own mutex on purpose: a probe DECODES, and holding m_PendingTexturesMutex across that
    // would stall the render thread's upload drain behind an extraction worker's file read.
    std::mutex m_AlphaOpacityMutex;

    // Material<->texture reference tracking for hot-reload propagation:
    //   m_MaterialTextureRefs[matGuid][slotName] = texGuid
    //   m_TextureToMaterialBindings[texGuid] = [(matGuid, slotName), ...]
    // An embedded image that takes the slot leaves the edge: the document still names the file, so an
    // edit of the file (OnAssetChanged) or of its import settings (HotSwapTexture) gives it the slot again.
    // The reverse map finds every (material, slot) that uses a texture in O(refs). A hot swap
    // repoints each of them. Evict clears each to the bindless default and re-queues its bind, so
    // FlushPendingUploads rebinds once the new texture lands.
    // The inner map holds one entry per texture slot of one material. It must move without a
    // throw, or each growth of the outer map copies every inner map.
    static_assert(std::is_nothrow_move_constructible_v<FlatMap<StringId, GUID>>);
    FastHashMap<GUID, FlatMap<StringId, GUID>> m_MaterialTextureRefs;
    FastHashMap<GUID, std::vector<std::pair<GUID, StringId>>> m_TextureToMaterialBindings;
    // Material GUID -> the Mask cutoff of each opacity slot that names a file, kept at its bind as an EmbeddedSlot
    // keeps its own: a bind without the file's record cannot tag it, so the load after the file comes back does.
    FastHashMap<GUID, FlatMap<StringId, float>> m_MaskCutoffsByMaterial;
};

} // namespace Engine::Renderer
} // namespace GameEngine
