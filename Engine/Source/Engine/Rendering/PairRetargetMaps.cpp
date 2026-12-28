#include "Engine/Rendering/PairRetargetMaps.h"

#include "Animation/RetargetMap.h"
#include "Assets/AssetManager.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

namespace GameEngine { namespace Engine::Renderer {

namespace {

// The fault that each map has now, by the text of its log line and the load that has it. Every table of the process uses it,
// so one fault of a load logs one line.
class LoggedFaults
{
public:
    static LoggedFaults& Get()
    {
        static LoggedFaults s_Faults;
        return s_Faults;
    }
    // False when the last fault of `map` is the same one. `load` is RetargetMap::BuildStamp, or 0 for a fault that a new load
    // does not name again.
    bool Add(const GUID& map, std::string text, uint64 load = 0u)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        Fault& last = m_Last[map];
        Fault now{std::move(text), load};
        if (last == now)
            return false;
        last = std::move(now);
        return true;
    }
    // For a map that has no fault any more, so the same fault later is a new one.
    void Remove(const GUID& map)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Last.erase(map);
    }

private:
    struct Fault
    {
        std::string Text;
        uint64 Load = 0u;
        bool operator==(const Fault&) const = default;
    };
    std::mutex m_Mutex;
    FastHashMap<GUID, Fault> m_Last;
};

// The name of `model` for a message: its path, or its GUID when the registry has no record of it.
std::string ModelText(const AssetRegistry& registry, const GUID& model)
{
    AssetMetadata record;
    return registry.TryGetAssetMetadata(model, record) ? record.Path.Shown() : model.ToString();
}

} // namespace

uint64 PairRetargetMaps::PairHash::operator()(const Pair& pair) const
{
    const std::hash<GUID> hash;
    return Hashing::HashCombine(hash(pair.Source), hash(pair.Target));
}

bool PairRetargetMaps::IsLoading() const
{
    return std::ranges::any_of(m_Loads, [](const FileLoad& load)
                               { return load.Loaded.wait_for(std::chrono::seconds(0)) != std::future_status::ready; });
}

void PairRetargetMaps::Clear()
{
    m_Choices.clear();
    m_Loads.clear();
    m_AreFilesRead = false;
}

uint64 PairRetargetMaps::ForgetChangedFiles(const AssetManager& assets)
{
    // A startup scan registers the files that were added while the project was closed, and sends no event.
    const auto hasEnded = [&](const std::string& source) { return !assets.GetRegistry().IsStartupScanRunning(source); };
    if (!m_AreFilesListed ||
        (!m_HasChanged->load(std::memory_order_acquire) && m_ListedSourceVersion == assets.GetSourceSetVersion() &&
         std::ranges::none_of(m_ScansAtListing, hasEnded)))
        return m_ChangeCount;
    Clear();
    m_AreFilesListed = false;
    return ++m_ChangeCount;
}

void PairRetargetMaps::ListFiles(AssetManager& assets)
{
    if (!m_MapWatcher.IsActive())
    {
        m_MapWatcher = AssetReloadInvalidator(
            assets.GetEventDispatcher(), AssetType::RetargetMap,
            [changed = m_HasChanged](const GUID&) { changed->store(true, std::memory_order_release); },
            AssetReloadInvalidator::EventSet::ContentEvents);
        m_RenameWatcher = assets.AssetsRenamed.Subscribe(
            [changed = m_HasChanged](std::span<const AssetRename>) { changed->store(true, std::memory_order_release); });
    }
    // Each sign of a change is taken before the listing, so a change during the listing lists again.
    m_HasChanged->store(false, std::memory_order_release);
    m_ListedSourceVersion = assets.GetSourceSetVersion();
    m_ScansAtListing.clear();
    for (const AssetSourceDesc& source : assets.GetRegisteredSources())
        if (assets.GetRegistry().IsStartupScanRunning(source.Alias))
            m_ScansAtListing.push_back(source.Alias);
    m_Files = AuthoredRetargetMaps::ListFiles(assets.GetRegistry());
    m_AreFilesListed = true;
}

