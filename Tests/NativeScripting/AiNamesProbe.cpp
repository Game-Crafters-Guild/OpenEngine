// A user module that registers AI names with the GameSDK macros. The GE_PROBE_DROPPED build stands in for a
// newer version of the module's code that registers only the condition.
#include "GameSDK/AiNames.h"
#include "NativeScripting/NativeScriptingABI.h"

#include <algorithm>
#include <type_traits>

namespace
{
using namespace GameEngine;

void ReadThreat(const ECS::World&, std::span<const ECS::EntityHandle>, std::span<float32> out)
{
    std::fill(out.begin(), out.end(), 0.0f);
}

AIECS::AiTaskStatus TickWalk(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

void ApplyStrike(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand&)
{
}

void SeesEnemy(const ECS::World&, const AIECS::AiArguments&, std::span<const ECS::EntityHandle>, std::span<uint8> out)
{
    std::fill(out.begin(), out.end(), uint8{0});
}

[[maybe_unused]] const AIECS::AiArgument kWalkArguments[] = {
    {.Name = "speed", .Type = AIECS::AiArgumentType::Number, .Default = 1.5f, .Caption = "Walk speed", .Unit = "m/s"},
};
} // namespace

GE_REGISTER_AI_CONDITION(SeesEnemy, "ProbeSeesEnemy")
#if !defined(GE_PROBE_DROPPED)
GE_REGISTER_AI_INPUT(ReadThreat, JobThreads, "ProbeThreat", "Threat level", "m")
GE_REGISTER_AI_TASK(nullptr, TickWalk, nullptr, "ProbeWalk", kWalkArguments)
GE_REGISTER_AI_TASK_WITH_MEMORY(nullptr, TickWalk, nullptr, "ProbeGuard", 3)
GE_REGISTER_AI_EVENT(kProbeAlarm, "ProbeAlarm")
static_assert(std::is_same_v<decltype(kProbeAlarm), const GameEngine::uint16>, "the event macro defines the id");
GE_REGISTER_AI_COMMAND(kProbeStrike, ApplyStrike, "ProbeStrike")
static_assert(std::is_same_v<decltype(kProbeStrike), const GameEngine::uint16>, "the command macro defines the id");
#endif

extern "C"
{
GE_USERAPI uint32_t GE_UserModule_AbiVersion_v1() { return GE_USERMODULE_ABI_VERSION; }

GE_USERAPI void GE_UserModule_ToolchainFingerprint_v1(GE_ToolchainFingerprint* out)
{
    GE_FillToolchainFingerprint(out);
}

GE_USERAPI int GE_UserModule_Register_v1(const GE_UserModuleHostApi*) { return 0; }

GE_USERAPI void GE_UserModule_Unregister_v1(const GE_UserModuleHostApi*) {}
}
