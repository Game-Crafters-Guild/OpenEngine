#include "VersionControl/SceneDiff/SceneDiffLiveOverlay.h"

#include "Components/Hierarchy.h"
#include "Components/SceneEntityTag.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// The place of an entity among its siblings is no value of the entity alone. A file has the line only where the order
// of its sections does not tell the place, so the line and the number in the world do not say whether a row moved.
constexpr std::string_view kPlaceKey = "HierarchyOrder.order";

// Serializes the entity through the same schemas the scene writer uses, so the
// keys line up with the "Component.field" keys BuildSceneDiff parses. A field
// that another component drives has no live value, as it has no line in a save.
// The place has no live value either.
FlatMap<std::string, std::string> SerializeLiveProperties(
    ECS::World& world, ECS::EntityHandle entity)
{
    FlatMap<std::string, std::string> properties;
    for (const std::string& line : Scene::SerializeEntityLines(world, entity))
    {
        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        const std::string_view key = TrimWhitespaceView(std::string_view(line).substr(0, equals));
        if (key == kPlaceKey)
            continue;
        properties.InsertOrAssign(std::string(key),
                                  std::string(TrimWhitespaceView(std::string_view(line).substr(equals + 1))));
    }
    return properties;
}

// Puts the values that `other` has into `property`, which has the same key.
void JoinProperty(ScenePropertyDiff& property, ScenePropertyDiff&& other)
{
    if (!other.OriginalValue.empty())
        property.OriginalValue = std::move(other.OriginalValue);
    if (!other.CurrentValue.empty())
        property.CurrentValue = std::move(other.CurrentValue);
    if (property.OriginalValue == property.CurrentValue)
        property.State = SceneDiffState::Unchanged;
    else if (property.OriginalValue.empty())
        property.State = SceneDiffState::Added;
    else
        property.State = property.CurrentValue.empty() ? SceneDiffState::Removed : SceneDiffState::Modified;
}

// Gives each key the name that its component has in a file now. The two files can name one component differently
// ("Combat::Health" and "Health"), because the name depends on the other components of the game: such keys are one
// property.
std::vector<ScenePropertyDiff> WithPresentComponentNames(std::vector<ScenePropertyDiff> properties)
{
    std::vector<ScenePropertyDiff> joined;
    joined.reserve(properties.size());
    FlatMap<std::string, std::size_t> indexByKey;
    std::string authoredName; // of the property before this one
    std::string presentName;
    for (ScenePropertyDiff& property : properties)
    {
        const std::size_t dot = property.Key.find('.');
        if (dot != std::string::npos)
        {
            if (const std::string_view name = std::string_view(property.Key).substr(0, dot); name != authoredName)
            {
                authoredName = name;
                const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find(name);
                presentName = schema ? std::string(schema->GetComponentName()) : authoredName;
            }
            property.Key.erase(0, dot).insert(0, presentName);
        }
        if (const std::size_t* index = indexByKey.Find(property.Key))
        {
            JoinProperty(joined[*index], std::move(property));
            continue;
        }
        indexByKey.InsertOrAssign(property.Key, joined.size());
        joined.push_back(std::move(property));
    }
    return joined;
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
    return tag ? std::string(tag->View()) : std::string{};
}
} // namespace

SceneObjectDiff OverlaySceneDiffWithLiveValues(SceneObjectDiff object,
                                               ECS::World& world,
                                               ECS::EntityHandle entity)
{
    object.Properties = WithPresentComponentNames(std::move(object.Properties));
    std::erase_if(object.Properties, [](const ScenePropertyDiff& property) { return property.Key == kPlaceKey; });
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
