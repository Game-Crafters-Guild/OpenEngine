#include "Scripting/ManagedSystemBridge.h"

#include "Scripting/ManagedRunnerLink.h"

#include <utility>

namespace GameEngine
{

ManagedSystemBridge::ManagedSystemBridge(std::unique_ptr<ManagedRunnerLink> link)
    : m_Link(std::move(link))
{
}

ManagedSystemBridge::~ManagedSystemBridge() = default;

void ManagedSystemBridge::Update(ECS::World& world, float32 deltaTime)
{
    m_Link->Tick(world, deltaTime);
}

void ManagedSystemBridge::SetEnabled(bool enable)
{
    if (enable)
        m_Link->RetryAfterFailure();
    ISystem::SetEnabled(enable);
}

void AddManagedSystemBridge(ECS::SystemManager& systems, ManagedRunnerOwner owner)
{
    systems.AddSystem<ManagedSystemBridge>(std::make_unique<ManagedRunnerLink>(owner));
}

} // namespace GameEngine
