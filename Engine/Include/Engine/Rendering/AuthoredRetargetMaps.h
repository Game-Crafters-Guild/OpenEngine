#pragma once

#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <filesystem>
#include <span>
#include <vector>

namespace GameEngine
{
class AssetRegistry;

namespace Engine::Renderer
{

/// The retarget maps that the files of a project hold, by the two models that each map names. The name and the folder
/// of a map's file have no meaning. The editor, an export and a game choose the same map for a pair on each computer.
class AuthoredRetargetMaps
{
public:
    /// A map file and the GUIDs of its two models.
    struct Map
    {
        GUID Guid;
        std::filesystem::path File;
        GUID Source;
        GUID Target;
    };
    /// Two map files that name the same two models.
    struct SamePair
    {
        Map Used;
        Map Unused;
    };
    /// A map file of a mounted source.
    struct MapFile
    {
        GUID Guid;
        std::filesystem::path File;
    };

    /// The map files of every mounted source. It reads every record of the registry once: call it when the maps
    /// changed, not once per frame.
    static std::vector<MapFile> ListFiles(const AssetRegistry& registry);

    AuthoredRetargetMaps() = default;
    /// `maps` name their two models as their files do. When two of them name one pair, a map of the project comes
    /// before a map of a package, and then the first path inside its source is used.
    AuthoredRetargetMaps(const AssetRegistry& registry, std::vector<Map> maps);

    /// The map of a pair, or null. The table holds each model under the GUID that AssetRegistry::ResolveGuid gives, so
    /// a renamed model keeps its maps; ask with that GUID.
    const Map* Find(const GUID& source, const GUID& target) const;
    /// One map for each pair, in the order of the choice.
    std::span<const Map> Maps() const { return m_Maps; }
    std::span<const SamePair> SamePairs() const { return m_SamePairs; }

private:
    struct Pair
    {
        GUID Source;
        GUID Target;
        bool operator==(const Pair&) const = default;
    };
    struct PairHash
    {
        uint64 operator()(const Pair& pair) const;
    };

    std::vector<Map> m_Maps;
    FastHashMap<Pair, uint32, PairHash> m_ByPair; // the index in m_Maps
    std::vector<SamePair> m_SamePairs;
};

} // namespace Engine::Renderer
} // namespace GameEngine
