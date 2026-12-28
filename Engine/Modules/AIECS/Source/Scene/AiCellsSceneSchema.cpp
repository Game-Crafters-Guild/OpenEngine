#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCells.h"
#include "AIECS/Components/AiCells/AiCellsLarge.h"
#include "AIECS/Components/AiCells/AiCellsMedium.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "ECS/ECSTemplates.h"
#include "Logger/Logger.h"
#include "Scene/AiSceneText.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"

#include <algorithm>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::AIECS
{
namespace
{

// The cells of the agent's program, of either kind, that hold entities; empty when the entity has no program.
std::span<const uint16> FindEntityCells(const ECS::World& world, ECS::EntityHandle entity)
{
    const Components::AiAgent* agent = world.GetComponent<Components::AiAgent>(entity);
    if (agent == nullptr)
        return {};
    const AiRegistry& registry = AiRegistry::Get();
    if (const AiProgram* program = registry.FindProgram(agent->Program))
        return program->EntityCells;
    if (const AiStateTreeProgram* program = registry.FindStateTree(agent->Program))
        return program->EntityCells;
    return {};
}

// True when the pair from `first` is not (0, 0) and no entity handle can hold it, for example a whole
// handle id that game code wrote into one cell.
bool HoldsNoHandle(std::span<const uint32> cells, uint16 first)
{
    return (cells[first] != 0 || cells[first + 1u] != 0) && !ReadEntityCells(cells, first).IsValid();
}

// The scene schema of one cell class: "<Class>.values = [...]". The two cells from each cell in the
// program's entity cells (AiProgram::EntityCells, AiStateTreeProgram::EntityCells) save as one entity reference; the
// other cells save as numbers.
template <typename Cells>
class AiCellsSceneSchema : public Scene::ISceneComponentSchema
{
  public:
    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<Cells>(); }

    // The lines read the entity's AiAgent, and a cell can name an entity.
    bool LinesFollowComponentBytes() const override { return false; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const Cells* cells = world.GetComponent<Cells>(entity);
        if (cells == nullptr)
            return;
        const std::span<const uint16> entityCells = FindEntityCells(world, entity);
        for (const uint16 cell : entityCells)
        {
            if (cell + 1u < cells->Values.size() && HoldsNoHandle(cells->Values, cell))
                ReportPairWithNoHandle(ctx, entity, world.GetComponent<Components::AiAgent>(entity)->Program, cell);
        }
        outLines.push_back(std::string(GetComponentName()) + ".values = " +
                           FormatAiValues(ctx, cells->Values, entityCells));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        if (property != "values")
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        std::vector<uint32> values;
        if (!ReadAiValues(ctx, value, Cells::kCount, values, outError))
            return false;
        Cells cells{};
        std::copy(values.begin(), values.end(), cells.Values.begin());
        if (Cells* existing = world.GetComponentForWrite<Cells>(entity))
            *existing = cells;
        else
            world.AddComponentImmediate(entity, cells);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        if (world.GetComponent<Cells>(entity) == nullptr)
            world.AddComponentImmediate(entity, Cells{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Cells>(entity);
        return true;
    }

  private:
    // Logs one warning for each program and cell whose pair the save cannot write as an entity. The warning
    // names the first agent of the program that the save finds with such a pair.
    void ReportPairWithNoHandle(const Scene::SceneWriteContext& ctx, ECS::EntityHandle entity, uint16 program,
                                uint16 cell) const
    {
        const std::pair<uint16, uint16> reported{program, cell};
        {
            std::scoped_lock lock(m_ReportedMutex);
            if (std::find(m_ReportedCells.begin(), m_ReportedCells.end(), reported) != m_ReportedCells.end())
                return;
            m_ReportedCells.push_back(reported);
        }
        Logger::Log::Warning("{} scene save: entity cell {} of program {} holds a pair that no entity handle can hold "
                             "on agent {}, so the save writes no entity for cells {} and {}. Write the entity with "
                             "AIECS::WriteEntityCells; the cell after it belongs to the entity. This warning shows "
                             "once for each program and cell.",
                             GetComponentName(), cell, program, Scene::FormatEntityReferenceForSave(ctx, entity), cell,
                             cell + 1);
    }

    mutable std::mutex m_ReportedMutex;
    mutable std::vector<std::pair<uint16, uint16>> m_ReportedCells;
};

class AiCellsSmallSceneSchema final : public AiCellsSceneSchema<Components::AiCellsSmall>
{
  public:
    std::string_view GetComponentName() const override { return "AiCellsSmall"; }
};

class AiCellsMediumSceneSchema final : public AiCellsSceneSchema<Components::AiCellsMedium>
{
  public:
    std::string_view GetComponentName() const override { return "AiCellsMedium"; }
};

class AiCellsLargeSceneSchema final : public AiCellsSceneSchema<Components::AiCellsLarge>
{
  public:
    std::string_view GetComponentName() const override { return "AiCellsLarge"; }
};

} // namespace

GE_REGISTER_SCENE_SCHEMA(AiCellsSmallSceneSchema)
GE_REGISTER_SCENE_SCHEMA(AiCellsMediumSceneSchema)
GE_REGISTER_SCENE_SCHEMA(AiCellsLargeSceneSchema)

} // namespace GameEngine::AIECS
