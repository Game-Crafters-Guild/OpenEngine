#include "VersionControl/SceneDiff/SceneDiffLiveOverlay.h"

#include "Components/Hierarchy.h"
#include "Components/SceneEntityTag.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace GameEngine::Editor
{
namespace
{
// Serializes the entity through the same schemas the scene writer uses, so the
// keys line up with the "Component.field" keys BuildSceneDiff parses. A field
// that another component drives has no live value, as it has no line in a save.
FlatMap<std::string, std::string> SerializeLiveProperties(
    ECS::World& world, ECS::EntityHandle entity)
{
    FlatMap<std::string, std::string> properties;
    for (const std::string& line : Scene::SerializeEntityLines(world, entity))
    {
        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        properties.InsertOrAssign(
            std::string(TrimWhitespaceView(std::string_view(line).substr(0, equals))),
            std::string(TrimWhitespaceView(std::string_view(line).substr(equals + 1))));
    }
    return properties;
}
// The scene id of the entity's current parent, empty at the root. Parenting
// never appears in the serialized property set, so it has to be read from the
// world directly.
std::string LiveParentSceneId(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    if (!parent || !parent->Entity.IsValid() || !world.IsValid(parent->Entity))
        return {};
    const auto* tag =
        world.GetComponent<Components::SceneEntityTag>(parent->Entity);
    return tag && tag->value[0] != '\0' ? std::string(tag->View()) : std::string{};
}
} // namespace

SceneObjectDiff OverlaySceneDiffWithLiveValues(SceneObjectDiff object,
                                               ECS::World& world,
                                               ECS::EntityHandle entity)
{
    const auto live = SerializeLiveProperties(world, entity);
    object.CurrentParent = LiveParentSceneId(world, entity);
    FlatSet<std::string> seen;
    bool anyChanged = object.WasReparented();
    for (ScenePropertyDiff& property : object.Properties)
    {
        const std::string* liveValue = live.Find(property.Key);
        if (!liveValue)
            continue;
        seen.Insert(property.Key);
        const bool authoredRemoved =
            property.State == SceneDiffState::Removed &&
            property.CurrentValue.empty();
        if (authoredRemoved)
        {
            anyChanged = true;
            continue;
        }
        property.CurrentValue = *liveValue;
        if (property.State != SceneDiffState::Added ||
            !property.OriginalValue.empty())
            property.State =
                property.OriginalValue == property.CurrentValue
                    ? SceneDiffState::Unchanged
                    : SceneDiffState::Modified;
        anyChanged |= property.State != SceneDiffState::Unchanged;
    }
    for (const auto& [key, value] : live)
    {
        if (seen.Contains(key))
            continue;
        const size_t dot = key.find('.');
        const std::string_view component =
            dot == std::string::npos ? std::string_view(key)
                                     : std::string_view(key).substr(0, dot);
        const bool componentAlreadyAuthored = std::any_of(
            object.Properties.begin(), object.Properties.end(),
            [component](const ScenePropertyDiff& property)
            {
                const size_t propertyDot = property.Key.find('.');
                return propertyDot != std::string::npos &&
                       std::string_view(property.Key).substr(0, propertyDot) ==
                           component &&
                       (!property.OriginalValue.empty() ||
                        !property.CurrentValue.empty());
            });
        if (componentAlreadyAuthored)
            continue;
        ScenePropertyDiff property;
        property.Key = key;
        property.CurrentValue = value;
        property.State = SceneDiffState::Added;
        object.Properties.push_back(std::move(property));
        anyChanged = true;
    }
    object.State =
        anyChanged
            ? (object.State == SceneDiffState::Added ? SceneDiffState::Added
                                                     : SceneDiffState::Modified)
            : SceneDiffState::Unchanged;
    return object;
}

} // namespace GameEngine::Editor
