#include "AIECS/AiRegistry.h"
#include "AIECS/Components/AiAgent.h"
#include "AiProgramAccess.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "Logger/Logger.h"
#include "Scene/AiSceneText.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine::AIECS
{
namespace
{

template <typename T>
bool ReadInteger(std::string_view value, T& out, std::string* outError)
{
    if (Scene::ParseIntegerToken(value, out) == Scene::IntegerTokenResult::Ok)
        return true;
    if (outError)
        *outError = "expected a whole number from 0 to " + std::to_string(std::numeric_limits<T>::max());
    return false;
}

bool ReadBool(std::string_view value, bool& out, std::string* outError)
{
    Scene::SceneValue parsed;
    if (!Scene::ParseValue(value, parsed, outError) || parsed.Kind != Scene::SceneValueKind::Bool)
    {
        if (outError)
            *outError = "expected true or false";
        return false;
    }
    out = parsed.BoolValue;
    return true;
}

// The program of either kind whose stable id the quoted GUID names, through the scene's asset resolver
// (AiProgramAccess::FindOrReserveProgram). An empty text gives no program.
bool ReadProgram(const Scene::SceneReadContext& ctx, std::string_view value, uint16& out, std::string* outError)
{
    std::string text;
    const bool quoted = Scene::ParseQuotedString(value, text);
    if (quoted && text.empty())
    {
        out = Components::AiAgent::kNoProgram;
        return true;
    }
    if (!quoted || !Scene::IsGuidText(text))
    {
        if (outError)
            *outError = "expected the quoted GUID of an AI program asset (.scribe or .aioptions), or \"\" for no program";
        return false;
    }
    const Scene::ISceneAssetResolver* resolver = ctx.Resolver;
    const auto currentGuid = [resolver](const GUID& guid) { return resolver ? resolver->ResolveGuid(guid) : guid; };
    const auto findType = [resolver](const GUID& guid, AssetType& outType)
    {
        std::filesystem::path path;
        return resolver && resolver->TryGetPathAndType(guid, path, outType);
    };
    std::string error;
    out = AiProgramAccess::FindOrReserveProgram(AiRegistry::Get(), GUID(text), currentGuid, findType, error);
    if (out != Components::AiAgent::kNoProgram)
        return true;
    if (outError)
        *outError = std::move(error);
    return false;
}

// The program of the saved active option. The AiStateTree lines keep the path of a state-tree program.
bool ReadPathProgram(const Scene::SceneReadContext& ctx, std::string_view value, uint16& out, std::string* outError)
{
    uint16 program = Components::AiAgent::kNoProgram;
    if (!ReadProgram(ctx, value, program, outError))
        return false;
    if (program != Components::AiAgent::kNoProgram && (program & Components::AiAgent::kStateTreeProgramBit) != 0)
    {
        if (outError)
            *outError = "the line names a state-tree program, and this line keeps the active option of a utility "
                        "program only. Delete the line: the AiStateTree lines keep the path of a state-tree program";
        return false;
    }
    out = program;
    return true;
}

bool ReadPath(std::string_view value, Components::AiAgent& agent, std::string* outError)
{
    Scene::SceneValue list;
    if (!Scene::ParseValue(value, list, outError))
        return false;
    const bool fits = list.Kind == Scene::SceneValueKind::Array && list.Items.size() <= Components::AiAgent::kMaxPathDepth;
    for (size_t level = 0; fits && level < list.Items.size(); ++level)
    {
        const Scene::SceneValue& item = list.Items[level];
        long long stateIndex = 0;
        if (!Scene::TryReadIntValue(item, stateIndex) || stateIndex < 0 || stateIndex >= Components::AiAgent::kNoState)
        {
            if (outError)
                *outError = "level " + std::to_string(level) + " of the active path is not a state index";
            return false;
        }
        agent.ActivePath[level] = static_cast<uint16>(stateIndex);
    }
    if (!fits)
    {
        if (outError)
            *outError = "expected a list of at most " + std::to_string(Components::AiAgent::kMaxPathDepth) + " state indices";
        return false;
    }
    for (size_t level = list.Items.size(); level < Components::AiAgent::kMaxPathDepth; ++level)
        agent.ActivePath[level] = Components::AiAgent::kNoState;
    agent.PathDepth = static_cast<uint8>(list.Items.size());
    return true;
}

// The group entity of the quoted scene id. An id that is not in the load gives no group.
bool ReadGroup(const Scene::SceneReadContext& ctx, std::string_view value, ECS::EntityHandle& out, std::string* outError)
{
    if (Scene::TryResolveEntityReference(ctx, value, out))
        return true;
    if (outError)
        *outError = "expected the quoted scene id of the group entity, or \"\" for no group";
    return false;
}

std::string FormatPath(const Components::AiAgent& agent)
{
    std::string text = "[";
    for (uint8 level = 0; level < agent.PathDepth; ++level)
        text += (level > 0 ? ", " : "") + std::to_string(agent.ActivePath[level]);
    return text + "]";
}

// The scene schema of AiAgent. Each program saves as its stable id; the active option of a utility program saves here,
// and the path of a state-tree program in the AiStateTree lines. The group saves as a reference to the group entity.
// The ticks are correct after a load when the save keeps the simulation tick (SceneWriteOptions::writeSimulationTick).
class AiAgentSceneSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "AiAgent"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<Components::AiAgent>();
    }

    // The group line names an entity.
    bool LinesFollowComponentBytes() const override { return false; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        const Components::AiAgent* agent = world.GetComponent<Components::AiAgent>(entity);
        if (agent == nullptr)
            return;
        const AiRegistry& registry = AiRegistry::Get();
        const GUID programId = registry.GetStableId(agent->Program);
        if (!programId.IsNull())
            outLines.push_back("AiAgent.program = " + Scene::FormatQuoted(programId.ToString()));
        else if (registry.FindProgram(agent->Program) != nullptr || registry.FindStateTree(agent->Program) != nullptr)
            ReportProgramWithNoStableId(agent->Program);
        else if (agent->Program == Components::AiAgent::kNoProgram && ctx.WriteEveryField)
            outLines.push_back("AiAgent.program = \"\"");
        const AiProgram* pathProgram = registry.FindProgram(agent->PathProgram);
        if (pathProgram != nullptr && !pathProgram->StableId.IsNull())
            outLines.push_back("AiAgent.pathProgram = " + Scene::FormatQuoted(pathProgram->StableId.ToString()));
        else if (agent->PathProgram == Components::AiAgent::kNoProgram && ctx.WriteEveryField)
            outLines.push_back("AiAgent.pathProgram = \"\"");
        outLines.push_back("AiAgent.cadence = " + std::to_string(agent->Cadence));
        outLines.push_back("AiAgent.nextTick = " + std::to_string(agent->NextTick));
        outLines.push_back("AiAgent.enteredTick = " + std::to_string(agent->EnteredTick));
        outLines.push_back("AiAgent.activeScore = " + Scene::FormatFloat(agent->ActiveScore));
        outLines.push_back("AiAgent.drawSeed = " + std::to_string(agent->DrawSeed));
        if (registry.FindStateTree(agent->PathProgram) == nullptr)
            outLines.push_back("AiAgent.activePath = " + FormatPath(*agent));
        outLines.push_back(std::string("AiAgent.scheduled = ") + (agent->Scheduled ? "true" : "false"));
        outLines.push_back(std::string("AiAgent.decideWithGroup = ") + (agent->DecideWithGroup ? "true" : "false"));
        if (std::string group = Scene::FormatEntityFieldForSave(ctx, agent->Group); !group.empty())
            outLines.push_back("AiAgent.group = " + group);
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        Components::AiAgent agent{};
        Scene::CopyStoredComponent(agent, world.GetComponent<Components::AiAgent>(entity));
        bool read = true;
        if (property == "program")
            read = ReadProgram(ctx, value, agent.Program, outError);
        else if (property == "pathprogram")
            read = ReadPathProgram(ctx, value, agent.PathProgram, outError);
        else if (property == "cadence")
            read = ReadInteger(value, agent.Cadence, outError);
        else if (property == "nexttick")
            read = ReadInteger(value, agent.NextTick, outError);
        else if (property == "enteredtick")
            read = ReadInteger(value, agent.EnteredTick, outError);
        else if (property == "activescore")
            read = Scene::ParseFloat(value, agent.ActiveScore, outError);
        else if (property == "drawseed")
            read = ReadInteger(value, agent.DrawSeed, outError);
        else if (property == "activepath")
            read = ReadPath(value, agent, outError);
        else if (property == "group")
            read = ReadGroup(ctx, value, agent.Group, outError);
        else if (property == "scheduled")
        {
            bool scheduled = false;
            read = ReadBool(value, scheduled, outError);
            agent.Scheduled = scheduled;
        }
        else if (property == "decidewithgroup")
        {
            bool decideWithGroup = false;
            read = ReadBool(value, decideWithGroup, outError);
            agent.DecideWithGroup = decideWithGroup;
        }
        else
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        if (!read)
            return false;
        AiProgramAccess::KeepPathInProgram(AiRegistry::Get(), entity, agent);
        if (Components::AiAgent* existing = world.GetComponentForWrite<Components::AiAgent>(entity))
            *existing = agent;
        else
            world.AddComponentImmediate(entity, agent);
        return true;
    }

    bool AddDefault(ECS::World& world, ECS::EntityHandle entity, std::string*) const override
    {
        if (world.GetComponent<Components::AiAgent>(entity) == nullptr)
            world.AddComponentImmediate(entity, Components::AiAgent{});
        return true;
    }

    bool Remove(ECS::World& world, ECS::EntityHandle entity) const override
    {
        world.RemoveComponentImmediate<Components::AiAgent>(entity);
        return true;
    }

  private:
    // Logs one warning for each program that a save cannot name.
    void ReportProgramWithNoStableId(uint16 program) const
    {
        std::scoped_lock lock(m_ReportedMutex);
        if (std::find(m_ReportedPrograms.begin(), m_ReportedPrograms.end(), program) != m_ReportedPrograms.end())
            return;
        m_ReportedPrograms.push_back(program);
        Logger::Log::Warning("AiAgent scene save: program {} has no stable id, so the save does not keep it, and its "
                             "agents do not decide after a load. Compile the program from its asset (a .aioptions or "
                             ".scribe file), or give a program that you build in code a fixed GUID in its StableId "
                             "before you add it to the registry.",
                             program);
    }

    mutable std::mutex m_ReportedMutex;
    mutable std::vector<uint16> m_ReportedPrograms;
};

