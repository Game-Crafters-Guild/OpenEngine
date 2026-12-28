#include "Inspectors/BuiltInInspectorRegistration.h"

#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiPathTrace.h"
#include "AIECS/Components/AiStateTree.h"
#include "AIECS/Components/AiTrace.h"
#include "Components/Navigation/NavigationSource.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/SceneLostParent.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SpatialGridMover.h"
#include "Components/Terrain/GroundStreamingSource.h"
#include "ECS/ECS.h"
#include "Editor/Entities/EditorComponentTraits.h"

#include <array>
#include <string_view>
#include <utility>

namespace GameEngine
{

namespace
{

// The editor traits of a component that needs only names, style classes, or inspector visibility.
// An empty text keeps the default.
struct DataOnlyComponentTraits
{
    ECS::ComponentTypeId TypeId = 0;
    std::string_view DisplayName;
    std::string_view InspectorCategory;
    std::string_view InspectorTooltip;
    std::string_view InspectorIconClass;
    std::string_view HierarchyRowClass;
    bool HideInInspector = false;
};

constexpr std::array kDataOnlyComponentTraits = {
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::SpatialGridMover>(),
        .DisplayName = "Spatial Grid Mover",
        .InspectorCategory = "AI",
        .InspectorTooltip = "The spatial grid indexes this entity as a sphere at its position, so AI senses, "
                            "triggers and combat find it with a query.",
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::NavigationSource>(),
        .DisplayName = "Navigation Source",
        .InspectorCategory = "Navigation",
        .InspectorTooltip = "Whether the navigation bake reads the meshes of this entity and of its children that "
                            "set no policy of their own. Colliders keep their own rule.",
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::GroundStreamingSource>(),
        .DisplayName = "Ground Streaming Source",
        .InspectorCategory = "Physics",
        .InspectorTooltip = "Keeps ground collision around this entity on every streamed terrain, wherever the "
                            "cameras are: for a kinematic body that casts rays for its ground, a far raycast or a "
                            "spawn point.",
    },
    // Both classes resolve to the same icon in views.css, so the inspector section and the hierarchy row agree.
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::DDGIVolume>(),
        .DisplayName = "DDGI Volume",
        .InspectorIconClass = "inspector-section-icon-ddgi-volume",
        .HierarchyRowClass = "hierarchy-entity-ddgi-volume",
    },
    // AddLostSourceNotice says above the sections what a person needs of these two.
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::SceneLostParent>(),
        .HideInInspector = true,
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::SceneLostPrefab>(),
        .HideInInspector = true,
    },
    // Opaque runtime per-agent AI program cell buffers, not user-authored inspector fields.
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::AiCellsSmall>(),
        .HideInInspector = true,
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::AiCellsMedium>(),
        .HideInInspector = true,
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::AiCellsLarge>(),
        .HideInInspector = true,
    },
    // Runtime AI state-tree run state and decision trace rings managed by AI systems, not user-edited.
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::AiStateTree>(),
        .HideInInspector = true,
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::AiTrace>(),
        .HideInInspector = true,
    },
    DataOnlyComponentTraits{
        .TypeId = ECS::GetComponentTypeId<Components::AiPathTrace>(),
        .HideInInspector = true,
    },
};

} // namespace

void RegisterBuiltInComponentTraits()
{
    for (const DataOnlyComponentTraits& entry : kDataOnlyComponentTraits)
    {
        Editor::EditorComponentTraits traits;
        traits.DisplayName = entry.DisplayName;
        traits.InspectorCategory = entry.InspectorCategory;
        traits.InspectorTooltip = entry.InspectorTooltip;
        traits.InspectorIconClass = entry.InspectorIconClass;
        traits.HierarchyRowClass = entry.HierarchyRowClass;
        traits.HideInInspector = entry.HideInInspector;
        Editor::EditorComponentTraitsRegistry::Get().Register(entry.TypeId, std::move(traits));
    }
}

} // namespace GameEngine
