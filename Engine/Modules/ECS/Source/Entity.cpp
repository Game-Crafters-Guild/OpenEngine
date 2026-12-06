#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"  // For unified auto-registration template implementations
#include "Logger/Logger.h"
#include "Types/ParseNumber.h"

namespace GameEngine {
namespace ECS {

namespace {

// One part of the text form as ToString() writes it: decimal digits with no leading zero.
std::optional<uint64> ParseHandlePart(std::string_view part) {
    if (part.size() > 1 && part.front() == '0')
        return std::nullopt;
    return ParseUnsigned(part);
}

} // namespace

std::string EntityHandle::ToString() const {
    return std::to_string(Index) + ":" + std::to_string(Version);
}

std::optional<EntityHandle> EntityHandle::Parse(std::string_view text) {
    const size_t colon = text.find(':');
    if (colon == std::string_view::npos)
        return std::nullopt;
    const std::optional<uint64> parsedIndex = ParseHandlePart(text.substr(0, colon));
    const std::optional<uint64> parsedVersion = ParseHandlePart(text.substr(colon + 1));
    if (!parsedIndex || !parsedVersion || *parsedIndex >= kMaxEntities || *parsedVersion > kMaxEntityVersion)
        return std::nullopt;
    // Version 0 names no entity, and its one text is the text of EntityHandle{}.
    if (*parsedVersion == 0 && *parsedIndex != 0)
        return std::nullopt;
    return EntityHandle(static_cast<EntityIndex>(*parsedIndex), static_cast<EntityVersion>(*parsedVersion));
}

// Entity implementation
void Entity::Destroy() {
    m_World->DestroyEntity(m_Handle);
    m_Handle = EntityHandle(); // Invalidate
}

Entity Entity::Clone() const {
    EntityHandle newHandle = m_World->CloneEntity(m_Handle);
    return Entity(m_World, newHandle);
}

bool Entity::IsValid() const {
    return m_World->IsValid(m_Handle);
}

Entity& Entity::SetEnabled(bool enabled) {
    m_World->SetEntityEnabledImmediate(m_Handle, enabled);
    return *this;
}

bool Entity::IsEnabled() const {
    return !Has<Disabled>();
}

bool Entity::IsEnabledInHierarchy() const {
    return !Has<Disabled>() && !Has<DisabledInHierarchy>();
}

// Template method implementations moved to Entity.h for automatic instantiation
// No explicit instantiations needed - templates will be instantiated automatically
// when used with any type that satisfies the Component concept

} // namespace ECS
} // namespace GameEngine
