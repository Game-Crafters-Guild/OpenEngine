#include "Inspectors/SavedComponentSettings/UnreadTexts.h"

#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Types/StringUtils.h"

#include <utility>

namespace GameEngine::Editor
{

UnreadTexts::UnreadTexts(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId)
    : m_World(world), m_Entity(entity)
{
    for (ECS::PreservedField& line : ECS::CaptureKeptLines(world, entity, typeId))
    {
        if (line.AwaitsField)
            continue;
        if (Scene::IsKeptValueReplaced(world, entity, line))
            (void)world.GetUnresolvedComponents().DiscardField(entity, typeId, line.Field);
        else
            m_Lines.push_back(std::move(line));
    }
}

void UnreadTexts::EndReplaced(std::vector<std::string>& outEnded)
{
    for (const ECS::PreservedField& line : m_Lines)
        if (Scene::IsKeptValueReplaced(m_World, m_Entity, line))
            End(line, outEnded);
}

void UnreadTexts::EndSaved(const Scene::ISceneComponentSchema& schema, std::vector<std::string>& outEnded)
{
    for (const ECS::PreservedField& line : m_Lines)
        if (schema.IsSavedInSettings(m_World, m_Entity, ToLowerAscii(line.Field)))
            End(line, outEnded);
}

void UnreadTexts::End(const ECS::PreservedField& line, std::vector<std::string>& outEnded)
{
    (void)m_World.GetUnresolvedComponents().DiscardField(m_Entity, line.TypeId, line.Field);
    outEnded.push_back(line.Component + "." + line.Field + " = " + line.RawText);
}

std::string UnreadTexts::Notice(std::span<const std::string> ended)
{
    if (ended.empty())
        return {};
    return "The new values replace text that this build could not read: " + Join(ended, ", ") + ". Undo to get it back.";
}

} // namespace GameEngine::Editor
