#include "Editor/Entities/EntityDisplayName.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

namespace GameEngine::Editor
{
namespace
{
// The name after its last "::" or "." as words: "GameEngine::Components::AnimatedSprite2D" is "Animated Sprite 2D".
std::string UnqualifiedNameAsWords(std::string_view typeName)
{
    return IdentifierToWords(UnqualifiedName(typeName));
}
} // namespace

std::string EntityDisplayName(const ECS::World& world, ECS::EntityHandle entity)
{
    if (const auto* name = world.GetComponent<Components::Name>(entity); name && !name->View().empty())
        return std::string(name->View());
    if (const ECS::Archetype* archetype = world.GetEntityArchetype(entity))
    {
        const EditorComponentTraitsRegistry& traits = EditorComponentTraitsRegistry::Get();
        std::string untitled = traits.UntitledNameOf(archetype->GetSignature().GetComponents());
        if (!untitled.empty())
            return untitled;
    }
    return EntityIdLabel(entity);
}

std::vector<ECS::EntityHandle> EntitySubtreeRoots(const ECS::World& world, std::span<const ECS::EntityHandle> entities)
{
    FlatSet<ECS::EntityHandle> members;
    for (const ECS::EntityHandle entity : entities)
        members.Insert(entity);
    std::vector<ECS::EntityHandle> roots;
    for (const ECS::EntityHandle entity : entities)
    {
        bool ancestorIsMember = false;
        ECS::EntityHandle walk = entity;
        for (std::size_t step = 0; step < Components::kMaxHierarchyDepth && !ancestorIsMember; ++step)
        {
            const auto* parent = world.GetComponent<Components::Parent>(walk);
            if (!parent || !parent->Entity.IsValid() || !world.IsValid(parent->Entity))
                break;
            ancestorIsMember = members.Contains(parent->Entity);
            walk = parent->Entity;
        }
        if (!ancestorIsMember)
            roots.push_back(entity);
    }
    return roots;
}

std::vector<std::string> EntityRootDisplayNames(const ECS::World& world, std::span<const ECS::EntityHandle> entities)
{
    std::vector<std::string> names;
    for (const ECS::EntityHandle root : EntitySubtreeRoots(world, entities))
        names.push_back(EntityDisplayName(world, root));
    return names;
}

std::string EntityIdLabel(ECS::EntityHandle entity)
{
    return std::string(kEntityIdLabelPrefix) + entity.ToString();
}

std::string ComponentNameInFileAsWords(std::string_view nameInFile)
{
    std::string words = UnqualifiedNameAsWords(nameInFile);
    const std::size_t scope = nameInFile.rfind("::");
    // The full name of a component in no namespace is "::Health".
    if (scope != std::string_view::npos && scope != 0)
        words += " (" + std::string(nameInFile.substr(0, scope)) + ")";
    return words;
}

std::string ComponentTypeAsWords(ECS::ComponentTypeId typeId)
{
    if (const std::string_view nameInFile = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(typeId);
        nameInFile.find("::") != std::string_view::npos)
        return ComponentNameInFileAsWords(nameInFile);
    // The name of a field table is the same on every compiler, and so is the type name of a handler.
    if (const std::string_view canonical = ECS::ComponentFieldRegistry::GetCanonicalName(typeId); !canonical.empty())
        return UnqualifiedNameAsWords(canonical);
    if (const ECS::IComponentHandler* handler = ECS::ComponentRegistry::GetHandler(typeId))
        return UnqualifiedNameAsWords(handler->GetTypeName());
    if (const ECS::ComponentRegistry::ComponentInfo* purged = ECS::ComponentRegistry::GetPurgedComponentInfo(typeId))
        return UnqualifiedNameAsWords(purged->Name);
    return {};
}

} // namespace GameEngine::Editor
