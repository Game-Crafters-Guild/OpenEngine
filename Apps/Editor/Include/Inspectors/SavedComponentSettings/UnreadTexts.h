#pragma once

#include "ECS/ECS.h"
#include "ECS/UnresolvedComponentStore.h"

#include <span>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
class ISceneComponentSchema;
}

namespace GameEngine::Editor
{

/// The texts of one component that a load could not read, for a step that writes the component's values. A save writes a
/// text back while its field keeps the value that it had at the load. Make this in the step, before the write: then the
/// undo brings back each text that the step ends.
class UnreadTexts
{
public:
    /// Drops the text of a field that has another value already, so that the write cannot bring the text back.
    UnreadTexts(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId);

    /// Ends the texts of the fields that the write gave another value. `outEnded` gets "Component.Field = text" of each.
    void EndReplaced(std::vector<std::string>& outEnded);
    /// Ends the text of each field that settings save, whatever its value is.
    void EndSaved(const Scene::ISceneComponentSchema& schema, std::vector<std::string>& outEnded);

    /// What the user reads about the `ended` texts. Empty for none.
    static std::string Notice(std::span<const std::string> ended);

private:
    void End(const ECS::PreservedField& line, std::vector<std::string>& outEnded);

    ECS::World& m_World;
    ECS::EntityHandle m_Entity;
    std::vector<ECS::PreservedField> m_Lines;
};

} // namespace GameEngine::Editor
