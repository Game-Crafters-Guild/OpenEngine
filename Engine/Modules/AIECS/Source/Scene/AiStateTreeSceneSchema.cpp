#include "AI/StateTree/StateTreeState.h"
#include "AIECS/AiRegistry.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiStateTree.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"
#include "StateTree/Save/AiSavedStatePath.h"
#include "StateTree/Save/AiStatePathRestorer.h"

#include <array>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::AIECS
{
namespace
{

constexpr std::array<std::pair<std::string_view, AI::StateTreeTaskStatus>, 3> kResults{{
    {"running", AI::StateTreeTaskStatus::Running},
    {"succeeded", AI::StateTreeTaskStatus::Succeeded},
    {"failed", AI::StateTreeTaskStatus::Failed},
}};
constexpr size_t kFrameFields = 6;

std::string_view ResultKeyword(AI::StateTreeTaskStatus result)
{
    for (const auto& [keyword, value] : kResults)
    {
        if (value == result)
            return keyword;
    }
    return kResults[0].first;
}

// The agent's saved path: the one a load holds until its restore, else the path of the running program. False when
// the agent has no state-tree path to save.
bool FindSavedPath(const ECS::World& world, ECS::EntityHandle entity, Components::AiSavedStatePath& out)
{
    if (const Components::AiSavedStatePath* loaded = world.GetComponent<Components::AiSavedStatePath>(entity))
    {
        out = *loaded;
        return true;
    }
    const Components::AiAgent* agent = world.GetComponent<Components::AiAgent>(entity);
    const Components::AiStateTree* tree = world.GetComponent<Components::AiStateTree>(entity);
    if (agent == nullptr || tree == nullptr || agent->PathProgram != agent->Program)
        return false;
    const AiRegistry& registry = AiRegistry::Get();
    const AiStateTreeProgram* program = registry.FindStateTree(agent->Program);
    const AI::StateTreeState& state = tree->State;
    if (program == nullptr || !registry.IsProgramRunnable(agent->Program) ||
        (state.Depth == 0 && state.Result == AI::StateTreeTaskStatus::Running))
        return false;
    const std::span<const AI::StateTreeProgram::State> states = program->Program.GetStates();
    for (uint8 depth = 0; depth < state.Depth; ++depth)
    {
        const AI::StateTreeState::Frame& frame = state.Path[depth];
        if (frame.State >= states.size())
            return false;
        out.Path[depth] = {.StateId = states[frame.State].StableId,
                           .TaskListKey = AiStatePathRestorer::TaskListKey(registry, *program, frame.State),
                           .EnteredTick = frame.EnteredTick,
                           .DoneTasks = frame.DoneTasks,
                           .TaskCursor = frame.TaskCursor,
                           .RepeatsLeft = frame.RepeatsLeft};
    }
    out.Depth = state.Depth;
    out.Result = state.Result;
    out.LastStepTick = tree->LastStepTick;
    out.CooldownLayoutKey = AiStatePathRestorer::CooldownLayoutKey(*program);
    out.CooldownSlots = program->Program.GetCooldownSlotCount();
    out.HasCooldownLayout = true;
    return true;
}

std::string FormatPath(const Components::AiSavedStatePath& saved)
{
    std::string text = "[";
    for (uint8 depth = 0; depth < saved.Depth; ++depth)
    {
        const Components::AiSavedStatePath::Frame& frame = saved.Path[depth];
        text += (depth > 0 ? ", (" : "(") + std::to_string(frame.StateId) + ", " + std::to_string(frame.TaskListKey) +
                ", " + std::to_string(frame.EnteredTick) + ", " + std::to_string(frame.TaskCursor) + ", " +
                std::to_string(frame.DoneTasks) + ", " + std::to_string(frame.RepeatsLeft) + ")";
    }
    return text + "]";
}

// Reads one whole number of a frame in [0, maximum].
bool ReadField(const Scene::SceneValue& item, uint32 maximum, uint32& out)
{
    long long value = 0;
    if (!Scene::TryReadIntValue(item, value) || value < 0 || value > maximum)
        return false;
    out = static_cast<uint32>(value);
    return true;
}

bool ReadPath(std::string_view value, Components::AiSavedStatePath& saved, std::string* outError)
{
    Scene::SceneValue list;
    if (!Scene::ParseValue(value, list, outError))
        return false;
    const bool fits = list.Kind == Scene::SceneValueKind::Array && list.Items.size() <= saved.Path.size();
    for (size_t depth = 0; fits && depth < list.Items.size(); ++depth)
    {
        const Scene::SceneValue& tuple = list.Items[depth];
        std::array<uint32, kFrameFields> fields{};
        constexpr uint32 kMax = std::numeric_limits<uint32>::max();
        constexpr std::array<uint32, kFrameFields> kMaxima{kMax, kMax, kMax, AI::StateTreeProgram::kMaxTasksPerState,
                                                           kMax, std::numeric_limits<uint16>::max()};
        bool read = tuple.Kind == Scene::SceneValueKind::Tuple && tuple.Items.size() == kFrameFields;
        for (size_t field = 0; read && field < kFrameFields; ++field)
            read = ReadField(tuple.Items[field], kMaxima[field], fields[field]);
        if (!read)
        {
            if (outError)
                *outError = "level " + std::to_string(depth) + " of the path is not (state id, task key, entered tick, "
                            "task cursor, done tasks, repeats left) in whole numbers";
            return false;
        }
        saved.Path[depth] = {.StateId = fields[0],
                             .TaskListKey = fields[1],
                             .EnteredTick = fields[2],
                             .DoneTasks = fields[4],
                             .TaskCursor = static_cast<uint16>(fields[3]),
                             .RepeatsLeft = static_cast<uint16>(fields[5])};
    }
    if (!fits)
    {
        if (outError)
            *outError = "expected a list of at most " + std::to_string(saved.Path.size()) + " states";
        return false;
    }
    saved.Depth = static_cast<uint8>(list.Items.size());
    return true;
}

// Reads "(slot count, layout key)" of the program's cooldowns.
bool ReadCooldowns(std::string_view value, Components::AiSavedStatePath& saved, std::string* outError)
{
    Scene::SceneValue tuple;
    if (!Scene::ParseValue(value, tuple, outError))
        return false;
    uint32 slots = 0;
    uint32 key = 0;
    if (tuple.Kind != Scene::SceneValueKind::Tuple || tuple.Items.size() != 2 ||
        !ReadField(tuple.Items[0], std::numeric_limits<uint16>::max(), slots) ||
        !ReadField(tuple.Items[1], std::numeric_limits<uint32>::max(), key))
    {
        if (outError)
            *outError = "expected (cooldown slot count, cooldown layout key) in whole numbers";
        return false;
    }
    saved.CooldownSlots = static_cast<uint16>(slots);
    saved.CooldownLayoutKey = key;
    saved.HasCooldownLayout = true;
    return true;
}

bool ReadResult(std::string_view value, AI::StateTreeTaskStatus& out, std::string* outError)
{
    std::string keyword;
    if (Scene::ParseQuotedString(value, keyword))
    {
        for (const auto& [name, result] : kResults)
        {
            if (name == keyword)
            {
                out = result;
                return true;
            }
        }
    }
    if (outError)
        *outError = "expected \"running\", \"succeeded\" or \"failed\"";
    return false;
}

// The scene schema of a state-tree agent's run state: the active path with each state's stable id, the result, the
// AI tick of the last step and the cooldown layout. A load keeps it in AiSavedStatePath until AiTickSystem restores it.
class AiStateTreeSceneSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "AiStateTree"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::AiStateTree>();
    }

    // The run state comes from other components of the entity.
    bool LinesFollowComponentBytes() const override { return false; }

    // Before the first AI tick after a load, and as long as the program does not load, the agent holds its loaded path
    // and no AiStateTree.
    std::span<const ECS::ComponentTypeId> GetOtherSourceTypes() const override
    {
        static const std::array<ECS::ComponentTypeId, 1> types{ECS::GetComponentTypeId<Components::AiSavedStatePath>()};
        return types;
    }

    // Serialize writes the run state only when its context is a game save. IsPresent reads no context, so it counts
    // the component absent.
    bool IsSavedState(const ECS::World&, ECS::EntityHandle) const override { return false; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        // Run state belongs to a game save: an authored scene starts its movers at the root.
        Components::AiSavedStatePath saved;
        if (!ctx.IsGameSave || !FindSavedPath(world, entity, saved))
            return;
        outLines.push_back("AiStateTree.path = " + FormatPath(saved));
        outLines.push_back("AiStateTree.result = " + Scene::FormatQuoted(ResultKeyword(saved.Result)));
        outLines.push_back("AiStateTree.lastStepTick = " + std::to_string(saved.LastStepTick));
        if (saved.HasCooldownLayout)
            outLines.push_back("AiStateTree.cooldowns = (" + std::to_string(saved.CooldownSlots) + ", " +
                               std::to_string(saved.CooldownLayoutKey) + ")");
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        Components::AiSavedStatePath saved{};
        Scene::CopyStoredComponent(saved, world.GetComponent<Components::AiSavedStatePath>(entity));
        bool read = true;
        if (property == "path")
            read = ReadPath(value, saved, outError);
        else if (property == "result")
            read = ReadResult(value, saved.Result, outError);
        else if (property == "laststeptick")
            read = Scene::ParseInteger(value, saved.LastStepTick, outError);
        else if (property == "cooldowns")
            read = ReadCooldowns(value, saved, outError);
        else
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        if (!read)
            return false;
        if (Components::AiSavedStatePath* existing = world.GetComponentForWrite<Components::AiSavedStatePath>(entity))
            *existing = saved;
        else
            world.AddComponentImmediate(entity, saved);
        return true;
    }

    // A block with no line holds no path: AiTickSystem gives the agent its AiStateTree.
    bool AddDefault(ECS::World&, ECS::EntityHandle, std::string*) const override { return true; }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::AiSavedStatePath>(entity);
        return true;
    }
};

} // namespace

GE_REGISTER_SCENE_SCHEMA(AiStateTreeSceneSchema)

} // namespace GameEngine::AIECS
