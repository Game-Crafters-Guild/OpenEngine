#pragma once

// ComponentFactory — runtime "add a default-constructed component by type id".
//
// Runtime scene loading and the editor's discoverable Add Component menu know a
// component only by its runtime ComponentTypeId, but adding it correctly requires
// default member values like Light::Intensity or AnimatorRef::Speed = 1.0
// to be honoured. This registry stores default bytes for all reflected components and
// menu creators for the subset that should be user-addable.
//
// Registered alongside the reflection field tables (see ComponentReflection.cpp).
// Kept standalone (NOT folded into the widely-included ComponentRegistry.h) so
// it adds no recompile pressure, and editor-facing UX (display name, category,
// hidden) lives editor-side, not here.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace GameEngine {
namespace ECS {

class World;
struct EntityHandle;

using ComponentTypeId = std::uint64_t;

class ComponentFactory
{
public:
    /// Default-construct the component and add it to the entity. Returns true when the entity holds the
    /// component after the call, and false otherwise.
    using CreateFn = std::function<bool(World&, EntityHandle)>;
    /// Adjust a component's default bytes, in place, to the entity it is added
    /// to: a default that depends on what else the entity carries.
    using DeriveDefaultsFn =
        std::function<void(const World&, EntityHandle, std::span<std::uint8_t> bytes)>;

    /// Store the creator of typeId and replace an earlier one. Create calls the creator in place in the
    /// registry, so a creator must not register a component.
    static void Register(ComponentTypeId typeId, CreateFn create);

    /// Store a copy of the default bytes of a trivially copyable T, also when `addable` is false, so hot-reload
    /// migration covers hidden components. `addable` also registers an Add Component creator that adds the
    /// bytes through World::SetComponentBytesImmediate; it adds nothing until the ECS has a handler for typeId.
    static void RegisterDefaultBytes(ComponentTypeId typeId, const void* defaultBytes, std::size_t size,
                                     bool addable);

    /// Copy the default bytes of typeId, sized to the current sizeof(T), into out. Returns false when
    /// no bytes are recorded. Hot-reload migration seeds the new layout and the new fields from them.
    static bool GetDefaultBytes(ComponentTypeId typeId, std::vector<std::uint8_t>& out);

    /// Size in bytes of the recorded default bytes of typeId, or 0 when none are recorded.
    static std::size_t GetDefaultByteSize(ComponentTypeId typeId);

    /// Register how a type's defaults follow the entity it is added to. Create applies it to
    /// the default bytes whenever it adds that type; a load then applies the saved fields over
    /// them, so a saved value always wins.
    static void RegisterDerivedDefaults(ComponentTypeId typeId, DeriveDefaultsFn derive);

    /// All type ids with recorded default bytes, addable or not, sorted by type id. Hot-reload migration
    /// snapshots and migrates this set; RegisteredTypes() lists only the types with a creator.
    static std::vector<ComponentTypeId> DefaultByteTypes();

    /// Add a default-constructed component of typeId to the entity, with its defaults derived for the
    /// entity when the type registered a derivation. Returns true only when the entity holds the
    /// component after the call: false with no creator or default bytes, or no ECS handler for the type.
    static bool Create(World& world, EntityHandle entity, ComponentTypeId typeId);

    /// True when typeId has a creator or default bytes.
    static bool Has(ComponentTypeId typeId);

    /// All type ids with a creator, the types the Add Component menu can list, sorted by type id.
    static std::vector<ComponentTypeId> RegisteredTypes();

    /// Drops each type whose default bytes the load {moduleId, generation} (ECS/ModuleRegistration.h) recorded, and
    /// each creator and derivation that the load registered, so the Add Component menu does not list a type of a module
    /// that is not loaded. An engine type stays, also when the module recorded its default bytes again or has a
    /// derivation for it. Call it while the module is mapped. Returns the number of types.
    static std::size_t PurgeModuleTypes(std::string_view moduleId, std::uint64_t generation);

    /// Module reload: drops each creator and each derivation that an older load of `moduleId` registered and that the
    /// load `currentGeneration` did not register again. So the Add Component menu lists only what the new code offers,
    /// and no function of the older module stays when its code is unmapped. The default bytes stay, because an open
    /// world can hold a type that the new code does not have.
    static void RetireSupersededModuleCreators(std::string_view moduleId, std::uint64_t currentGeneration);

    /// Test seam: drop the type's creator, default bytes and derivation so later tests start clean.
    static void UnregisterForTests(ComponentTypeId typeId);
};

} // namespace ECS
} // namespace GameEngine
