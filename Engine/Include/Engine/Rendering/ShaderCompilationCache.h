#pragma once

// ShaderCompilationCache: global shader compilation cache. Materials with the
// same shader sources and variant key share compiled SPIR-V. Keyed on
// (ShaderVariantKey + surface/vertex paths).
//
// Owned by RenderServices.

#include "Engine/Rendering/MaterialCompileSpec.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
using ::GameEngine::Rendering::DescriptorSetLayoutDesc;
using ::GameEngine::Rendering::MaterialBuildContext;
using ::GameEngine::Rendering::MaterialKeyword;
using ::GameEngine::Rendering::ShaderMeta;
using ::GameEngine::Rendering::ShaderVariantKey;
using ::GameEngine::Rendering::VertexAttributeFlags;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine
{
namespace Engine::Renderer
{
class ShaderCompileErrorLog;

struct SharedShaderVariant
{
    std::vector<uint8_t> vertexBytes;
    std::vector<uint8_t> fragmentBytes;
    std::shared_ptr<Rendering::ShaderMeta> meta;
    std::vector<Rendering::DescriptorSetLayoutDesc> setLayouts;
};

// Identity of the SHADER SOURCE a compile reads: the authored surface and
// vertex-modifier references, plus the material directory when the build reads
// it (ShaderComposer::ShaderLocalDirectory). Resolution probes the material's own
// directory first, so the same authored string beside two materials can name two
// files; that is the only way a material's location changes what it composes.
// Every material whose references resolve through the shader roots instead has an
// empty MaterialDirectory and shares one identity, and with it one compiled
// variant per keyword set, wherever its .material file lives.
//
// One type, two uses: it is half of ShaderCacheKey, and it is the key of the
// recorded include closures. That sharing is the point — the invalidation sweep
// and the affected-material scan must agree on what "the same shader source"
// means, and one type makes disagreement impossible rather than merely unlikely.
// Build it with MakeShaderSourceKey, never field by field.
struct ShaderSourceKey
{
    std::string SurfaceShaderPath;
    std::string VertexModifierPath;
    // Lexically normal; empty for every material whose references resolve
    // through the shader roots, and for materials with no backing asset. Those
    // resolve through context.ProjectRoots first, so the file behind an empty
    // directory moves when the project does: as a closure row that costs a
    // redundant recompile, as a cache entry it is why Clear() runs on a project
    // switch.
    std::filesystem::path MaterialDirectory;

    bool operator==(const ShaderSourceKey& other) const
    {
        return SurfaceShaderPath == other.SurfaceShaderPath
            && VertexModifierPath == other.VertexModifierPath
            && MaterialDirectory == other.MaterialDirectory;
    }
};

// The source identity of a material with these authored references and this
// .material file (empty when it has none). Probes the material's directory, so
// a reference that starts or stops resolving there changes the identity.
ShaderSourceKey MakeShaderSourceKey(const std::string& surfaceShaderPath,
                                    const std::string& vertexModifierPath,
                                    const std::filesystem::path& materialAssetPath);

// This key is the IN-MEMORY identity only, and is literally a variant key plus a
// source identity. The on-disk shaderpkg key (v6, ShaderCompileService) hashes
// the true compile inputs — composed source, inlined adapters, and the CONTENT
// of the whole #include closure — so donor-seeding `.Cache/Shaders` between
// builds is safe and the historical hand-wipe discipline ("adapter cache-key
// gap") is retired. What content edits must still invalidate is THIS cache:
// entries here are keyed by paths, not bytes, so InvalidateEntriesForShaderFile
// matches the edited file against each entry's surface/vertex references AND
// against the recorded include closure of its source identity (see
// m_SurfaceClosures).
struct ShaderCacheKey
{
    Rendering::ShaderVariantKey VariantKey;
    ShaderSourceKey Source;

    bool operator==(const ShaderCacheKey& other) const
    {
        return VariantKey == other.VariantKey && Source == other.Source;
    }
};

// The document a cache-driven compile builds from a material's compile spec: its surface, lighting
// model, vertex modifier, keywords, the alpha test and the relief march's height binding.
MaterialDocument CompileSpecDocument(const MaterialCompileSpec& spec);

// The material path a cache-driven compile builds at: the material's own asset path, or for a material
// with none a stand-in under the build context's cache root named by the key.
std::filesystem::path CompileBuildMaterialPath(const Rendering::MaterialBuildContext& buildContext,
                                               const ShaderCacheKey& key,
                                               const std::filesystem::path& materialAssetPath);

// What one shader-file edit reaches: the source identities that depend on the
// edited file, and how many compiled entries the sweep dropped.
//
// The identities are derived from the recorded closure ROWS, never from the
// entries that died. That distinction is the contract. Rows outlive entries on
// purpose, so a material whose entry an earlier save of the same file already
// dropped — and whose recompile is still waiting its turn in the per-frame
// budget — is still named here. Deriving the list from the dropped entries
// would silently drop that material from the queue and leave it drawing its
// pre-edit pipeline until something else disturbed it.
struct ShaderFileDependents
{
    std::vector<ShaderSourceKey> Identities;
    size_t DroppedEntries = 0;
};

} // namespace Engine::Renderer
} // namespace GameEngine

