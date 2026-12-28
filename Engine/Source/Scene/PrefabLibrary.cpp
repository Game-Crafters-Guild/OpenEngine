#include "Scene/PrefabLibrary.h"

#include "AssetCore/AssetTypes.h"
#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/HierarchyQueries.h"
#include "Components/Spline/SplineComponent.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/EntityRemap.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/EngineSceneLoadOptions.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scripting/AbiMainThread.h"
#include "SplineECS/SplineService.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace GameEngine::Scene
{

namespace
{
// True when `prefab` read one of `changedFiles`, or missed one of them, when it was built. They are registry keys.
bool ReadsAnyOf(const PrefabTemplate& prefab, std::span<const std::string> changedFiles)
{
    for (const std::filesystem::path& file : prefab.Files)
    {
        const std::string key = AssetPaths::NormalizeForRegistryKey(file);
        if (std::find(changedFiles.begin(), changedFiles.end(), key) != changedFiles.end())
            return true;
    }
    return false;
}

// True when an entity of `prefab`, in `world`, keeps in `kept` a component of a type that is registered now,
// or a line of a field that its component has now.
bool KeepsDataThatResolves(const PrefabTemplate& prefab, const ECS::World& world,
                           const ECS::UnresolvedComponentStore& kept)
{
    for (const ECS::EntityHandle entity : prefab.Entities)
    {
        if (const auto it = kept.Map().find(entity); it != kept.Map().end())
        {
            for (const ECS::PreservedComponent& component : it->second)
            {
                if (SceneSchemaRegistry::Find(component.Name))
                    return true;
            }
        }
        const std::vector<ECS::PreservedField>* fields = kept.FieldsFor(entity);
        if (!fields)
            continue;
        for (const ECS::PreservedField& field : *fields)
        {
            if (field.AwaitsField && world.HasComponent(entity, field.TypeId) &&
                ECS::ComponentFieldRegistry::FindField(field.TypeId, field.Field))
                return true;
        }
    }
    return false;
}

// The component types of the entities of `prefab`, in `world`.
FlatSet<ECS::ComponentTypeId> ComponentTypesOf(const PrefabTemplate& prefab, const ECS::World& world)
{
    FlatSet<ECS::ComponentTypeId> types;
    const ECS::Archetype* last = nullptr;
    for (const ECS::EntityHandle entity : prefab.Entities)
    {
        const ECS::Archetype* archetype = world.GetEntityArchetype(entity);
        if (!archetype || archetype == last)
            continue;
        last = archetype;
        for (const ECS::ComponentTypeId type : archetype->GetSignature().GetComponents())
            types.Insert(type);
    }
    return types;
}

// True when an entity of `prefab`, in `world`, has a component whose type is not registered: the module that
// registers it is not loaded.
bool HoldsUnregisteredComponent(const PrefabTemplate& prefab, const ECS::World& world)
{
    const FlatSet<ECS::ComponentTypeId> types = ComponentTypesOf(prefab, world);
    return std::any_of(types.begin(), types.end(),
                       [](ECS::ComponentTypeId type) { return !ECS::ComponentRegistry::GetHandler(type); });
}

// True when an entity of `prefab`, in `world`, has a component of one of `types`.
bool HoldsAnyOf(const PrefabTemplate& prefab, const ECS::World& world, const FlatSet<ECS::ComponentTypeId>& types)
{
    const FlatSet<ECS::ComponentTypeId> held = ComponentTypesOf(prefab, world);
    return std::any_of(types.begin(), types.end(), [&held](ECS::ComponentTypeId type) { return held.Contains(type); });
}

// PrefabTemplate::SplineEntities of `prefab`, in `world`.
std::vector<std::uint32_t> FindSplineEntities(const PrefabTemplate& prefab, const ECS::World& world)
{
    std::vector<std::uint32_t> found;
    for (std::size_t index = 0; index < prefab.Entities.size(); ++index)
    {
        if (world.HasComponent<Components::SplineComponent>(prefab.Entities[index]))
            found.push_back(static_cast<std::uint32_t>(index));
    }
    return found;
}

// The record key of a prefab file: the registry's folded key, so every spelling of one file finds one record.
std::string RecordKey(const std::filesystem::path& path)
{
    return AssetPaths::NormalizeForRegistryKey(path);
}

// True when one of the registry keys `files` is a prefab or a scene: the build of a prefab reads such files as text.
bool HasSceneText(std::span<const std::string> files)
{
    return std::ranges::any_of(files,
                               [](const std::string& file)
                               {
                                   const std::string extension = PathFromUtf8(file).extension().string();
                                   const AssetType type = GetAssetTypeFromExtension(extension);
                                   return type == AssetType::Prefab || type == AssetType::Scene;
                               });
}
} // namespace

PrefabLibrary::PrefabLibrary()
    : m_World(std::make_unique<ECS::World>())
{
    SplineECS::SplineService::RegisterWorldHooks(*m_World);
}

PrefabLibrary::PrefabLibrary(AssetManager& assetManager)
    : m_World(std::make_unique<ECS::World>()), m_AssetManager(&assetManager)
{
    SplineECS::SplineService::RegisterWorldHooks(*m_World);
    m_FilesChanged = assetManager.FilesChanged.Subscribe([this](std::span<const GUID> changed)
                                                         { RebuildChanged(changed); });
}

PrefabLibrary::~PrefabLibrary() = default;

void PrefabLibrary::AssertWritable() const
{
    assert((!m_AssetManager || ScriptingAbi::IsMainThreadOutsideJobFor(EngineCore::GetInstance())) &&
           "The engine's prefab library is written on the main thread only, never inside a job");
}

const PrefabTemplate* PrefabLibrary::FindByPath(const std::filesystem::path& path)
{
    const Record* record = FindRecord(path);
    return record ? record->Current.get() : nullptr;
}

PrefabLibrary::Record* PrefabLibrary::FindRecord(const std::filesystem::path& path)
{
    const std::string key = RecordKey(path);
    const auto find = [this, &key]
    {
        const auto it = m_RecordByPath.find(key);
        return it == m_RecordByPath.end() ? nullptr : it->second;
    };
    Record* record = find();
    const GUID asset = AssetAt(path);
    if (asset.IsNull() || FindRecordOfAsset(asset) == record)
        return record;
    FollowMovedFiles();
    return find();
}

PrefabLibrary::Record* PrefabLibrary::FindRecordOfAsset(const GUID& asset) const
{
    if (Record* record = FindRecord(asset))
        return record;
    const AssetRegistry& registry = m_AssetManager->GetRegistry();
    for (const GUID& earlier : registry.FindRedirectsTo(asset))
    {
        Record* record = FindRecord(earlier);
        if (record && registry.ResolveRecordGuid(earlier) == asset)
            return record;
    }
    return nullptr;
}

PrefabLibrary::Record* PrefabLibrary::FindRecord(const GUID& source) const
{
    const auto it = m_RecordBySource.find(source);
    if (it == m_RecordBySource.end())
        return nullptr;
    // A prefab has the GUID of each path that it was at. Another file can be at that path by now.
    return IsOfAnotherFile(source, it->second->Current->Source) ? nullptr : it->second;
}

bool PrefabLibrary::IsOfAnotherFile(const GUID& name, const GUID& own) const
{
    if (name == own || !m_AssetManager)
        return false;
    const AssetRegistry& registry = m_AssetManager->GetRegistry();
    AssetMetadata metadata{};
    return registry.ResolveRecordGuid(name) != registry.ResolveRecordGuid(own) &&
           registry.TryGetAssetMetadata(name, metadata);
}

const PrefabTemplate* PrefabLibrary::FindByGuid(const GUID& source) const
{
    const Record* record = FindRecord(source);
    return record ? record->Current.get() : nullptr;
}

const PrefabTemplate* PrefabLibrary::FindShown(const ECS::World& world, const GUID& source) const
{
    const Record* record = FindRecord(source);
    const auto it = m_HoldsByWorld.find(world.GetWorldId());
    if (!record || it == m_HoldsByWorld.end() || it->second.Epoch != world.GetEntityHandleEpoch())
        return nullptr;
    const auto held = std::ranges::find(it->second.Prefabs, record, &HeldPrefab::Prefab);
    return held == it->second.Prefabs.end() ? nullptr : held->Shown;
}

const PrefabTemplate* PrefabLibrary::FindForSpawn(const GUID& source) const
{
    const Record* record = FindRecord(source);
    const bool isSetAsideOnly = record && record->References == 0 && record->SetAsideReferences > 0;
    return record && !isSetAsideOnly ? record->Current.get() : nullptr;
}

const PrefabTemplate& PrefabLibrary::Insert(PrefabTemplate built)
{
    AssertWritable();
    assert(!built.Entities.empty() && built.Entities.size() == built.Addresses.size() &&
           "A template has its root and an address per entity");
    Record* resident = FindRecord(built.Path);
    if (resident)
        built.Generation = resident->Current->Generation + 1;

    // A step that runs out of memory leaves a resident record with its current template, so that record changes last.
    // A new record that got no path is not resident, and the next frame boundary removes it.
    PlanTemplate(built);
    built.SplineEntities = FindSplineEntities(built, *m_World);
    RememberFields(built);
    for (const std::filesystem::path& file : built.Files)
        built.FileAssets.push_back(AssetAt(file));
    auto current = std::make_unique<PrefabTemplate>(std::move(built));
    if (!resident)
    {
        Record& added = *m_Records.emplace_back(std::make_unique<Record>(Record{.Current = std::move(current)}));
        NameRecord(added, *added.Current);
        return *added.Current;
    }
    NameRecord(*resident, *current);
    current->ReplacedFields = std::move(resident->Current->ReplacedFields);
    resident->Retired.push_back(std::move(resident->Current));
    resident->Current = std::move(current);
    return *resident->Current;
}

void PrefabLibrary::NameRecord(Record& record, const PrefabTemplate& prefab)
{
    if (!prefab.Source.IsNull())
    {
        m_RecordBySource[prefab.Source] = &record;
        if (m_AssetManager)
        {
            const AssetRegistry& registry = m_AssetManager->GetRegistry();
            for (const GUID& name : {registry.ResolveRecordGuid(prefab.Source), registry.ResolveGuid(prefab.Source)})
            {
                // The redirects of a file that took the name of another one can lead to that other file.
                if (!IsOfAnotherFile(name, prefab.Source) && !FindRecord(name))
                    m_RecordBySource[name] = &record;
            }
        }
    }
    m_RecordByPath[RecordKey(prefab.Path)] = &record;
}

void PrefabLibrary::WaitForFiles(const std::filesystem::path& path, std::span<const std::filesystem::path> files)
{
    AssertWritable();
    const Record* resident = FindRecord(path);
    if (!resident)
        return;
    // At the end, because Origin::File is an index into the list.
    PrefabTemplate& known = *resident->Current;
    for (const std::filesystem::path& file : files)
    {
        if (std::find(known.Files.begin(), known.Files.end(), file) != known.Files.end())
            continue;
        // The last push has its memory already: FollowMovedFiles reads the two lists as pairs.
        const GUID asset = AssetAt(file);
        known.FileAssets.reserve(known.Files.size() + 1);
        known.Files.push_back(file);
        known.FileAssets.push_back(asset);
    }
}

GUID PrefabLibrary::AssetAt(const std::filesystem::path& file) const
{
    return m_AssetManager ? m_AssetManager->GetRegistry().FindRegisteredGuid(file) : GUID::Null();
}

void PrefabLibrary::PlanTemplate(PrefabTemplate& prefab)
{
    if (m_World->PlanMatchesLayouts(prefab.Plan) || HoldsUnregisteredComponent(prefab, *m_World))
        return;
    [[maybe_unused]] const bool planned = m_World->PlanClone(prefab.Entities, prefab.Plan);
    assert(planned && "A template's entities are alive in the library world");
    prefab.RefusedCopyReported = false;
}

void PrefabLibrary::PlanStaleTemplates()
{
    AssertWritable();
    for (const std::unique_ptr<Record>& record : m_Records)
    {
        PlanTemplate(*record->Current);
        for (const std::unique_ptr<PrefabTemplate>& retired : record->Retired)
            PlanTemplate(*retired);
    }
}

bool PrefabLibrary::CanClone(const PrefabTemplate& prefab)
{
    if (m_World->PlanMatchesLayouts(prefab.Plan))
        return true;
    PlanStaleTemplates();
    if (m_World->PlanMatchesLayouts(prefab.Plan))
        return true;
    if (!prefab.RefusedCopyReported)
        Logger::Log::Error("Prefab {} is not copied: the type of one of its components is not registered. If "
                           "its game module is not loaded, rebuild the module. If the module no longer has the "
                           "component, save the prefab again.",
                           PathToNativeUtf8(prefab.Path.filename()));
    prefab.RefusedCopyReported = true;
    return false;
}

ECS::CloneResult PrefabLibrary::Clone(const PrefabTemplate& prefab, ECS::World& world, ECS::EntityRemap& remap)
{
    if (!CanClone(prefab))
    {
        remap = {};
        return ECS::CloneResult::StalePlan;
    }
    const ECS::CloneResult result = world.CreateBatchFromWorld(*m_World, prefab.Plan, remap);
    if (result == ECS::CloneResult::Created)
    {
        for (const std::uint32_t index : prefab.SplineEntities)
            SplineECS::GiveCopyItsOwnSpline(world, remap.GetTargets()[index]);
    }
    return result;
}

PrefabLibrary::WorldHolds& PrefabLibrary::HoldsOf(ECS::World& world)
{
    WorldHolds& holds = m_HoldsByWorld[world.GetWorldId()];
    holds.World = &world;
    if (holds.Epoch != world.GetEntityHandleEpoch())
    {
        DropHolds(world.GetWorldId(), holds);
        holds.Epoch = world.GetEntityHandleEpoch();
    }
    // A restore brought back the run whose holds were set aside.
    if (const auto deferred = m_DeferredWorlds.find(world.GetWorldId());
        deferred != m_DeferredWorlds.end() && deferred->second.Epoch == holds.Epoch)
        TakeBack(holds, deferred->second.SetAside);
    return holds;
}

std::vector<ECS::World*> PrefabLibrary::CollectHoldingWorlds() const
{
    std::vector<ECS::World*> worlds;
    worlds.reserve(m_HoldsByWorld.size());
    for (const auto& [worldId, holds] : m_HoldsByWorld)
    {
        if (ECS::World::FindLiveEntityHandleEpoch(worldId) == holds.Epoch)
            worlds.push_back(holds.World);
    }
    return worlds;
}

std::vector<const PrefabTemplate*> PrefabLibrary::TakePrefabsToFollow(const ECS::World& world)
{
    AssertWritable();
    std::vector<const PrefabTemplate*> prefabs;
    const auto it = m_HoldsByWorld.find(world.GetWorldId());
    if (it == m_HoldsByWorld.end() || it->second.Epoch != world.GetEntityHandleEpoch())
        return prefabs;
    for (HeldPrefab& held : it->second.Prefabs)
    {
        const PrefabTemplate& current = *held.Prefab->Current;
        if (held.FollowedGeneration == current.Generation)
            continue;
        held.FollowedGeneration = current.Generation;
        prefabs.push_back(&current);
    }
    return prefabs;
}

void PrefabLibrary::WaitForPrefab(ECS::World& world, const GUID& source, std::string error)
{
    AssertWritable();
    std::vector<AwaitedPrefab>& awaited = HoldsOf(world).Awaited;
    auto it = std::ranges::find(awaited, source, &AwaitedPrefab::Source);
    if (it == awaited.end())
        it = awaited.insert(awaited.end(), AwaitedPrefab{source, {}});
    if (it->Error == error)
        return;
    Logger::Log::Error("{}", error);
    it->Error = std::move(error);
}

void PrefabLibrary::Hold(ECS::World& world, const PrefabTemplate& prefab)
{
    AssertWritable();
    WorldHolds& holds = HoldsOf(world);
    if (std::ranges::find(holds.Prefabs, &prefab, &HeldPrefab::Shown) != holds.Prefabs.end())
        return;
    // By the template: another prefab can be at its path by now.
    const auto resident = std::ranges::find_if(m_Records, [&prefab](const std::unique_ptr<Record>& record)
                                               { return record->Current.get() == &prefab; });
    assert(resident != m_Records.end() && "Hold names a resident prefab");
    if (resident == m_Records.end() ||
        std::ranges::find(holds.Prefabs, resident->get(), &HeldPrefab::Prefab) != holds.Prefabs.end())
        return;
    ++(*resident)->References;
    holds.Prefabs.push_back({resident->get(), &prefab, std::nullopt});
}

void PrefabLibrary::DropHolds(std::uint64_t worldId, WorldHolds& holds)
{
    const bool isEmpty = holds.Prefabs.empty() && holds.Awaited.empty();
    const auto deferred = m_DeferredWorlds.find(worldId);
    if (isEmpty || deferred == m_DeferredWorlds.end() || deferred->second.Epoch != holds.Epoch)
    {
        ReleaseHolds(holds);
        return;
    }
    for (const HeldPrefab& held : holds.Prefabs)
    {
        --held.Prefab->References;
        ++held.Prefab->SetAsideReferences;
    }
    deferred->second.SetAside.Prefabs = std::exchange(holds.Prefabs, {});
    deferred->second.SetAside.Awaited = std::exchange(holds.Awaited, {});
}

void PrefabLibrary::TakeBack(WorldHolds& holds, WorldHolds& setAside)
{
    for (const HeldPrefab& held : setAside.Prefabs)
    {
        --held.Prefab->SetAsideReferences;
        if (const auto newer = std::ranges::find(holds.Prefabs, held.Prefab, &HeldPrefab::Prefab);
            newer != holds.Prefabs.end())
        {
            // The entities that came back show the generation of the hold that was set aside.
            newer->Shown = held.Shown;
            continue;
        }
        ++held.Prefab->References;
        holds.Prefabs.push_back(held);
    }
    for (AwaitedPrefab& awaited : setAside.Awaited)
    {
        if (std::ranges::find(holds.Awaited, awaited.Source, &AwaitedPrefab::Source) == holds.Awaited.end())
            holds.Awaited.push_back(std::move(awaited));
    }
    setAside = {};
}

void PrefabLibrary::ReleaseSetAside(WorldHolds& setAside)
{
    for (const HeldPrefab& held : setAside.Prefabs)
        --held.Prefab->SetAsideReferences;
    setAside = {};
}

void PrefabLibrary::ReleaseHolds(WorldHolds& holds)
{
    for (const HeldPrefab& held : holds.Prefabs)
        --held.Prefab->References;
    holds.Prefabs.clear();
    holds.Awaited.clear();
}

void PrefabLibrary::CollectAtFrameBoundary()
{
    AssertWritable();
    for (auto it = m_HoldsByWorld.begin(); it != m_HoldsByWorld.end();)
    {
        const std::optional<std::uint64_t> epoch = ECS::World::FindLiveEntityHandleEpoch(it->first);
        if (epoch && *epoch == it->second.Epoch)
        {
            ++it;
            continue;
        }
        DropHolds(it->first, it->second);
        it = m_HoldsByWorld.erase(it);
    }
    for (auto it = m_DeferredWorlds.begin(); it != m_DeferredWorlds.end();)
    {
        if (ECS::World::FindLiveEntityHandleEpoch(it->first))
        {
            ++it;
            continue;
        }
        ReleaseSetAside(it->second.SetAside);
        it = m_DeferredWorlds.erase(it);
    }

    // A deferred world's instances still show a retired generation: its resume compares with it.
    // A frame with no retired generation builds no set.
    FastHashSet<const PrefabTemplate*> shown;
    const bool anyRetired = std::any_of(m_Records.begin(), m_Records.end(),
                                        [](const std::unique_ptr<Record>& record)
                                        { return !record->Retired.empty(); });
    if (anyRetired)
    {
        for (const auto& [worldId, holds] : m_HoldsByWorld)
        {
            for (const HeldPrefab& held : holds.Prefabs)
                shown.insert(held.Shown);
        }
        for (const auto& [worldId, deferred] : m_DeferredWorlds)
        {
            for (const HeldPrefab& held : deferred.SetAside.Prefabs)
                shown.insert(held.Shown);
        }
    }
    bool allHeld = true;
    for (const std::unique_ptr<Record>& record : m_Records)
    {
        std::erase_if(record->Retired,
                      [this, &shown](const std::unique_ptr<PrefabTemplate>& retired)
                      {
                          if (shown.contains(retired.get()))
                              return false;
                          DestroyTemplate(*retired);
                          return true;
                      });
        allHeld = allHeld && record->IsHeld();
    }
    if (allHeld)
        return;
    const auto namesUnheld = [](const auto& entry) { return !entry.second->IsHeld(); };
    std::erase_if(m_RecordByPath, namesUnheld);
    std::erase_if(m_RecordBySource, namesUnheld);
    std::erase_if(m_Records,
                  [this](const std::unique_ptr<Record>& record)
                  {
                      if (record->IsHeld())
                          return false;
                      DestroyTemplate(*record->Current);
                      return true;
                  });
}

void PrefabLibrary::RebuildChanged(std::span<const GUID> changed)
{
    AssertWritable();
    if (!m_AssetManager || (m_Records.empty() && m_HoldsByWorld.empty()))
        return;
    AssetRegistry& registry = m_AssetManager->GetRegistry();
    std::vector<std::string> changedFiles;
    for (const GUID& guid : changed)
    {
        if (const std::filesystem::path path = registry.FindAssetPath(guid); !path.empty())
            changedFiles.push_back(AssetPaths::NormalizeForRegistryKey(path));
    }
    RebuildKeys(changedFiles);
}

void PrefabLibrary::RebuildFiles(std::span<const std::filesystem::path> files)
{
    AssertWritable();
    if (!m_AssetManager || (m_Records.empty() && m_HoldsByWorld.empty()))
        return;
    std::vector<std::string> changedFiles;
    for (const std::filesystem::path& file : files)
        changedFiles.push_back(AssetPaths::NormalizeForRegistryKey(file));
    RebuildKeys(changedFiles);
}

void PrefabLibrary::RememberFields(const PrefabTemplate& prefab)
{
    // The library of one scene load ends before a reload.
    if (!m_AssetManager)
        return;
    for (const ECS::ComponentTypeId type : ComponentTypesOf(prefab, *m_World))
    {
        if (!ECS::ComponentFieldRegistry::Has(type) || m_KnownFields.contains(type))
            continue;
        std::vector<KnownField>& known = m_KnownFields[type];
        for (const ECS::FieldInfo& field : ECS::ComponentFieldRegistry::Get(type))
            known.push_back({std::string(field.Name), field.Size, field.Type});
    }
}

FlatSet<ECS::ComponentTypeId> PrefabLibrary::TakeTypesWithResetFields()
{
    FlatSet<ECS::ComponentTypeId> reset;
    for (auto& [type, known] : m_KnownFields)
    {
        // While its module is not loaded, a type has no field table and its values wait.
        if (!ECS::ComponentFieldRegistry::Has(type))
            continue;
        const std::span<const ECS::FieldInfo> fields = ECS::ComponentFieldRegistry::Get(type);
        for (KnownField& field : known)
        {
            const auto now = std::find_if(fields.begin(), fields.end(),
                                          [&field](const ECS::FieldInfo& info) { return info.Name == field.Name; });
            const bool wasGone = std::exchange(field.IsGone, now == fields.end());
            if (field.IsGone)
                continue;
            if (wasGone || now->Type != field.Type || now->Size != field.Size)
                reset.Insert(type);
            field.Type = now->Type;
            field.Size = now->Size;
        }
        for (const ECS::FieldInfo& info : fields)
        {
            if (std::any_of(known.begin(), known.end(),
                            [&info](const KnownField& field) { return field.Name == info.Name; }))
                continue;
            // A template built before a new field keeps the line of this field as text. But a line finds its field in
            // any letter case, so it has read the line of a field that had the same name in another case.
            if (std::any_of(known.begin(), known.end(),
                            [&info](const KnownField& field) { return EqualsIgnoreCase(field.Name, info.Name); }))
                reset.Insert(type);
            known.push_back({std::string(info.Name), info.Size, info.Type});
        }
    }
    return reset;
}

std::vector<ECS::World*> PrefabLibrary::RebuildTemplatesAfterReload()
{
    AssertWritable();
    if (!m_AssetManager)
        return {};
    const FlatSet<ECS::ComponentTypeId> reset = TakeTypesWithResetFields();
    const ECS::UnresolvedComponentStore* kept = m_World->TryGetUnresolvedComponents();
    const bool keepsData = kept && !(kept->Empty() && kept->FieldsEmpty());
    if (!keepsData && reset.Empty())
        return {};
    FollowMovedFiles();
    std::vector<const PrefabTemplate*> stale;
    for (const std::unique_ptr<Record>& record : m_Records)
    {
        const PrefabTemplate& current = *record->Current;
        if ((keepsData && KeepsDataThatResolves(current, *m_World, *kept)) ||
            (!reset.Empty() && HoldsAnyOf(current, *m_World, reset)))
            stale.push_back(&current);
    }
    return RebuildTemplates(stale);
}

void PrefabLibrary::KeepReplacedFields(const ECS::ComponentLayoutChange& change,
                                       std::span<const ECS::FieldInfo* const> leaving)
{
    AssertWritable();
    std::vector<std::uint8_t> bytes;
    for (const std::unique_ptr<Record>& record : m_Records)
    {
        PrefabTemplate& prefab = *record->Current;
        std::erase_if(prefab.ReplacedFields,
                      [&change, leaving](const PrefabTemplate::ReplacedField& replaced)
                      {
                          return replaced.Component == change.Id &&
                                 std::any_of(leaving.begin(), leaving.end(), [&replaced](const ECS::FieldInfo* field)
                                             { return field->Name == replaced.Name; });
                      });
        for (std::size_t index = 0; index < prefab.Entities.size(); ++index)
        {
            if (!m_World->CaptureStoredBytes(prefab.Entities[index], change.Id, bytes) ||
                bytes.size() != change.OldSize)
                continue;
            for (const ECS::FieldInfo* field : leaving)
            {
                const auto first = bytes.begin() + field->Offset;
                prefab.ReplacedFields.push_back({prefab.Addresses[index], change.Id, std::string(field->Name),
                                                 field->Type, {first, first + field->Size}});
            }
        }
    }
}

void PrefabLibrary::SetPropagationDeferred(ECS::World& world, bool deferred)
{
    AssertWritable();
    if (deferred)
    {
        m_DeferredWorlds.try_emplace(world.GetWorldId(), DeferredWorld{.Epoch = world.GetEntityHandleEpoch()});
        return;
    }
    if (const auto resumed = m_DeferredWorlds.find(world.GetWorldId()); resumed != m_DeferredWorlds.end())
    {
        // Sets the holds of an earlier run aside first, when no frame ended since the clear.
        WorldHolds& holds = HoldsOf(world);
        TakeBack(holds, resumed->second.SetAside);
        m_DeferredWorlds.erase(resumed);
    }
    const auto it = m_HoldsByWorld.find(world.GetWorldId());
    if (it == m_HoldsByWorld.end())
        return;
    it->second.World = &world;
    if (PropagateToHolder(it->first, it->second))
        InstancesChanged.Invoke(world);
    // A prefab that was repaired while its hold was set aside is read now.
    HoldAwaitedPrefabs();
}

bool PrefabLibrary::PropagateToHolder(std::uint64_t worldId, WorldHolds& holds)
{
    if (ECS::World::FindLiveEntityHandleEpoch(worldId) != holds.Epoch)
        return false;
    if (std::ranges::all_of(holds.Prefabs,
                            [](const HeldPrefab& held) { return held.Shown == held.Prefab->Current.get(); }))
        return false;
    InstancesChanging.Invoke(*holds.World);
    Components::ParentRelationIndex parentIndex;
    // Found before the first change, while each instance shows the generation that Shown names.
    const std::vector<ECS::EntityHandle> instances = FindInstancesToChange(*holds.World, *this, parentIndex);
    bool changed = false;
    for (std::size_t index = 0; index < holds.Prefabs.size(); ++index)
    {
        const PrefabTemplate& before = *holds.Prefabs[index].Shown;
        const PrefabTemplate& after = *holds.Prefabs[index].Prefab->Current;
        if (&before == &after)
            continue;
        holds.Prefabs[index].Shown = &after;
        changed = PropagatePrefabGeneration(*holds.World, *this, instances, before, after, parentIndex) || changed;
    }
    return changed;
}

void PrefabLibrary::FollowMovedFiles()
{
    AssertWritable();
    if (!m_AssetManager)
        return;
    const AssetRegistry& registry = m_AssetManager->GetRegistry();
    for (const std::unique_ptr<Record>& record : m_Records)
    {
        PrefabTemplate& prefab = *record->Current;
        for (std::size_t index = 0; index < prefab.Files.size(); ++index)
        {
            GUID& asset = prefab.FileAssets[index];
            AssetMetadata metadata{};
            if (asset.IsNull() || AssetAt(prefab.Files[index]) == asset ||
                !registry.TryGetAssetMetadata(asset, metadata))
                continue;
            const bool isPrefabFile = prefab.Files[index] == prefab.Path;
            // The file took the name of another prefab, and the registry then gives it that prefab's GUID.
            if (const Record* named = FindRecord(metadata.Guid); isPrefabFile && named && named != record.get())
                continue;
            asset = metadata.Guid;
            prefab.Files[index] = metadata.Path;
            if (!isPrefabFile)
                continue;
            const std::filesystem::path moved = std::exchange(prefab.Path, metadata.Path);
            // Another prefab can be at the old path by now.
            if (const auto it = m_RecordByPath.find(RecordKey(moved));
                it != m_RecordByPath.end() && it->second == record.get())
                m_RecordByPath.erase(it);
            NameRecord(*record, *record->Current);
        }
    }
}

void PrefabLibrary::RebuildKeys(std::span<const std::string> changedFiles)
{
    FollowMovedFiles();
    std::vector<const PrefabTemplate*> stale;
    for (const std::unique_ptr<Record>& record : m_Records)
    {
        if (ReadsAnyOf(*record->Current, changedFiles))
            stale.push_back(record->Current.get());
    }
    for (ECS::World* world : RebuildTemplates(stale))
        InstancesChanged.Invoke(*world);
    if (HasSceneText(changedFiles))
        HoldAwaitedPrefabs();
}

void PrefabLibrary::HoldAwaitedPrefabs()
{
    std::optional<EngineSceneLoadOptions> load;
    for (ECS::World* world : CollectHoldingWorlds())
    {
        std::vector<GUID> named;
        for (const AwaitedPrefab& awaited : HoldsOf(*world).Awaited)
            named.push_back(awaited.Source);
        if (named.empty())
            continue;
        if (!load)
        {
            EngineCore& engine = EngineCore::GetInstance();
            load.emplace(*m_AssetManager, engine.GetResolvedAssetRoot(), engine.GetWorkspaceRoot());
        }
        HoldNamedPrefabs(*this, *world, load->Options, std::move(named));
        std::erase_if(HoldsOf(*world).Awaited,
                      [this](const AwaitedPrefab& awaited) { return FindByGuid(awaited.Source) != nullptr; });
    }
}

std::vector<ECS::World*> PrefabLibrary::RebuildTemplates(std::span<const PrefabTemplate* const> stale)
{
    if (stale.empty())
        return {};

    EngineCore& engine = EngineCore::GetInstance();
    const EngineSceneLoadOptions load(*m_AssetManager, engine.GetResolvedAssetRoot(), engine.GetWorkspaceRoot());
    std::vector<PrefabFileToBuild> files;
    files.reserve(stale.size());
    for (const PrefabTemplate* prefab : stale)
        files.push_back({prefab->Path, prefab->Source});
    // A rebuild retires the old generations, which stay alive while a world's instances show them.
    const std::vector<std::string> errors = BuildTemplatesFromFiles(*this, files, load.Options);
    for (std::size_t index = 0; index < files.size(); ++index)
    {
        if (!errors[index].empty())
            Logger::Log::Error("Prefab {} could not be rebuilt, so spawns and loads still use the previous version: {}",
                               PathToNativeUtf8(files[index].Path.filename()), errors[index]);
        else if (const PrefabTemplate* rebuilt = FindByPath(files[index].Path))
            LogRows(*rebuilt, stale[index]);
    }

    // A propagation can hold prefabs, which adds holders: walk a copy of the world ids.
    std::vector<std::uint64_t> worldIds;
    worldIds.reserve(m_HoldsByWorld.size());
    for (const auto& [worldId, holds] : m_HoldsByWorld)
    {
        if (!m_DeferredWorlds.contains(worldId))
            worldIds.push_back(worldId);
    }
    std::vector<ECS::World*> changedWorlds;
    for (const std::uint64_t worldId : worldIds)
    {
        const auto it = m_HoldsByWorld.find(worldId);
        if (it != m_HoldsByWorld.end() && PropagateToHolder(worldId, it->second))
            changedWorlds.push_back(it->second.World);
    }
    // Also for a deferred world: a spawn in it copies the newest generation.
    for (ECS::World* world : CollectHoldingWorlds())
        HoldNamedPrefabs(*this, *world, load.Options, {});
    return changedWorlds;
}

void PrefabLibrary::ReportNotResident(const GUID& source) const
{
    {
        std::lock_guard<std::mutex> lock(m_NotResidentMutex);
        if (!m_ReportedNotResident.insert(source).second)
            return;
    }
    std::string name = source.ToString();
    const AssetPath path = m_AssetManager ? m_AssetManager->GetRegistry().FindAssetPath(source) : AssetPath();
    if (!path.empty())
        name = PathUnderAssetRoot(path, EngineCore::GetInstance().GetResolvedAssetRoot());
    Logger::Log::Error("Prefab {} is not loaded. Reference it from a PrefabRef field of a component in the scene, "
                       "or place an instance in the scene.",
                       name);
}

std::uint32_t PrefabLibrary::GetReferenceCount(const std::filesystem::path& path)
{
    const Record* record = FindRecord(path);
    return record ? record->References : 0u;
}

std::size_t PrefabLibrary::GetRetiredCount() const
{
    std::size_t count = 0;
    for (const std::unique_ptr<Record>& record : m_Records)
        count += record->Retired.size();
    return count;
}

void PrefabLibrary::DestroyTemplate(const PrefabTemplate& prefab)
{
    for (const ECS::EntityHandle entity : prefab.Entities)
    {
        if (m_World->IsValid(entity))
            m_World->DestroyEntityImmediate(entity);
    }
}

} // namespace GameEngine::Scene
