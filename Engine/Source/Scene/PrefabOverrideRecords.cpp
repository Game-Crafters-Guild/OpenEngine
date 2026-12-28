#include "Scene/PrefabOverrideRecords.h"

#include "ECS/Entity.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <utility>

namespace GameEngine::Scene
{

namespace
{

std::string LineKeyOf(std::string_view component, std::string_view field)
{
    std::string key(component);
    return key.append(1, '.').append(field);
}

// The name of the component `token` of `entity` in a record.
std::string RecordedName(const ECS::World& world, ECS::EntityHandle entity, std::string_view token)
{
    const ISceneComponentSchema* schema = SceneSchemaRegistry::FindOnEntity(world, entity, token);
    std::string fullName;
    // The name of a hand-written schema never changes.
    if (schema && !SceneSchemaRegistry::FindForComponentType(schema->GetOwnedComponentType()))
        fullName = SceneSchemaRegistry::FullComponentName(schema->GetOwnedComponentType());
    return fullName.empty() ? std::string(token) : fullName;
}

// The key that a save writes now for the field of the record `recorded`.
std::string CurrentLineKey(const std::string& recorded)
{
    const std::size_t dot = recorded.find('.');
    const ISceneComponentSchema* schema = SceneSchemaRegistry::Find(std::string_view(recorded).substr(0, dot));
    return schema ? std::string(schema->GetComponentName()) + recorded.substr(dot) : recorded;
}

} // namespace

PrefabOverrideRecords& PrefabOverrideRecords::Get()
{
    static PrefabOverrideRecords s_Records;
    return s_Records;
}

bool PrefabOverrideRecords::Record(const ECS::World& world, ECS::EntityHandle entity, std::string_view component,
                                   std::string_view field)
{
    std::string key = LineKeyOf(RecordedName(world, entity, component), field);
    const std::string lineKey = CurrentLineKey(key);
    std::lock_guard lock(m_Mutex);
    std::vector<std::string>& keys = m_ByWorld.Of(world)[entity];
    if (std::any_of(keys.begin(), keys.end(), [&lineKey](const std::string& held)
                    { return EqualsIgnoreCase(CurrentLineKey(held), lineKey); }))
        return false;
    keys.push_back(std::move(key));
    return true;
}

bool PrefabOverrideRecords::Forget(const ECS::World& world, ECS::EntityHandle entity, std::string_view component,
                                   std::string_view field)
{
    // No name for a call that takes each record of the entity, so that it allocates nothing.
    const std::string key =
        component.empty() ? std::string() : CurrentLineKey(LineKeyOf(RecordedName(world, entity, component), field));
    std::lock_guard lock(m_Mutex);
    // Of makes an entry for a world that has none, and that needs memory.
    if (!m_ByWorld.Find(world))
        return false;
    KeysByEntity& records = m_ByWorld.Of(world);
    const auto it = records.find(entity);
    if (it == records.end())
        return false;
    if (component.empty())
    {
        records.erase(it);
        return true;
    }
    const std::size_t dropped =
        std::erase_if(it->second, [&key, &field](const std::string& recorded)
                      {
                          const std::string held = CurrentLineKey(recorded);
                          return field.empty() ? StartsWithIgnoreCase(held, key) : EqualsIgnoreCase(held, key);
                      });
    if (it->second.empty())
        records.erase(it);
    return dropped > 0;
}

void PrefabOverrideRecords::Copy(const ECS::World& world, ECS::EntityHandle from, ECS::EntityHandle to)
{
    std::lock_guard lock(m_Mutex);
    KeysByEntity& records = m_ByWorld.Of(world);
    const auto it = records.find(from);
    if (it == records.end())
    {
        records.erase(to);
        return;
    }
    std::vector<std::string> keys = it->second; // a copy: a new entry of the map makes `it` invalid
    records.insert_or_assign(to, std::move(keys));
}

std::vector<std::string> PrefabOverrideRecords::Find(const ECS::World& world, ECS::EntityHandle entity) const
{
    std::vector<std::string> keys;
    {
        std::lock_guard lock(m_Mutex);
        const KeysByEntity* records = m_ByWorld.Find(world);
        if (!records)
            return keys;
        const auto it = records->find(entity);
        if (it == records->end())
            return keys;
        keys = it->second;
    }
    for (std::string& key : keys)
        key = CurrentLineKey(key);
    return keys;
}

PrefabOverrideRecords::KeysByEntity PrefabOverrideRecords::All(const ECS::World& world) const
{
    std::lock_guard lock(m_Mutex);
    const KeysByEntity* records = m_ByWorld.Find(world);
    return records ? *records : KeysByEntity{};
}

void PrefabOverrideRecords::ReplaceAll(const ECS::World& world, KeysByEntity records)
{
    std::lock_guard lock(m_Mutex);
    m_ByWorld.Of(world) = std::move(records);
}

std::string_view PrefabOverrideRecords::LineKey(std::string_view line)
{
    const std::vector<std::string_view> fields = Split(line, '=');
    return fields.empty() ? std::string_view() : TrimWhitespaceView(fields.front());
}

bool PrefabOverrideRecords::HoldsLine(std::span<const std::string> keys, std::string_view line)
{
    if (keys.empty())
        return false;
    const std::string_view key = LineKey(line);
    return std::any_of(keys.begin(), keys.end(), [key](const std::string& held) { return EqualsIgnoreCase(held, key); });
}

} // namespace GameEngine::Scene
