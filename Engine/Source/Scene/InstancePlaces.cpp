#include "Scene/InstancePlaces.h"

#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/LostPartParent.h"
#include "Scene/SceneDoc.h"

#include <span>

namespace GameEngine::Scene
{

InstancePlaces::InstancePlaces(const ECS::World& world)
    : m_World(world)
{
}

InstancePlace InstancePlaces::StartAt(ECS::EntityHandle root, const PrefabTemplate* prefab)
{
    Instance& instance = m_Instances.emplace_back();
    if (const auto* tag = m_World.GetComponent<Components::SceneEntityTag>(root))
        instance.Id = std::string(tag->View());
    instance.Prefab = prefab;
    if (prefab)
        instance.Addresses.insert(prefab->Addresses.begin(), prefab->Addresses.end());
    return {m_Instances.size() - 1, {}, true};
}

std::optional<InstancePlace> InstancePlaces::PlaceUnder(const InstancePlace& parent, std::string_view identity)
{
    if (!IsMemberTag(identity))
        return std::nullopt;
    Instance& instance = m_Instances[parent.Instance];
    const std::span<const PrefabTemplate::DisplacedPart> displaced =
        instance.Prefab ? std::span(instance.Prefab->DisplacedParts) : std::span<const PrefabTemplate::DisplacedPart>();
    InstancePlace place{parent.Instance, AddressFromPlace(displaced, instance.Id, parent.Address, identity), true};
    place.IsPart = !instance.Prefab || instance.Addresses.contains(place.Address);

    if (identity != JoinPath(instance.Id, place.Address))
    {
        const std::string pathToInstance = instance.Id + ".";
        if (!identity.starts_with(pathToInstance))
            return std::nullopt;
        place = {parent.Instance, std::string(identity.substr(pathToInstance.size())), false};
    }
    if (!instance.Taken.insert(place.Address).second)
        return std::nullopt;
    return place;
}

} // namespace GameEngine::Scene
