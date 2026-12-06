#include "ECS/Component/ComponentFactory.h"

#include "ECS/ECSTemplates.h"  // complete World — RegisterDefaultBytes's creator calls World::SetComponentBytesImmediate
#include "Types/FlatMap.h"

#include <cstdint>

namespace GameEngine {
namespace ECS {

namespace {
FlatMap<ComponentTypeId, ComponentFactory::CreateFn>& Creators()
{
    static FlatMap<ComponentTypeId, ComponentFactory::CreateFn> creators;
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
FlatMap<ComponentTypeId, ComponentFactory::DeriveDefaultsFn>& Derivations()
{
    static FlatMap<ComponentTypeId, ComponentFactory::DeriveDefaultsFn> derivations;
    return derivations;
}
} // namespace

void ComponentFactory::Register(ComponentTypeId typeId, CreateFn create)
{
    if (create)
        Creators().InsertOrAssign(typeId, std::move(create));
}

void ComponentFactory::RegisterDefaultBytes(ComponentTypeId typeId, const void* defaultBytes, std::size_t size,
                                            bool addable)
{
    if (!defaultBytes || size == 0)
        return;

    const auto* first = static_cast<const std::uint8_t*>(defaultBytes);
    std::vector<std::uint8_t>& stored = DefaultBytesMap().GetOrInsert(typeId);
    stored.assign(first, first + size);

    // The creator copies the bytes; a reload registers it again with the new bytes.
    if (addable)
    {
        Creators().InsertOrAssign(typeId, [typeId, bytes = stored](World& world, EntityHandle entity) {
            return world.SetComponentBytesImmediate(entity, typeId, bytes.data(), bytes.size());
        });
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
    if (derive)
        Derivations().InsertOrAssign(typeId, std::move(derive));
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
    if (const DeriveDefaultsFn* derivation = Derivations().Find(typeId))
    {
        std::vector<std::uint8_t> bytes;
        if (GetDefaultBytes(typeId, bytes))
        {
            (*derivation)(world, entity, std::span<std::uint8_t>(bytes));
            return world.SetComponentBytesImmediate(entity, typeId, bytes.data(), bytes.size());
        }
    }

    const CreateFn* create = Creators().Find(typeId);
    if (create && *create)
        return (*create)(world, entity);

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
    for (const auto& [typeId, fn] : Creators())
        types.push_back(typeId);
    return types;
}

void ComponentFactory::UnregisterForTests(ComponentTypeId typeId)
{
    Creators().Erase(typeId);
    DefaultBytesMap().Erase(typeId);
    Derivations().Erase(typeId);
}

} // namespace ECS
} // namespace GameEngine
