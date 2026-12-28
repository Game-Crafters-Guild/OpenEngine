#include "ECS/Component/ComponentFactory.h"

#include "ECS/ECSTemplates.h"  // complete World — RegisterDefaultBytes's creator calls World::SetComponentBytesImmediate
#include "ECS/ModuleRegistration.h"
#include "Types/FlatMap.h"

#include <cstdint>
#include <string>
#include <utility>

namespace GameEngine {
namespace ECS {

namespace {
// A function and the load that registered it, whose module can hold its code. An engine function has no stamp.
template <class Fn>
struct RegisteredFunction
{
    Fn Call;
    ModuleRegistrationStamp Owner;
};
using Creator = RegisteredFunction<ComponentFactory::CreateFn>;
using Derivation = RegisteredFunction<ComponentFactory::DeriveDefaultsFn>;

FlatMap<ComponentTypeId, Creator>& Creators()
{
    static FlatMap<ComponentTypeId, Creator> creators;
    return creators;
}

// Default bytes by type id. GetDefaultBytes and Create read them here; each creator holds its
// own copy, and a reload replaces the creator with its copy.
FlatMap<ComponentTypeId, std::vector<std::uint8_t>>& DefaultBytesMap()
{
    static FlatMap<ComponentTypeId, std::vector<std::uint8_t>> bytes;
    return bytes;
}

// Kept apart from the creators: a derivation registers from its component's own translation
// unit, in whatever order static initialisation runs relative to the reflection registration
// that installs the creator.
FlatMap<ComponentTypeId, Derivation>& Derivations()
{
    static FlatMap<ComponentTypeId, Derivation> derivations;
    return derivations;
}

// The load that recorded the default bytes of each type of a module last. An engine type has no entry.
FlatMap<ComponentTypeId, ModuleRegistrationStamp>& Owners()
{
    static FlatMap<ComponentTypeId, ModuleRegistrationStamp> owners;
    return owners;
}

void RecordOwner(ComponentTypeId typeId)
{
    if (const ModuleRegistrationStamp& active = GetActiveRegistrationModule(); active.IsSet())
        Owners().InsertOrAssign(typeId, active);
    else
        Owners().Erase(typeId);
}

// Drops the creators and the derivations of each load for which `isLeaving(stamp)` is true.
template <class Predicate>
void DropFunctions(Predicate isLeaving)
{
    Creators().EraseIf([&isLeaving](ComponentTypeId, const Creator& creator) { return isLeaving(creator.Owner); });
    Derivations().EraseIf([&isLeaving](ComponentTypeId, const Derivation& derive) { return isLeaving(derive.Owner); });
}

void DropType(ComponentTypeId typeId)
{
    Creators().Erase(typeId);
    DefaultBytesMap().Erase(typeId);
    Derivations().Erase(typeId);
    Owners().Erase(typeId);
}
} // namespace

void ComponentFactory::Register(ComponentTypeId typeId, CreateFn create)
{
    if (!create)
        return;
    Creators().InsertOrAssign(typeId, Creator{std::move(create), GetActiveRegistrationModule()});
}

void ComponentFactory::RegisterDefaultBytes(ComponentTypeId typeId, const void* defaultBytes, std::size_t size,
                                            bool addable)
{
    if (!defaultBytes || size == 0)
        return;

    // Default bytes with no owner are of the engine. A module that is the first to name such a type in a World records
    // them again. The engine keeps the type, so it stays when the module leaves.
    const bool isEngineType = DefaultBytesMap().Contains(typeId) && !Owners().Contains(typeId);
    const auto* first = static_cast<const std::uint8_t*>(defaultBytes);
    std::vector<std::uint8_t>& stored = DefaultBytesMap().GetOrInsert(typeId);
    stored.assign(first, first + size);
    if (!isEngineType)
        RecordOwner(typeId);

    // The creator copies the bytes; a reload registers it again with the new bytes.
    if (addable)
    {
        Creators().InsertOrAssign(typeId, Creator{[typeId, bytes = stored](World& world, EntityHandle entity) {
            return world.SetComponentBytesImmediate(entity, typeId, bytes.data(), bytes.size());
        }, isEngineType ? ModuleRegistrationStamp{} : GetActiveRegistrationModule()});
    }
}

bool ComponentFactory::GetDefaultBytes(ComponentTypeId typeId, std::vector<std::uint8_t>& out)
{
    const std::vector<std::uint8_t>* bytes = DefaultBytesMap().Find(typeId);
    if (!bytes)
        return false;
    out = *bytes;
    return true;
}

std::size_t ComponentFactory::GetDefaultByteSize(ComponentTypeId typeId)
{
    const std::vector<std::uint8_t>* bytes = DefaultBytesMap().Find(typeId);
    return bytes ? bytes->size() : 0;
}

void ComponentFactory::RegisterDerivedDefaults(ComponentTypeId typeId, DeriveDefaultsFn derive)
{
    if (!derive)
        return;
    Derivations().InsertOrAssign(typeId, Derivation{std::move(derive), GetActiveRegistrationModule()});
}

std::vector<ComponentTypeId> ComponentFactory::DefaultByteTypes()
{
    std::vector<ComponentTypeId> types;
    types.reserve(DefaultBytesMap().Size());
    for (const auto& [typeId, bytes] : DefaultBytesMap())
        types.push_back(typeId);
    return types;
}

bool ComponentFactory::Create(World& world, EntityHandle entity, ComponentTypeId typeId)
{
    if (const Derivation* derivation = Derivations().Find(typeId))
    {
        std::vector<std::uint8_t> bytes;
        if (GetDefaultBytes(typeId, bytes))
        {
            derivation->Call(world, entity, std::span<std::uint8_t>(bytes));
            return world.SetComponentBytesImmediate(entity, typeId, bytes.data(), bytes.size());
        }
    }

    if (const Creator* creator = Creators().Find(typeId))
        return creator->Call(world, entity);

    const std::vector<std::uint8_t>* bytes = DefaultBytesMap().Find(typeId);
    if (!bytes)
        return false;

    // The call gets the buffer's address: an insert into the map moves the vector, not its buffer.
    return world.SetComponentBytesImmediate(entity, typeId, bytes->data(), bytes->size());
}

bool ComponentFactory::Has(ComponentTypeId typeId)
{
    return Creators().Contains(typeId) || DefaultBytesMap().Contains(typeId);
}

std::vector<ComponentTypeId> ComponentFactory::RegisteredTypes()
{
    std::vector<ComponentTypeId> types;
    types.reserve(Creators().Size());
    for (const auto& [typeId, creator] : Creators())
        types.push_back(typeId);
    return types;
}

std::size_t ComponentFactory::PurgeModuleTypes(std::string_view moduleId, std::uint64_t generation)
{
    std::vector<ComponentTypeId> leaving;
    for (const auto& [typeId, owner] : Owners())
    {
        if (owner.Matches(moduleId, generation))
            leaving.push_back(typeId);
    }
    for (const ComponentTypeId typeId : leaving)
        DropType(typeId);
    // A module can have a creator or a derivation for a type that is not its own.
    DropFunctions([&](const ModuleRegistrationStamp& owner)
                  { return owner.IsSet() && owner.Matches(moduleId, generation); });
    return leaving.size();
}

void ComponentFactory::RetireSupersededModuleCreators(std::string_view moduleId, std::uint64_t currentGeneration)
{
    const ModuleRegistrationStamp current{std::string(moduleId), currentGeneration};
    DropFunctions([&current](const ModuleRegistrationStamp& owner) { return current.Supersedes(owner); });
}

void ComponentFactory::UnregisterForTests(ComponentTypeId typeId)
{
    DropType(typeId);
}

} // namespace ECS
} // namespace GameEngine