template <>
struct std::hash<GameEngine::Engine::Renderer::ShaderSourceKey>
{
    size_t operator()(const GameEngine::Engine::Renderer::ShaderSourceKey& k) const noexcept
    {
        size_t h = std::hash<std::string>{}(k.SurfaceShaderPath);
        h ^= std::hash<std::string>{}(k.VertexModifierPath) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= std::hash<std::filesystem::path>{}(k.MaterialDirectory) + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};

template <>
struct std::hash<GameEngine::Engine::Renderer::ShaderCacheKey>
{
    size_t operator()(const GameEngine::Engine::Renderer::ShaderCacheKey& k) const noexcept
    {
        size_t h = static_cast<size_t>(k.VariantKey.Hash());
        h ^= std::hash<GameEngine::Engine::Renderer::ShaderSourceKey>{}(k.Source) + 0x9e3779b9
             + (h << 6) + (h >> 2);
        return h;
    }
};

namespace GameEngine
{
namespace Engine::Renderer
{

class ShaderCompilationCache
{
  public:
    // --- Global dedup cache ---

    // Look up or compile a shader variant. Returns nullptr on compilation failure.
    // On cache hit, returns the shared variant immediately (no compilation).
    // On miss, compiles via BuildMaterialToShaderPackage and caches the result.
    // `kind` is the shader form the consuming device ingests
    // (IDevice::PreferredShaderSource); it decides what the variant's stage
    // bytes carry, so a cached variant is only valid for that device.
    // `debugName` and `materialAssetPath` name the material asking: they attribute
    // a compile failure to it and anchor the build's diagnostics, and are never
    // part of the identity, so every material sharing the key receives the
    // compile whichever of them ran it.
    std::shared_ptr<SharedShaderVariant> GetOrCompile(
        const ShaderCacheKey& key,
        const MaterialCompileSpec& spec,
        const Rendering::MaterialBuildContext& buildContext,
        const std::string& debugName,
        const std::filesystem::path& materialAssetPath,
        Rendering::ShaderSourceKind kind);

    // Drop a global dedup entry so the next GetOrCompile re-reads surface sources
    // from disk. Needed when shader file content changes but paths stay the same.
    void InvalidateGlobalEntry(const ShaderCacheKey& key);