bool PairRetargetMaps::ReadFiles(AssetManager& assets)
{
    if (m_AreFilesRead)
        return true;
    if (m_Loads.empty())
    {
        if (!m_AreFilesListed)
            ListFiles(assets);
        for (const AuthoredRetargetMaps::MapFile& file : m_Files)
            m_Loads.push_back(
                {file, *assets.LoadAsset(file.Guid, AssetLoadResultCallback{}, AssetLoadPriority::High).Future});
    }
    // A load ends loaded or failed: the asset manager resolves every load that it starts.
    if (IsLoading())
        return false;

    std::vector<AuthoredRetargetMaps::Map> maps;
    for (const FileLoad& load : m_Loads)
    {
        const SharedPtr<Asset> loaded = load.Loaded.get();
        const auto* map = dynamic_cast<const Animation::RetargetMap*>(loaded.get());
        const bool hasContent = map && map->GetState() == AssetState::Loaded;
        if (hasContent && !map->IsBroken())
        {
            maps.push_back({load.File.Guid, load.File.File, map->SourceModelRef(), map->TargetModelRef()});
            continue;
        }
        const std::string fault =
            std::format("[Retarget] retarget map '{}' {}, or delete the file", PathToUtf8(load.File.File),
                        hasContent ? "does not name its two models, so no character uses it: set its Source model and "
                                     "Target model in the Inspector"
                                   : "does not load, so no character uses it: correct the file (its load error gives "
                                     "the reason)");
        // A load that fails gives an error of its own each time.
        if (LoggedFaults::Get().Add(load.File.Guid, fault, hasContent ? map->BuildStamp() : 0u))
            Logger::Log::Error("{}", fault);
    }
    m_Authored = AuthoredRetargetMaps(assets.GetRegistry(), std::move(maps));
    for (const AuthoredRetargetMaps::Map& map : m_Authored.Maps())
        LoggedFaults::Get().Remove(map.Guid);
    for (const AuthoredRetargetMaps::SamePair& same : m_Authored.SamePairs())
    {
        const std::string used = PathToUtf8(same.Used.File);
        const std::string unused = PathToUtf8(same.Unused.File);
        const std::string fault = std::format(
            "[Retarget] the retarget maps '{0}' and '{1}' name the same models '{2}' -> '{3}'. A character with no map of "
            "its own uses '{0}'. Keep '{1}' only for a HumanoidRetargeterComponent that names it. Else delete it, or set "
            "its Source model and Target model in the Inspector",
            used, unused, ModelText(assets.GetRegistry(), same.Used.Source),
            ModelText(assets.GetRegistry(), same.Used.Target));
        if (LoggedFaults::Get().Add(same.Unused.Guid, fault))
            Logger::Log::Warning("{}", fault);
    }
    m_Loads.clear();
    m_AreFilesRead = true;
    return true;
}

void PairRetargetMaps::WarnOfFileWithThePairsName(const AssetRegistry& registry, const Models& models) const
{
    if (models.SourcePath.empty() || models.TargetPath.empty())
        return;
    std::filesystem::path name = models.SourcePath.stem();
    name += "_to_";
    name += models.TargetPath.stem();
    name += ".retargetmap.json";
    const GUID named = registry.FindRegisteredGuid(models.TargetPath.parent_path() / name);
    const auto map = std::ranges::find(m_Authored.Maps(), named, &AuthoredRetargetMaps::Map::Guid);
    if (named.IsNull() || map == m_Authored.Maps().end())
        return;
    const std::string fault = std::format(
        "[Retarget] retarget map '{}' has the file name of '{}' -> '{}' and names the models '{}' -> '{}', so the first "
        "pair uses a map that the engine builds. If the file is for that pair, set its Source model and Target model in "
        "the Inspector",
        PathToUtf8(map->File), PathToUtf8(models.SourcePath), PathToUtf8(models.TargetPath),
        ModelText(registry, map->Source), ModelText(registry, map->Target));
    if (LoggedFaults::Get().Add(BuiltMapGuid(models.Source, models.Target), fault))
        Logger::Log::Warning("{}", fault);
}

GUID PairRetargetMaps::BuiltMapGuid(const GUID& source, const GUID& target)
{
    return GUID::Derive(target, "retarget-map:" + source.ToString());
}

PairRetargetMaps::Found PairRetargetMaps::FindOrBuild(AssetManager& assets, const Models& models,
                                                      const Animation::HumanoidRig& sourceRig,
                                                      const Animation::HumanoidRig& targetRig)
{
    const Pair pair{models.Source, models.Target};
    auto chosen = m_Choices.find(pair);
    if (chosen == m_Choices.end())
    {
        if (!ReadFiles(assets))
            return {};
        Found found{BuiltMapGuid(models.Source, models.Target), {}};
        // A model that was renamed in this session keeps its old GUID in the record.
        const AssetRegistry& registry = assets.GetRegistry();
        if (const AuthoredRetargetMaps::Map* authored =
                m_Authored.Find(registry.ResolveGuid(models.Source), registry.ResolveGuid(models.Target)))
        {
            LoggedFaults::Get().Remove(found.Map); // the warning about a file with the pair's name
            found = {authored->Guid, authored->File};
        }
        else
        {
            WarnOfFileWithThePairsName(registry, models);
        }
        chosen = m_Choices.emplace(pair, std::move(found)).first;
    }
    const Found& found = chosen->second;
    if (!found.File.empty())
        return found;

    auto existing = std::dynamic_pointer_cast<Animation::RetargetMap>(assets.GetAsset(found.Map));
    if (!existing || existing->GetState() != AssetState::Loaded)
    {
        assets.RegisterLoadedAsset(found.Map, Animation::RetargetMap::BuildDefault(found.Map, sourceRig, models.Source,
                                                                                   targetRig, models.Target));
        Logger::Log::Info("[Retarget] built the retarget map of '{}' -> '{}' in memory", PathToUtf8(models.SourcePath),
                          PathToUtf8(models.TargetPath));
    }
    return found;
}

}} // namespace GameEngine::Engine::Renderer
