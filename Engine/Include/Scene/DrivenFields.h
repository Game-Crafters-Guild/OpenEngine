#pragma once

// Driven fields: a property of a component that another component sets each frame, for example the rotation of a
// light that a Sky Environment drives. A scene save leaves the line of a driven field out of the file. The module of
// a driver registers one lister, which names the fields that the driver sets now.

#include "ECS/ECS.h" // ECS::EntityHandle, ECS::ComponentTypeId
#include "Types/Types.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
/// One property of one component that another component sets each frame. A lister appends these.
struct DrivenField
{
    ECS::EntityHandle Target;            ///< The entity that holds the property.
    ECS::ComponentTypeId TargetType = 0; ///< The component that holds the property.
    std::string_view Property;           ///< The scene schema's key, for example "rotation". A string literal.
    ECS::EntityHandle Driver;            ///< The entity that holds the driving component.
};

/// Appends each field that the instances of one driver component set in `world` now. It must not write the world.
/// The reference is not const because a query needs one.
using DrivenFieldLister = void (*)(ECS::World& world, std::vector<DrivenField>& out);

/// Registers the lister of `driverType` for the module that registers now (ECS/ModuleRegistration.h). Call it from
/// IEnginePlugin::RegisterSceneSchemas. A second lister for one type is an error in the log, and the first stays; a
/// newer load of the module that registered the first replaces it. Main thread.
void RegisterDrivenFieldLister(ECS::ComponentTypeId driverType, DrivenFieldLister lister);

/// The driven fields of one world at one moment, sorted by target, component and key, as SceneWriteContext::ForWorld
/// collects them. It owns its keys, so it can outlive the module of the lister that named them.
struct DrivenFieldList
{
    struct Entry
    {
        ECS::EntityHandle Target;
        ECS::ComponentTypeId TargetType = 0;
        std::string Property; ///< A copy of DrivenField::Property.
        ECS::EntityHandle Driver;
        ECS::ComponentTypeId DriverType = 0;
    };
    uint64 WorldId = 0;
    std::vector<Entry> Entries;
};

/// A line that a save left out because another component sets its field each frame.
struct DrivenLineLeftOut
{
    std::string EntityId; ///< The id that the save gives the entity; empty when the context names none.
    std::string Key;      ///< The key of the line as the schema writes it, for example "Transform.rotation".
    std::string DriverId; ///< The id that the save gives the driver; empty when the context names none.
    ECS::EntityHandle Entity;
    ECS::EntityHandle Driver;
    ECS::ComponentTypeId DriverType = 0;
};
} // namespace GameEngine::Scene
