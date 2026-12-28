#include "Scripting/ManagedSystemBridge.h"

#include "Scripting/ManagedRunnerLink.h"

#include <utility>

namespace GameEngine
{

ManagedSystemBridge::ManagedSystemBridge(std::shared_ptr<ManagedRunnerLink> link)
    : m_Link(std::move(link))
{
}

ManagedSystemBridge::~ManagedSystemBridge() = default;

void ManagedSystemBridge::Update(ECS::World& world, float32 deltaTime)
{
    if (!m_Link)
        return;
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    const float32 gameplayDelta =
        clock.HasAdvanced()
            ? static_cast<float32>(clock.GetFrameSeconds())
            : static_cast<float32>(clock.ComputeGameplayDeltaSeconds(static_cast<float64>(deltaTime)));
    m_Link->Tick(world, gameplayDelta, deltaTime);
}

void ManagedSystemBridge::SetEnabled(bool enable)
{
    if (enable && m_Link)
        m_Link->RetryAfterFailure();
    ISystem::SetEnabled(enable);
}

ManagedSimulationBridge::ManagedSimulationBridge()
{
    // Dormant until AddManagedSystemBridge binds the Play/Player runner link.
    Enabled = false;
}

ManagedSimulationBridge::ManagedSimulationBridge(std::shared_ptr<ManagedRunnerLink> link)
    : m_Link(std::move(link))
{
    Enabled = (m_Link != nullptr);
}

ManagedSimulationBridge::~ManagedSimulationBridge() = default;

void ManagedSimulationBridge::BindLink(std::shared_ptr<ManagedRunnerLink> link)
{
    m_Link = std::move(link);
    Enabled = (m_Link != nullptr);
}

void ManagedSimulationBridge::Update(ECS::World& world, float32 /*deltaTime*/)
{
    if (m_Link)
        m_Link->TickSimulation(world);
}

void ManagedSimulationBridge::SetEnabled(bool enable)
{
    if (enable && m_Link)
        m_Link->RetryAfterFailure();
    ISystem::SetEnabled(enable && m_Link != nullptr);
}

void AddManagedSystemBridge(ECS::SystemManager& systems, ManagedRunnerOwner owner)
{
    auto link = std::make_shared<ManagedRunnerLink>(owner);
    if (ManagedSimulationBridge* simBridge = systems.GetSystem<ManagedSimulationBridge>())
        simBridge->BindLink(link);
    else
    {
        // Only hosts without the default rendering schedule reach this fallback, where
        // AddSystem appends ManagedSimulationBridge after the last existing simulation wave.
        systems.AddSystem<ManagedSimulationBridge>(link);
    }
    systems.AddSystem<ManagedSystemBridge>(std::move(link));
}

} // namespace GameEngine
