#include "Scene/SubsceneChanges/SubsceneChangeWatch.h"

#include "InspectorRegistry.h"
#include "Scene/SubsceneChanges/SubsceneChangeNotice.h"
#include "UndoRedo/History/HistoryReplayScope.h"

#include "Components/Hierarchy.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

using StateBySubscene = SubsceneChangeWatch::StateBySubscene;

// The roots of the subscenes and of the prefab instances of a world, by their ids.
struct RootsById
{
    FastHashMap<std::string_view, ECS::EntityHandle> Subscenes;
    FastHashSet<std::string_view> Instances;
};

// The subscene that the object `id` came with. None for an object of the scene's own, and for a part of a prefab
// instance: the prefab decides which parts there are.
ECS::EntityHandle SubsceneOfOwnObject(const RootsById& roots, std::string_view id)
{
    for (std::size_t dot = id.rfind('.'); dot != std::string_view::npos && dot > 0; dot = id.rfind('.', dot - 1))
    {
        const std::string_view root = id.substr(0, dot);
        if (roots.Instances.contains(root))
            return {};
        if (const auto subscene = roots.Subscenes.find(root); subscene != roots.Subscenes.end())
            return subscene->second;
    }
    return {};
}

uint64 StateOfObject(const ECS::World& world, ECS::EntityHandle entity, std::string_view id)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    const auto* parentTag = parent ? world.GetComponent<Components::SceneEntityTag>(parent->Entity) : nullptr;
    const std::string_view parentId = parentTag ? parentTag->View() : std::string_view{};
    const uint64 place = Hashing::Fnv1a64(parentId, Hashing::SplitMix64(Hashing::Fnv1a64(id)));
    return Hashing::SplitMix64(place + (world.HasComponent<ECS::Disabled>(entity) ? 1 : 0));
}

StateBySubscene ReadStates(ECS::World& world)
{
    RootsById roots;
    StateBySubscene states;
    world.Query<ECS::Read<Components::SceneSubsceneInstance>, ECS::Read<Components::SceneEntityTag>>()
        .IncludeDisabled()
        .Each(
            [&](ECS::EntityHandle entity, const Components::SceneSubsceneInstance&, const Components::SceneEntityTag& tag)
            {
                roots.Subscenes.emplace(tag.View(), entity);
                states.emplace(entity, 0);
            });
    if (states.empty())
        return states;
    world.Query<ECS::Read<Components::PrefabInstance>, ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&](const Components::PrefabInstance&, const Components::SceneEntityTag& tag)
        { roots.Instances.insert(tag.View()); });
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            // A sum: the order of the objects in the storage does not matter.
            if (const ECS::EntityHandle subscene = SubsceneOfOwnObject(roots, tag.View()); subscene.IsValid())
                states[subscene] += StateOfObject(world, entity, tag.View());
        });
    return states;
}

} // namespace

SubsceneChangeWatch& SubsceneChangeWatch::Get()
{
    static SubsceneChangeWatch s_Watch;
    return s_Watch;
}

void SubsceneChangeWatch::Track(EditorChangeNotifications& notifications, std::function<bool()> isInPlayMode)
{
    m_IsInPlayMode = std::move(isInPlayMode);
    const uint64 channel = notifications.GetChannelId();
    if (std::ranges::find(m_TrackedChannels, channel) != m_TrackedChannels.end())
        return;
    m_TrackedChannels.push_back(channel);
    notifications.SubscribeComponentChanged([this](const EditorChangeNotifications::ComponentChangedEvent& change)
                                            { OnComponentChanged(change); });
    notifications.SubscribeWorldStructureChanged(
        [this](const EditorChangeNotifications::WorldStructureChangedEvent& change) { OnWorldStructureChanged(change); });
}

bool SubsceneChangeWatch::StartForNewScene(ECS::World& world)
{
    if (m_Run == world.GetEntityHandleRun())
        return false;
    m_Run = world.GetEntityHandleRun();
    m_StateBySubscene = ReadStates(world);
    m_Told.clear();
    return true;
}

void SubsceneChangeWatch::TellOnce(const ECS::World& world, ECS::EntityHandle subscene)
{
    if (!subscene.IsValid() || std::ranges::find(m_Told, subscene) != m_Told.end())
        return;
    m_Told.push_back(subscene);
    ShowSubsceneChangeNotice(world, subscene);
}

void SubsceneChangeWatch::OnComponentChanged(const EditorChangeNotifications::ComponentChangedEvent& change)
{
    using ChangeKind = EditorChangeNotifications::ChangeKind;
    // A command announces UndoRedo on its first run too. A change of Play that the person keeps is such a run.
    const bool isEdit = change.kind == ChangeKind::Commit ||
                        (change.kind == ChangeKind::UndoRedo && !HistoryReplayScope::IsActive());
    if (!change.world || change.Untracked || !isEdit || IsInPlayMode())
        return;
    StartForNewScene(*change.world);
    TellOnce(*change.world, Scene::FindSubsceneOf(*change.world, change.entity));
}

void SubsceneChangeWatch::OnWorldStructureChanged(const EditorChangeNotifications::WorldStructureChangedEvent& change)
{
    using StructureChange = EditorChangeNotifications::StructureChange;
    if (!change.world || IsInPlayMode() ||
        (change.change != StructureChange::Composition && change.change != StructureChange::EnableState))
        return;
    if (StartForNewScene(*change.world))
        return;
    const StateBySubscene before = std::exchange(m_StateBySubscene, ReadStates(*change.world));
    for (const auto& [subscene, state] : m_StateBySubscene)
        if (const auto known = before.find(subscene); known != before.end() && known->second != state)
            TellOnce(*change.world, subscene);
}

void RegisterSubsceneChanges(EditorChangeNotifications& notifications, std::function<bool()> isInPlayMode)
{
    SubsceneChangeWatch::Get().Track(notifications, std::move(isInPlayMode));
    InspectorRegistry::Get().RegisterEntityBanner("subscene-change", EntityBannerPlacement::BeforeComponents,
                                                  &AddSubsceneChangeBanner);
}

} // namespace GameEngine::Editor
