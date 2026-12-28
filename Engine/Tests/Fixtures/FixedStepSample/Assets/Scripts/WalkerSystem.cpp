#include "WalkerSystem.h"
#include "Walker.h"

#include "Logger/LogChannel.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/PhysicsWorldService.h"

#include <array>

using namespace GameEngine;

namespace
{
constexpr uint64 kReportTicks = 60u;
const std::array<Mathematics::Vector2, 4> kSides{{{1.0f, 0.0f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f}}};

// Reads the place in the physics world, because the Transform holds the drawn place between two steps.
void LogPlace(uint64 tick, const Components::CharacterController& controller)
{
    const auto place = PhysicsECS::PhysicsWorldService::Get().GetCharacterTransform(controller.character).position;
    LOG_INFO("[Walker] tick {}: at ({:.3f}, {:.3f})", tick, place.X, place.Z);
}
} // namespace

void WalkerSystem::OnFixedUpdate(ECS::World& world, float)
{
    // The tick gives the time, so a step gives the same direction at any frame rate.
    const ECS::SimulationClock& clock = world.GetSimulationClock();
    const uint64 tick = clock.GetTick();
    const double seconds = static_cast<double>(tick) * clock.GetFixedDeltaSeconds();
    world.Query<ECS::Read<Walker>, ECS::Write<Components::CharacterController>>().Each(
        [tick, seconds](const Walker& walker, Components::CharacterController& controller)
        {
            const Mathematics::Vector2 side = kSides[static_cast<size_t>(seconds / walker.SideSeconds) % kSides.size()];
            controller.desiredVelocityX = side.x * walker.Speed;
            controller.desiredVelocityZ = side.y * walker.Speed;
            if (tick % kReportTicks == 0u)
                LogPlace(tick, controller);
        });
}