    // Drop every global entry that DEPENDS on the given shader file, and name
    // every source identity that does — one pass, one lock acquisition.
    //
    // Matching is by filename, case-insensitive: authored references are
    // relative strings while edit notifications carry absolute paths, so the
    // filename is the only stable common key. An entry matches on its own
    // surface / vertex-modifier reference OR on the recorded include closure of
    // its source identity, so an edit to an adapter, an engine include, or a
    // transitively included helper invalidates every rider and not just direct
    // references.
    //
    // The returned identities are what drives MaterialSystem's affected-material
    // scan, and this is the ONLY closure matcher in the engine. A second one on
    // the caller's side would be free to answer differently as rows and entries
    // drift apart; there is nothing to keep two in agreement but discipline.
    //
    // Callers must build their probe identities from the SAME strings the
    // ShaderCacheKey carried when the pair was built. Both sides derive from one
    // reconciled MaterialDocument today (RegisterMaterialFromDocument reconciles,
    // then hands `resolved` to both the registry — which stores the compile spec
    // — and CompileMaterialPipeline, which builds the key), so the spec and the
    // key agree. Probing with an unreconciled spelling would silently match
    // nothing and the include-edit trigger would go dead, with nothing failing
    // loudly.
    ShaderFileDependents InvalidateEntriesForShaderFile(const std::string& fileName);

    // Test seam for the resurrection race: invoked on the compiling thread after
    // the single-flight election (so the publish's epoch snapshot is already
    // taken) and before the shaderc work, with no lock held. A test uses it to
    // run a real invalidation strictly inside the publish window — the one
    // interleaving no external thread can hit deterministically. Null in
    // production; set before any compile, cleared after.
    void SetCompileEnteredHookForTesting(std::function<void()> hook)
    {
        std::lock_guard lock(m_Mutex);
        m_CompileEnteredHook = std::move(hook);
    }

    // --- Diagnostics ---

    // Every compile outcome is reported here (failure upserts, success clears)
    // so the editor can surface broken shaders without an inspector selection.
    // Owned by MaterialSystem; set once at Initialize. Null = no reporting.
    void SetErrorLog(ShaderCompileErrorLog* log) { m_ErrorLog = log; }

    size_t GetEntryCount() const
    {
        std::lock_guard lock(m_Mutex);
        return m_Cache.size();
    }

    // The invalidation epoch. Each invalidation and each Clear increment it. A result
    // compiled under an earlier epoch can contain SPIR-V from before an edit.
    uint64_t InvalidationEpoch() const
    {
        std::lock_guard lock(m_Mutex);
        return m_InvalidationEpoch;
    }

    // Drop the compiled entries and the in-flight election (shutdown, project
    // switch). Entries are keyed by path, so a retained entry can serve the old
    // project's SPIR-V. The closure rows stay (see m_SurfaceClosures).
    void Clear();

  private:
    friend class PipelineVariantCache;

    // Look up a completed shader and its epoch together. A scene warm on the serial thread
    // must neither start a compile nor wait for one already in flight.
    std::shared_ptr<const SharedShaderVariant> FindCompiled(const ShaderCacheKey& key, uint64_t& epoch) const
    {
        std::lock_guard lock(m_Mutex);
        epoch = m_InvalidationEpoch;
        const auto entry = m_Cache.find(key);
        return entry == m_Cache.end() ? nullptr : entry->second;
    }

    // Global dedup cache: ShaderCacheKey -> compiled variant.
    std::unordered_map<ShaderCacheKey, std::shared_ptr<SharedShaderVariant>> m_Cache;

    // Single-flight: per-key in-flight compile future so same-key racers WAIT for
    // the first compiler instead of re-compiling (A2.4-P0-R: the depth prepass, 4
    // cascades and color pass can cold-compile the same material concurrently on
    // workers — that both wasted N× the shaderc work AND collided on the material
    // build service's shared intermediate file, poisoning the cache on a torn read).
    //
    // The invalidation epoch does NOT cancel an election: InvalidateEntries-
    // ForShaderFile bumps the epoch and leaves m_InFlight alone, so a same-key
    // request arriving after an edit still waits on the pre-edit compile and
    // receives its pre-edit bytes. It is not cached (publish's epoch guard skips
    // the insert), so the waiter's NEXT lookup misses and recompiles. Gating the
    // publish-side erase on the epoch would leak the entry instead and pin every
    // later request to that stale future forever.
    using CompileFuture = std::shared_future<std::shared_ptr<SharedShaderVariant>>;
    std::unordered_map<ShaderCacheKey, CompileFuture> m_InFlight;

