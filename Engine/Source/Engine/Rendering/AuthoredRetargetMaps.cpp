#include "Engine/Rendering/AuthoredRetargetMaps.h"

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/Content/ContentSources.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Engine::Renderer
{
namespace
{

// The place of a map file in the choice between two maps of one pair. It has no part that differs between computers.
struct ChoiceOrder
{
    bool InPackage = false;
    std::string Source;
    std::string Path;

    auto operator<=>(const ChoiceOrder&) const = default;
};

ChoiceOrder OrderOf(const AssetRegistry& registry, const std::filesystem::path& file)
{
    ChoiceOrder order;
    if (!registry.TryFindSourceOf(file, order.Source, order.Path))
        order.Path = AssetPaths::CanonicalizeStorePath(PathToUtf8(file));
    order.InPackage = order.Source != kAssetSourceAliasProject;
    order.Path = AssetPaths::FoldStorePathKey(order.Path);
    // Without the extension, a copy "Walk 1" comes after "Walk".
    constexpr std::string_view kExtension = ".retargetmap.json";
    if (order.Path.ends_with(kExtension))
        order.Path.resize(order.Path.size() - kExtension.size());
    return order;
}

} // namespace

uint64 AuthoredRetargetMaps::PairHash::operator()(const Pair& pair) const
{
    const std::hash<GUID> hash;
    return Hashing::HashCombine(hash(pair.Source), hash(pair.Target));
}

std::vector<AuthoredRetargetMaps::MapFile> AuthoredRetargetMaps::ListFiles(const AssetRegistry& registry)
{
    std::vector<MapFile> files;
    for (const GUID& guid : registry.GetAssetsByType(AssetType::RetargetMap))
    {
        AssetMetadata record;
        if (!registry.TryGetAssetMetadata(guid, record) || record.Path.empty())
            continue;
        std::filesystem::path file =
            record.Path.OnDisk().is_absolute() ? record.Path.OnDisk()
                                               : (registry.GetAssetRoot() / record.Path).lexically_normal();
        // A shipped game has the map only in its packed content. A record whose file is gone is no map.
        if (FileSystem::ContentOrDiskHasFile(file))
            files.push_back({guid, std::move(file)});
    }
    return files;
}

AuthoredRetargetMaps::AuthoredRetargetMaps(const AssetRegistry& registry, std::vector<Map> maps)
{
    std::vector<std::pair<ChoiceOrder, Map>> ordered;
    ordered.reserve(maps.size());
    for (Map& map : maps)
    {
        map.Source = registry.ResolveGuid(map.Source);
        map.Target = registry.ResolveGuid(map.Target);
        ordered.emplace_back(OrderOf(registry, map.File), std::move(map));
    }
    std::ranges::sort(ordered, {}, &std::pair<ChoiceOrder, Map>::first);

    m_Maps.reserve(ordered.size());
    for (auto& [order, map] : ordered)
    {
        const auto [used, isFirst] =
            m_ByPair.try_emplace(Pair{map.Source, map.Target}, static_cast<uint32>(m_Maps.size()));
        if (isFirst)
            m_Maps.push_back(std::move(map));
        else
            m_SamePairs.push_back({m_Maps[used->second], std::move(map)});
    }
}

const AuthoredRetargetMaps::Map* AuthoredRetargetMaps::Find(const GUID& source, const GUID& target) const
{
    const auto found = m_ByPair.find(Pair{source, target});
    return found != m_ByPair.end() ? &m_Maps[found->second] : nullptr;
}

} // namespace GameEngine::Engine::Renderer
