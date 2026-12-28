#include "Engine/Rendering/MaterialCompiler.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ShaderProgramAsset.h"
#include "Core/Engine.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialShaderPackageBuilder.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Engine/Rendering/RenderServices.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderGraph/SgPropertyBinding.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "FileSystem/SharedFileRead.h"
#include "Rendering/ShaderGraph/SgGraphFileIO.h"
#include "Rendering/ShaderGraph/SgTagParser.h"
#include "Serialization/JsonRead.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <functional>
#include <optional>
#include <nlohmann/json.hpp>
#include <sstream>

namespace GameEngine::Engine::Renderer
{
using namespace ::GameEngine::Rendering;
namespace
{
static std::filesystem::file_time_type TryGetMTime(const GameEngine::MaterialAsset& mat, bool& outOk)
{
    outOk = false;
    try
    {
        outOk = true;
        return mat.GetLastModified();
    }
    catch (...)
    {
        return {};
    }
}

static void ReconcileOneReference(const AssetRegistry& registry,
                                   std::string& guidStr, std::string& pathStr)
{
    AssetMetadata meta;
    if (!guidStr.empty() && pathStr.empty())
    {
        if (registry.TryGetAssetMetadata(GUID(guidStr), meta))
            pathStr = PathToNativeUtf8(meta.Path);
    }
    if (guidStr.empty() && !pathStr.empty())
    {
        const std::optional<std::filesystem::path> path = PathFromUtf8IfValid(pathStr);
        if (path && registry.TryGetAssetMetadata(*path, meta))
            guidStr = meta.Guid.ToString();
    }
}

static std::filesystem::file_time_type TryPathMTime(const std::filesystem::path& path, bool& outOk)
{
    outOk = false;
    std::error_code ec;
    auto t = std::filesystem::last_write_time(path, ec);
    if (!ec)
    {
        outOk = true;
        return t;
    }
    return {};
}

static bool PathsReferToSameFile(const std::filesystem::path& a, const std::filesystem::path& b)
{
    std::error_code ec;
    if (std::filesystem::equivalent(a, b, ec))
        return true;
    return a.lexically_normal() == b.lexically_normal();
}

static bool MaterialReferencesGraph(const MaterialDocument& doc,
                                    const std::filesystem::path& materialPath,
                                    const std::filesystem::path& graphPathAbs,
                                    const GUID& graphGuid)
{
    if (graphGuid.IsNull() && graphPathAbs.empty())
        return false;

    if (!doc.surfaceGraphGuid.empty() && !graphGuid.IsNull())
    {
        if (GUID(doc.surfaceGraphGuid) == graphGuid)
            return true;
    }

    auto resolveRelative = [&](const std::string& text) -> std::filesystem::path
    {
        std::filesystem::path p = PathFromUtf8IfValid(text).value_or(std::filesystem::path{});
        if (p.empty())
            return {};
        if (!p.is_absolute() && !materialPath.empty())
            p = (materialPath.parent_path() / p).lexically_normal();
        else
            p = p.lexically_normal();
        return p;
    };

    if (!doc.surfaceGraph.empty())
    {
        if (PathsReferToSameFile(resolveRelative(doc.surfaceGraph), graphPathAbs))
            return true;
    }

    if (!doc.surfaceShader.empty())
    {
        if (PathsReferToSameFile(resolveRelative(doc.surfaceShader), graphPathAbs))
            return true;
    }

    if (!doc.surfaceShaderGuid.empty() && !graphGuid.IsNull())
    {
        if (GUID(doc.surfaceShaderGuid) == graphGuid)
            return true;
    }

    return false;
}

// The text of `file` at `key`, and an empty one for a member that holds no text.
static std::string TextMember(const nlohmann::json& file, const char* key)
{
    const auto member = file.find(key);
    return member != file.end() && member->is_string() ? member->get<std::string>() : std::string();
}

// True when the text of a material that is no JSON has the name or the GUID of the graph. After a merge both versions
// of the reference are in the text.
static bool NamesGraph(std::string_view text, const std::filesystem::path& graphPathAbs, const GUID& graphGuid)
{
    return ContainsIgnoreCase(text, PathToUtf8(graphPathAbs.filename()))
           || (!graphGuid.IsNull() && ContainsIgnoreCase(text, graphGuid.ToString()));
}

// Calls `onMatch` for each material that references the graph. `onNoJson` (optional) gets the file and the parse error
// of each one that names the graph and is no JSON, for example with the marks of a merge.
static void ScanMaterialsReferencingGraph(
    AssetManager& assets, const std::filesystem::path& graphPathAbs, const GUID& graphGuid,
    const std::function<void(const GUID&)>& onMatch,
    const std::function<void(const std::filesystem::path&, const std::string&)>& onNoJson)
{
    const Vector<GUID> materials = assets.GetRegistry().GetAssetsByType(AssetType::Material);
    for (const GUID& materialGuid : materials)
    {
        AssetMetadata matMeta;
        if (!assets.GetRegistry().TryGetAssetMetadata(materialGuid, matMeta))
            continue;

        std::string matText;
        if (!ReadFileTextShared(matMeta.Path, matText))
            continue;

        nlohmann::json j;
        std::string parseError;
        if (!Serialization::ParseJson(matText, j, parseError))
        {
            if (onNoJson && NamesGraph(matText, graphPathAbs, graphGuid))
                onNoJson(matMeta.Path, parseError);
            continue;
        }
        if (!j.is_object())
            continue;

        MaterialDocument doc{};
        doc.surfaceGraphGuid = TextMember(j, "surfaceGraphGuid");
        doc.surfaceGraph = TextMember(j, "surfaceGraph");
        doc.surfaceShaderGuid = TextMember(j, "surfaceShaderGuid");
        doc.surfaceShader = TextMember(j, "surfaceShader");

        if (!doc.surfaceGraphGuid.empty() && doc.surfaceGraph.empty())
        {
            AssetMetadata graphMeta;
            if (assets.GetRegistry().TryGetAssetMetadata(GUID(doc.surfaceGraphGuid), graphMeta))
                doc.surfaceGraph = PathToNativeUtf8(graphMeta.Path);
        }

        if (!doc.surfaceShaderGuid.empty() && doc.surfaceShader.empty())
        {
            AssetMetadata shaderMeta;
            if (assets.GetRegistry().TryGetAssetMetadata(GUID(doc.surfaceShaderGuid), shaderMeta))
                doc.surfaceShader = PathToNativeUtf8(shaderMeta.Path);
        }

        if (!MaterialReferencesGraph(doc, matMeta.Path, graphPathAbs, graphGuid))
            continue;

        onMatch(materialGuid);
    }
}

// Logs that a shader graph save leaves the file of a material as it is. The material does not load,
// so its document is not what the file holds, and writing the document would delete what the load refused.
static void LogMaterialNotSynced(const std::filesystem::path& material, const std::string& reason)
{
    Logger::Log::Warning("Material: the shader graph's values are not written into '{}', because the file does not "
                         "load ({}). Fix the file, then save the graph again.",
                         PathToUtf8(material), reason);
}
} // namespace

MaterialCompiler::MaterialCompiler(AssetManager& assets)
    : m_Assets(assets)
    , m_State(std::make_shared<CacheState>())
{
}

MaterialCompiler::~MaterialCompiler() = default;

bool MaterialCompiler::RefreshStaleness_NoLock(Result& entry)
{
    if (entry.materialPath.empty())
        return false;

    bool stale = false;

    std::error_code ec;
    auto ftime = std::filesystem::last_write_time(entry.materialPath, ec);
    if (!ec)
    {
        if (!entry.hasSourceMtime)
        {
            entry.hasSourceMtime = true;
            entry.sourceMtime = ftime;
        }
        else if (entry.sourceMtime != ftime)
        {
            stale = true;
        }
    }

    if (!entry.surfaceGraphPath.empty())
    {
        bool graphOk = false;
        const auto graphTime = TryPathMTime(entry.surfaceGraphPath, graphOk);
        if (graphOk)
        {
            if (!entry.hasGraphSourceMtime)
            {
                entry.hasGraphSourceMtime = true;
                entry.graphSourceMtime = graphTime;
            }
            else if (entry.graphSourceMtime != graphTime)
            {
                stale = true;
            }
        }
    }

    if (stale)
        entry.stale = true;
    return stale;
}

MaterialAsset* MaterialCompiler::TryLoadMaterialAsset(const GUID& guid)
{
    if (guid.IsNull())
        return nullptr;

    SharedPtr<Asset> a = m_Assets.GetAsset(guid);
    if (!a)
    {
        a = m_Assets.LoadAssetAsync(guid).get();
    }

    if (!a)
        return nullptr;

    auto* mat = dynamic_cast<MaterialAsset*>(a.get());
    return mat;
}

void MaterialCompiler::ReconcileShaderReferences(MaterialDocument& doc) const
{
    const auto& registry = m_Assets.GetRegistry();
    ReconcileOneReference(registry, doc.surfaceShaderGuid, doc.surfaceShader);
    ReconcileOneReference(registry, doc.vertexModifierGuid, doc.vertexModifier);
    ReconcileOneReference(registry, doc.surfaceGraphGuid, doc.surfaceGraph);
}

std::shared_ptr<const MaterialCompiler::Result> MaterialCompiler::Get(const GUID& materialGuid)
{
    if (materialGuid.IsNull())
        return nullptr;

    std::lock_guard<std::mutex> lock(m_State->Mutex);
    auto it = m_State->Cache.find(materialGuid);
    if (it == m_State->Cache.end())
        return nullptr;

    (void)RefreshStaleness_NoLock(*it->second);
    return it->second;
}

MaterialCompiler::Result MaterialCompiler::BuildResultFromSnapshot(
    const MaterialDocument& doc,
    const std::filesystem::path& materialPath,
    const std::string& debugName,
    AssetManager& assets)
{
    Result e;
    e.hasResult = true;
    e.materialPath = materialPath;

    Rendering::MaterialBuildContext ctx;
    FillMaterialSourceRoots(assets, ctx);
    // A packaged runtime's cooked cache is probed first; a miss compiles into the workspace's.
    const ShaderCacheRoots& shaderCacheRoots = ShaderProgramAsset::GetShaderCacheRoots();
    ctx.ReadOnlyCacheRoots = shaderCacheRoots.ReadOnly;
    ctx.CacheRoot = shaderCacheRoots.Writable.empty()
        ? EngineCore::GetInstance().GetWorkspaceRoot() / ".Cache" / "Shaders"
        : shaderCacheRoots.Writable;

    MaterialShaderPackageBuilder builder(doc, materialPath, debugName, ctx);
    e.surfaceGraphPath = builder.GetGraphSourcePath();
    if (!builder.IsPrepared())
    {
        e.errors = builder.GetErrors();
        e.success = false;
        return e;
    }

    if (!e.surfaceGraphPath.empty())
    {
        bool graphOk = false;
        e.graphSourceMtime = TryPathMTime(e.surfaceGraphPath, graphOk);
        e.hasGraphSourceMtime = graphOk;
    }

    // SPIR-V: this compiler produces reflection meta and cache paths for the
    // editor; nothing reads the package's stage bytes, so no device's ingestion
    // form is in play.
    Rendering::MaterialBuildResult built = builder.Build(Rendering::ShaderSourceKind::SpirV);

    if (!built.success || !built.package)
    {
        e.success = false;
        e.errors.insert(e.errors.end(), built.errors.begin(), built.errors.end());
        return e;
    }

    e.success = true;
    e.shaderMeta = std::make_shared<Rendering::ShaderMeta>(built.package->meta);
    e.shaderPackage = std::shared_ptr<Rendering::ShaderPackage>(
        built.package.release(), Rendering::ShaderPackageDeleter{});
    return e;
}

std::shared_ptr<const MaterialCompiler::Result> MaterialCompiler::CompileNow(const GUID& materialGuid)
{
    if (materialGuid.IsNull())
        return nullptr;

    auto* mat = TryLoadMaterialAsset(materialGuid);
    if (!mat)
        return nullptr;

    // Snapshot input on the calling thread (cheap copy of the document).
    const auto materialPath = mat->GetPath();
    const auto debugName = mat->GetName();
    const auto parseErrors = mat->GetErrors();
    const bool isLoaded = mat->GetState() == AssetState::Loaded;
    bool mtimeOk = false;
    const auto mtime = TryGetMTime(*mat, mtimeOk);
    MaterialDocument doc = mat->GetDocument();
    ReconcileShaderReferences(doc);

    std::shared_ptr<Result> entry;
    if (isLoaded)
    {
        entry = std::make_shared<Result>(BuildResultFromSnapshot(doc, materialPath, debugName, m_Assets));
    }
    else
    {
        entry = std::make_shared<Result>();
        entry->hasResult = true;
        entry->materialPath = materialPath;
        entry->success = false;
        entry->errors.push_back("MaterialCompiler: material asset is not loaded (parse failed).");
    }

    // Preserve parse errors alongside compile errors.
    entry->errors.insert(entry->errors.begin(), parseErrors.begin(), parseErrors.end());
    if (mtimeOk)
    {
        entry->hasSourceMtime = true;
        entry->sourceMtime = mtime;
    }
    entry->stale = false;

    std::lock_guard<std::mutex> lock(m_State->Mutex);
    m_State->Cache[materialGuid] = entry;
    return entry;
}

void MaterialCompiler::RequestCompile(const GUID& materialGuid)
{
    if (materialGuid.IsNull())
        return;

    {
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        // Skip if already compiled (and not stale) or already in-flight.
        auto it = m_State->Cache.find(materialGuid);
        if (it != m_State->Cache.end() && it->second->hasResult && !it->second->stale
            && !RefreshStaleness_NoLock(*it->second))
        {
            return;
        }
        if (!m_State->InFlight.insert(materialGuid).second)
            return;
    }

    auto* mat = TryLoadMaterialAsset(materialGuid);
    if (!mat)
    {
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        m_State->InFlight.erase(materialGuid);
        return;
    }

    // Snapshot all inputs the build needs while we're still on the UI thread.
    // The worker must not touch the AssetManager state for this material once
    // dispatched — the user could modify the document via the inspector.
    auto materialPath = mat->GetPath();
    auto debugName = mat->GetName();
    auto parseErrors = mat->GetErrors();
    const bool isLoaded = mat->GetState() == AssetState::Loaded;
    bool mtimeOk = false;
    const auto mtime = TryGetMTime(*mat, mtimeOk);
    MaterialDocument doc = mat->GetDocument();
    ReconcileShaderReferences(doc);

    auto& engine = GameEngine::EngineCore::GetInstance();
    if (!engine.IsInitialized())
    {
        // No JobSystem available — fall back to synchronous build.
        auto entry = std::make_shared<Result>(
            isLoaded ? BuildResultFromSnapshot(doc, materialPath, debugName, m_Assets) : Result{});
        if (!isLoaded)
        {
            entry->hasResult = true;
            entry->success = false;
            entry->materialPath = materialPath;
            entry->errors.push_back("MaterialCompiler: material asset is not loaded (parse failed).");
        }
        entry->errors.insert(entry->errors.begin(), parseErrors.begin(), parseErrors.end());
        if (mtimeOk) { entry->hasSourceMtime = true; entry->sourceMtime = mtime; }
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        m_State->Cache[materialGuid] = std::move(entry);
        m_State->InFlight.erase(materialGuid);
        return;
    }

    // Capture a copy of the shared cache state (not `this`): the compiler can be
    // destroyed while this job is queued or running, and m_State keeps the cache and
    // its mutex alive for the job. The AssetManager is captured by raw pointer — a
    // long-lived engine system, the same exposure the previous code had via the
    // m_Assets reference. (At process teardown the AssetManager is destroyed just
    // before the JobSystem is joined, so a job still in flight in that narrow window
    // would dereference a freed AssetManager — a pre-existing shutdown risk, not
    // addressed here.)
    engine.GetJobSystem().Submit(
        [state = m_State,
         assets = &m_Assets,
         materialGuid,
         doc = std::move(doc),
         materialPath = std::move(materialPath),
         debugName = std::move(debugName),
         parseErrors = std::move(parseErrors),
         isLoaded,
         mtimeOk,
         mtime]() mutable
        {
            auto entry = std::make_shared<Result>();
            if (isLoaded)
            {
                *entry = BuildResultFromSnapshot(doc, materialPath, debugName, *assets);
            }
            else
            {
                entry->hasResult = true;
                entry->materialPath = materialPath;
                entry->success = false;
                entry->errors.push_back("MaterialCompiler: material asset is not loaded (parse failed).");
            }
            entry->errors.insert(entry->errors.begin(), parseErrors.begin(), parseErrors.end());
            if (mtimeOk) { entry->hasSourceMtime = true; entry->sourceMtime = mtime; }
            entry->stale = false;

            std::lock_guard<std::mutex> lock(state->Mutex);
            state->Cache[materialGuid] = std::move(entry);
            state->InFlight.erase(materialGuid);
        });
}

void MaterialCompiler::Clear(const GUID& materialGuid)
{
    if (materialGuid.IsNull())
        return;
    std::lock_guard<std::mutex> lock(m_State->Mutex);
    m_State->Cache.erase(materialGuid);
}

void MaterialCompiler::Reset()
{
    std::lock_guard<std::mutex> lock(m_State->Mutex);
    m_State->Cache.clear();
    // Don't clear `m_State->InFlight` — those workers still hold references and
    // will write back to a fresh cache entry; their results are harmless
    // even if stale (they target a guid that no longer matches anything
    // useful), and clearing here would race with the worker's later
    // `state->InFlight.erase`.
}

void MaterialCompiler::NotifySurfaceGraphChanged(const std::filesystem::path& graphPath)
{
    if (graphPath.empty())
        return;

    std::error_code ec;
    const std::filesystem::path graphAbs = std::filesystem::absolute(graphPath, ec);
    if (ec)
        return;

    GUID graphGuid = GUID::Null();
    AssetMetadata graphMeta;
    if (m_Assets.GetRegistry().TryGetAssetMetadata(graphAbs, graphMeta))
        graphGuid = graphMeta.Guid;

    ScanMaterialsReferencingGraph(
        m_Assets, graphAbs, graphGuid, [this](const GUID& materialGuid)
        {
            {
                std::lock_guard<std::mutex> lock(m_State->Mutex);
                auto it = m_State->Cache.find(materialGuid);
                if (it != m_State->Cache.end() && it->second)
                    it->second->stale = true;
            }
            RequestCompile(materialGuid);
        },
        nullptr);
}

std::vector<GUID> MaterialCompiler::SyncMaterialDocumentsFromShaderGraph(
    const std::filesystem::path& graphPath, MaterialFileWriter writeEdit,
    const std::vector<ShaderGraph::SgGraphProperty>* propertiesOverride)
{
    std::vector<GUID> updated;
    if (graphPath.empty())
        return updated;

    std::error_code ec;
    const std::filesystem::path graphAbs = std::filesystem::absolute(graphPath, ec);
    if (ec)
        return updated;

    GUID graphGuid = GUID::Null();
    AssetMetadata graphMeta;
    if (m_Assets.GetRegistry().TryGetAssetMetadata(graphAbs, graphMeta))
        graphGuid = graphMeta.Guid;

    ScanMaterialsReferencingGraph(m_Assets, graphAbs, graphGuid,
                                  [&](const GUID& materialGuid)
                                  {
                                      MaterialAsset* matAsset = TryLoadMaterialAsset(materialGuid);
                                      if (!matAsset)
                                          return;
                                      if (matAsset->GetState() != AssetState::Loaded)
                                      {
                                          const std::vector<std::string>& errors = matAsset->GetErrors();
                                          LogMaterialNotSynced(matAsset->GetPath(),
                                                               errors.empty() ? "no reason given" : errors.front());
                                          return;
                                      }

                                      MaterialDocument doc = matAsset->GetDocument();
                                      if (propertiesOverride)
                                          ShaderGraph::ApplyShaderGraphPropertiesToMaterialDocument(
                                              *propertiesOverride, doc);
                                      else
                                          MergeShaderGraphTagsIntoDocument(graphAbs, doc);

                                      // The graph changed no value of this material: its file stays as it is.
                                      const bool isUnchanged = SerializeMaterialDocument(doc) ==
                                                               SerializeMaterialDocument(matAsset->GetDocument());
                                      if (isUnchanged ||
                                          (writeEdit(*matAsset, doc) &&
                                           m_Assets.ReloadAssetNow(materialGuid) == ReloadOutcome::Reloaded))
                                          updated.push_back(materialGuid);
                                  },
                                  LogMaterialNotSynced);
    return updated;
}

void MaterialCompiler::PushPublicShaderGraphPropertiesToRuntime(
    const std::filesystem::path& graphPath,
    const std::vector<ShaderGraph::SgGraphProperty>& properties,
    RenderServices& renderServices)
{
    if (graphPath.empty() || properties.empty())
        return;

    std::error_code ec;
    const std::filesystem::path graphAbs = std::filesystem::absolute(graphPath, ec);
    if (ec)
        return;

    GUID graphGuid = GUID::Null();
    AssetMetadata graphMeta;
    if (m_Assets.GetRegistry().TryGetAssetMetadata(graphAbs, graphMeta))
        graphGuid = graphMeta.Guid;

    MaterialDocument scratch;
    ShaderGraph::ApplyShaderGraphPropertiesToMaterialDocument(properties, scratch);

    ScanMaterialsReferencingGraph(m_Assets, graphAbs, graphGuid,
                                  [&](const GUID& materialGuid)
                                  {
                                      Material* rtMat = renderServices.Materials().Registry().Find(materialGuid);
                                      if (!rtMat)
                                          return;

                                      for (const ShaderGraph::SgGraphProperty& prop : properties)
                                      {
                                          if (!prop.IsPublic)
                                              continue;
                                          const auto binding =
                                              ShaderGraph::ResolvePublicPropertyBinding(prop.Name, prop.Type);
                                          if (!binding)
                                              continue;

                                          for (const std::string& key : binding->MaterialPropertyKeys)
                                          {
                                              auto it = scratch.properties.find(key);
                                              if (it == scratch.properties.end())
                                                  continue;
                                              const StringId sid = HashStringId(key);
                                              if (const float* fval = std::get_if<float>(&it->second))
                                                  rtMat->SetFloat(sid, *fval);
                                              else if (const std::vector<float>* vval =
                                                           std::get_if<std::vector<float>>(&it->second))
                                              {
                                                  if (!vval->empty())
                                                      rtMat->SetVector(sid, vval->data(),
                                                                       static_cast<uint32_t>(vval->size()));
                                              }
                                          }
                                      }
                                  },
                                  nullptr);
    // The SetFloat/SetVector writes above bump the global content epoch;
    // PackMaterialSSBO repacks the shared MaterialParams SSBO next frame.
}

void MaterialCompiler::PushMaterialDocumentPropertiesToRuntime(const GUID& materialGuid,
                                                               const MaterialDocument& doc,
                                                               RenderServices& renderServices)
{
    if (materialGuid.IsNull())
        return;

    Material* rtMat = renderServices.Materials().Registry().Find(materialGuid);
    if (!rtMat)
        return;

    for (const auto& [key, value] : doc.properties)
    {
        const StringId sid = HashStringId(key);
        if (const float* fval = std::get_if<float>(&value))
            rtMat->SetFloat(sid, *fval);
        else if (const std::vector<float>* vval = std::get_if<std::vector<float>>(&value))
        {
            if (!vval->empty())
                rtMat->SetVector(sid, vval->data(), static_cast<uint32_t>(vval->size()));
        }
    }
    // The SetFloat/SetVector writes above bump the global content epoch;
    // PackMaterialSSBO repacks the shared MaterialParams SSBO next frame.
}

} // namespace GameEngine::Engine::Renderer
