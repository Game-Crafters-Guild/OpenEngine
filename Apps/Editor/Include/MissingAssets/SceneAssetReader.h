#pragma once

#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "ECS/Entity.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class Archetype;
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Scene
{
class ISceneComponentSchema;
class SavedComponentSchemas;
} // namespace GameEngine::Scene

namespace GameEngine
{

class AssetRegistry;

/// One asset reference that a saved component names, or the prefab or the scene that an entity is an instance of. The
/// views are valid during the visit only.
struct SceneAssetReference
{
    ECS::EntityHandle Entity;
    const Scene::ISceneComponentSchema* Schema = nullptr; // null for the source of an instance: no field names it
    std::string_view ComponentName;
    GUID Guid;
    AssetType Type = AssetType::Unknown;
    std::string_view AuthoredPath;
    std::string_view PropertyName;
};

/// The assets that the saved components of a world name (Scene::ISceneComponentSchema::EnumerateAssetReferences), and
/// the prefabs and the scenes that its entities are instances of.
/// A Read after the first reads only the chunks where one of these can have changed since (ECS/ChangeFilter.h) and the
/// chunks that have another number of entities. A schema can also ask the asset registry or the clip store which asset
/// a component names, so a Read after a change of one of the two reads everything.
/// Main thread only.
class SceneAssetReader
{
  public:
    using ReferenceVisitor = FunctionRef<void(const SceneAssetReference&)>;

    /// Follows the changes of `world` since the last read. Reads everything when the world is another one or was
    /// cleared, when a module registered or removed a schema or a field table, and when `registry`
    /// (AssetRegistry::GetMetaValueChangeCount) or the clip store (ClipStore::GetChangeCount) changed.
    void Read(const ECS::World& world, const AssetRegistry& registry);

    /// Calls `visit` for each reference by one of `assets`, in the order of the world. Reads only the chunks that name
    /// one of them. `world` must be as the last Read found it, and `visit` must not change it.
    void Visit(const ECS::World& world, const FastHashSet<GUID>& assets, ReferenceVisitor visit) const;

    /// Each GUID that the scene names, with the number of chunks that name it.
    const FastHashMap<GUID, std::uint32_t>& GetAssets() const { return m_Assets; }
    /// The references with a GUID that is not null.
    std::size_t GetReferenceCount() const { return m_ReferenceCount; }
    std::size_t GetEntityCount() const { return m_EntityCount; }
    /// The entities that the last Read read.
    std::size_t GetEntitiesRead() const { return m_EntitiesRead; }

  private:
    struct KnownChunk
    {
        std::vector<GUID> Assets; // sorted, each once
        std::size_t References = 0;
        std::size_t EntityCount = 0;
    };

    struct KnownArchetype
    {
        ECS::ComponentSignature Signature;
        // The schemas that can name an asset, and whether an entity can be an instance of a prefab or a scene.
        std::vector<const Scene::ISceneComponentSchema*> Schemas;
        bool HasSource = false;
        // The columns of the components that these read; -1 for a component without bytes.
        std::vector<int> Columns;
        std::vector<KnownChunk> Chunks;
        bool Found = false; // the archetype is in the world's list of the current read
    };

    void FollowArchetypes(const ECS::World& world);
    void ReadArchetype(const ECS::World& world, const ECS::Archetype& archetype, KnownArchetype& known);
    void ReadChunk(const ECS::World& world, std::span<const ECS::EntityHandle> entities, const KnownArchetype& known,
                   KnownChunk& chunk);
    // Forgets the chunks of `known` from `first` on.
    void DropChunks(KnownArchetype& known, std::size_t first);
    void ReleaseAssets(const KnownChunk& chunk);

    FastHashMap<const ECS::Archetype*, KnownArchetype> m_Known;
    std::vector<const ECS::Archetype*> m_Archetypes; // those that can name an asset, in the order of the world
    FastHashMap<GUID, std::uint32_t> m_Assets;
    std::vector<GUID> m_ChunkAssets; // reused by ReadChunk
    ECS::ChangeGate m_Gate;
    std::size_t m_ReferenceCount = 0;
    std::size_t m_EntityCount = 0;
    std::size_t m_EntitiesRead = 0;
    // What the kept results hold for, beside the bytes of the components.
    struct Sources
    {
        std::uint64_t WorldId = 0; // 0 for no read: world ids start at 1
        std::uint64_t ResetGeneration = 0;
        std::uint64_t SchemaVersion = 0;
        std::uint64_t AssetChanges = 0;
        std::uint64_t ClipChanges = 0;

        bool operator==(const Sources&) const = default;
    };
    Sources m_Sources;
};

} // namespace GameEngine