// A copy or a clone names the copied group only when Group is in the type's field table. The table has a row for every
// byte, hidden from the Inspector, because a comparison of two agents reads the rows and nothing else. The ids of the two
// programs and the byte of the bit-fields have row names of their own: a file writes something else for them.
constexpr ECS::FieldInfo kCopiedFields[] = {
    {"NextTick", offsetof(Components::AiAgent, NextTick), sizeof(Components::AiAgent::NextTick),
     ECS::FieldTypeId::UInt32, 0, ECS::FieldFlags::Hidden},
    {"EnteredTick", offsetof(Components::AiAgent, EnteredTick), sizeof(Components::AiAgent::EnteredTick),
     ECS::FieldTypeId::UInt32, 0, ECS::FieldFlags::Hidden},
    {"ActiveScore", offsetof(Components::AiAgent, ActiveScore), sizeof(Components::AiAgent::ActiveScore),
     ECS::FieldTypeId::Float, 0, ECS::FieldFlags::Hidden},
    {"DrawSeed", offsetof(Components::AiAgent, DrawSeed), sizeof(Components::AiAgent::DrawSeed),
     ECS::FieldTypeId::UInt32, 0, ECS::FieldFlags::Hidden},
    {"ProgramId", offsetof(Components::AiAgent, Program), sizeof(Components::AiAgent::Program),
     ECS::FieldTypeId::UInt16, 0, ECS::FieldFlags::Hidden},
    {"Cadence", offsetof(Components::AiAgent, Cadence), sizeof(Components::AiAgent::Cadence), ECS::FieldTypeId::UInt16,
     0, ECS::FieldFlags::Hidden},
    {"ActivePath", offsetof(Components::AiAgent, ActivePath), sizeof(Components::AiAgent::ActivePath),
     ECS::FieldTypeId::UInt16, 0, ECS::FieldFlags::Hidden},
    {"PathDepth", offsetof(Components::AiAgent, PathDepth), sizeof(Components::AiAgent::PathDepth),
     ECS::FieldTypeId::UInt8, 0, ECS::FieldFlags::Hidden},
    {"DecisionFlags", offsetof(Components::AiAgent, PathDepth) + 1, 1, ECS::FieldTypeId::UInt8, 0,
     ECS::FieldFlags::Hidden},
    {"PathProgramId", offsetof(Components::AiAgent, PathProgram), sizeof(Components::AiAgent::PathProgram),
     ECS::FieldTypeId::UInt16, 0, ECS::FieldFlags::Hidden},
    {"Group", offsetof(Components::AiAgent, Group), sizeof(Components::AiAgent::Group), ECS::FieldTypeId::EntityHandle,
     0, ECS::FieldFlags::Hidden},
};

constexpr bool RowsHoldEveryByte()
{
    size_t end = 0;
    for (const ECS::FieldInfo& field : kCopiedFields)
    {
        if (field.Offset != end)
            return false;
        end += field.Size;
    }
    return end == sizeof(Components::AiAgent);
}
static_assert(RowsHoldEveryByte(), "kCopiedFields has a row for each field of AiAgent, in the order of the struct");

bool RegisterCopiedFields()
{
    ECS::ComponentFieldRegistry::Register(ECS::GetComponentTypeId<Components::AiAgent>(), kCopiedFields);
    return true;
}

[[maybe_unused]] const bool kCopiedFieldsRegistered = RegisterCopiedFields();

} // namespace

GE_REGISTER_SCENE_SCHEMA(AiAgentSceneSchema)

} // namespace GameEngine::AIECS
