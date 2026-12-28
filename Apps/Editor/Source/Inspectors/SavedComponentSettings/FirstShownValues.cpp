#include "Inspectors/SavedComponentSettings/FirstShownValues.h"

#include "ECS/Entity.h"

#include <utility>

namespace GameEngine::Editor
{

void FirstShownValues::Remember(const ECS::World& world, ECS::EntityHandle entity,
                                std::span<const ECS::ComponentTypeId> types, bool isEditing)
{
    const ECS::EntityHandleRun run = world.GetEntityHandleRun();
    if (isEditing && (m_WasInPlay || run != m_LastRun))
        m_Values.EraseIf([](const Key& key, const Values& values)
                         { return values.IsOfPlay || !ECS::World::IsEntityHandleRunLive(key.Run); });
    m_LastRun = run;
    m_WasInPlay = !isEditing;
    for (const ECS::ComponentTypeId type : types)
    {
        const Key key{run, entity, type};
        std::vector<std::uint8_t> bytes;
        if (!m_Values.Contains(key) && world.CaptureComponentBytes(entity, type, bytes))
            m_Values.InsertOrAssign(key, {ECS::CurrentLayoutRevision(), std::move(bytes), !isEditing});
    }
}

bool FirstShownValues::Find(const ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type,
                            std::vector<std::uint8_t>& outBytes, ECS::StoredRestoreLog* log) const
{
    outBytes.clear();
    const Values* values = m_Values.Find({world.GetEntityHandleRun(), entity, type});
    if (!values)
        return false;
    std::span<const std::uint8_t> bytes(values->Bytes);
    if (!ECS::StoredBytesInCurrentLayout(type, values->Layout, bytes, outBytes, log, {}))
        return false;
    if (outBytes.empty())
        outBytes.assign(bytes.begin(), bytes.end());
    return true;
}

} // namespace GameEngine::Editor
