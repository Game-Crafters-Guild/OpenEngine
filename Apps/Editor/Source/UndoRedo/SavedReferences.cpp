#include "UndoRedo/SavedReferences.h"

#include "Components/Navigation/NavigationSurface.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/SnapshotComponents.h"
#include "ECS/Entity.h"
#include "Scene/RuntimeState.h"

#include "AssetCore/GUID.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
using ComponentBytes = std::span<std::uint8_t>;

// A GUID in the bytes of a component.
struct SavedReference
{
    std::size_t Offset = 0;
    // False for the scene of a terrain, which is no value of the user: a step never decides it.
    bool IsAuthored = true;

    ComponentBytes In(ComponentBytes component) const { return component.subspan(Offset, sizeof(GUID)); }
};
static_assert(sizeof(Components::AssetRef<>) == sizeof(GUID));

std::span<const SavedReference> SavedReferencesOf(ECS::ComponentTypeId typeId)
{
    using Components::NavigationSurface;
    using Components::Terrain;
    static constexpr std::array kTerrain{SavedReference{offsetof(Terrain, MaterialLibraryGuid)},
                                         SavedReference{offsetof(Terrain, HeightLayerGuid)},
                                         SavedReference{offsetof(Terrain, BakeOriginScene), false}};
    static constexpr std::array kNavigationSurface{SavedReference{offsetof(NavigationSurface, BakedData)}};
    if (typeId == ECS::GetComponentTypeId<Terrain>())
        return kTerrain;
    if (typeId == ECS::GetComponentTypeId<NavigationSurface>())
        return kNavigationSurface;
    return {};
}

bool IsNull(ComponentBytes guid)
{
    return std::ranges::all_of(guid, [](std::uint8_t byte) { return byte == 0; });
}
} // namespace

void TakeSavedReferences(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                         ComponentBytes left, ComponentBytes entered)
{
    const std::span<const SavedReference> references = SavedReferencesOf(typeId);
    std::vector<std::uint8_t> live;
    if ((references.empty() && !Scene::HasRuntimeState(typeId)) || !world.CaptureComponentBytes(entity, typeId, live))
        return;
    // Bytes of another layout have the reference in another place.
    const auto isOther = [&live](ComponentBytes side) { return !side.empty() && side.size() != live.size(); };
    if (isOther(left) || isOther(entered))
        return;
    Scene::TakeRuntimeState(typeId, left, live);
    Scene::TakeRuntimeState(typeId, entered, live);
    for (const SavedReference& reference : references)
    {
        const ComponentBytes value = reference.In(live);
        // A terrain without a scene had no save since the step that took the scene away, so the step's value is right.
        if (!reference.IsAuthored && IsNull(value))
            continue;
        const bool isChanged = !left.empty() && !entered.empty() &&
                               !std::ranges::equal(reference.In(left), reference.In(entered));
        if (!left.empty())
            std::ranges::copy(value, reference.In(left).begin());
        if (!entered.empty() && !(reference.IsAuthored && isChanged))
            std::ranges::copy(value, reference.In(entered).begin());
    }
}

void TakeSavedReferencesOfWorld(const ECS::World& world, ComponentBytes left, ComponentBytes entered)
{
    for (const ECS::ComponentTypeId typeId :
         {ECS::GetComponentTypeId<Components::Terrain>(), ECS::GetComponentTypeId<Components::NavigationSurface>()})
    {
        const std::vector<ECS::SnapshotComponent> others = ECS::FindSnapshotComponents(entered, typeId);
        for (const ECS::SnapshotComponent& component : ECS::FindSnapshotComponents(left, typeId))
        {
            const auto other = std::ranges::find(others, component.Entity, &ECS::SnapshotComponent::Entity);
            TakeSavedReferences(world, component.Entity, typeId, component.Bytes,
                                other != others.end() ? other->Bytes : ComponentBytes{});
        }
    }
}

} // namespace GameEngine::Editor