    // Recorded include closures, one row per ShaderSourceKey. Values are
    // LOWERCASED FILENAMES of every file any build of that identity read:
    // adapters, the surface itself, the vertex modifier, and all transitive
    // includes.
    //
    // The row key carries the material directory whenever the build reads it, so
    // two materials that each resolve a same-named surface beside themselves get
    // separate rows and an edit to one's helper cannot drag the other into a
    // recompile. Materials that share an identity share its row. Every keyword
    // variant of one identity shares it too; they are builds of the same source,
    // and the row is the union of what any of them read.
    //
    // Rows are a UNION and are never narrowed by a build. An include removed
    // from a surface therefore keeps triggering until the session ends, costing
    // a redundant recompile the content-keyed disk cache absorbs; the opposite
    // error — a row that forgot a file — is a missed invalidation, i.e. the
    // stale serve this whole mechanism exists to prevent.
    //
    // Rows also persist across invalidation sweeps on purpose. The
    // affected-material scan runs off the identities
    // InvalidateEntriesForShaderFile returns, and those must keep naming a
    // material while its entries are dropped and its recompile is still
    // carried across budgeted frames.
    //
    // They persist across Clear() for the same reason, one scope wider. A project
    // switch does not tear down the material registry, so every material
    // registered before it survives holding a live pipeline, and re-registration
    // recompiles only when pipeline-affecting state changed — which for a
    // primitive or the default material it has not. Without its row such a
    // material is reachable only by the direct filename check, which by
    // construction cannot fire for an adapter, an engine include or a transitive
    // helper: its include-edit trigger is dead for the rest of the session. The
    // retention is safe in both directions — a row keyed on the old project's
    // material directory matches nothing the new project can probe with, and a
    // row keyed on an EMPTY directory is shared with the new project's own
    // root-resolved identities, whose references CAN resolve to different files
    // (ProjectRoots precede AdapterShaderDir), so it over-matches at worst and
    // costs a redundant recompile.
    std::unordered_map<ShaderSourceKey, std::unordered_set<std::string>> m_SurfaceClosures;

    // The materials each failed key's compiles were reported against, each name
    // once. A failure is reported by whichever material ran the compile, and
    // after an edit another material sharing the key may fail it again; the
    // material that later recompiles the key successfully may be yet another
    // one, so the success clears every reported row through this map rather
    // than through its own name. Erased on success; cleared by Clear().
    std::unordered_map<ShaderCacheKey, std::vector<std::string>> m_FailureReportedAs;

    // Reduce a build's dependency record to lowercased filenames. Runs OUTSIDE
    // m_Mutex: path parsing and case folding are the expensive half, and the
    // mutex covers only the cache check and insert.
    static std::vector<std::string> ToLowercaseFilenames(const std::vector<std::filesystem::path>& paths);

    // Union already-reduced filenames into the closure row for `key`'s source
    // identity. Caller must hold m_Mutex.
    void RecordSurfaceClosureLocked(const ShaderCacheKey& key,
                                    std::vector<std::string>&& closureFilenames);

    // Guards the cache, the in-flight map, the closure rows, the epoch and the
    // test hook. The slow shaderc work runs OUTSIDE the lock — the mutex only
    // covers the cache check + insert.
    mutable std::mutex m_Mutex;

    // Bumped by every invalidation and by Clear, never reset. publish() skips the
    // insert when the epoch moved after its compile started, so an in-flight
    // compile cannot republish pre-edit SPIR-V. One counter serves all keys.
    uint64_t m_InvalidationEpoch = 0;

    // See SetCompileEnteredHookForTesting.
    std::function<void()> m_CompileEnteredHook;

    // Not guarded by m_Mutex: the log is internally synchronized and set once
    // before any compile runs.
    ShaderCompileErrorLog* m_ErrorLog = nullptr;
};

} // namespace Engine::Renderer
} // namespace GameEngine
