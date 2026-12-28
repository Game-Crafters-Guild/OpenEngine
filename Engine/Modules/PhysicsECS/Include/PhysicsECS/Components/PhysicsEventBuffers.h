#pragma once

#include "ECS/ECS.h"

#include "Physics/PhysicsEvents.h"

namespace GameEngine::Components
{
struct PhysicsContactEvent
{
    ECS::EntityHandle entityA{};
    ECS::EntityHandle entityB{};
    uint64 userDataA = 0;
    uint64 userDataB = 0;

    Physics::ContactState state = Physics::ContactState::Persist;
    Physics::WorldPosition point{};
    Physics::Vector3 normal{0.0f, 1.0f, 0.0f};
    float32 impulse = 0.0f;
};

struct PhysicsTriggerEvent
{
    ECS::EntityHandle trigger{};
    ECS::EntityHandle other{};
    uint64 triggerUserData = 0;
    uint64 otherUserData = 0;
    bool isEntering = false;
};

// Per-world physics event buffers: `events[0..count)` accumulates all steps in a render frame
// (cleared once per frame), while `stepEvents[0..stepCount)` holds only the most recent step
// (cleared before each PhysicsStep after simulation scripts read it, preserved on 0-step frames).
struct PhysicsContactEventsBuffer
{
    // Keep this reasonably small so it remains friendly to ECS internal copy paths.
    // If we need more, we can switch to chunked buffers or a dedicated event stream.
    static constexpr uint32 kMaxEvents = 256;
    uint32 count = 0;
    PhysicsContactEvent events[kMaxEvents]{};
    uint32 stepCount = 0;
    PhysicsContactEvent stepEvents[kMaxEvents]{};

    void Clear()
    {
        count = 0;
        stepCount = 0;
    }

    void ClearFrame()
    {
        count = 0;
    }

    void ClearStep()
    {
        stepCount = 0;
    }

    bool Push(const PhysicsContactEvent& e)
    {
        bool ok = true;
        if (count < kMaxEvents)
            events[count++] = e;
        else
            ok = false;
        if (stepCount < kMaxEvents)
            stepEvents[stepCount++] = e;
        else
            ok = false;
        return ok;
    }
};

struct PhysicsTriggerEventsBuffer
{
    static constexpr uint32 kMaxEvents = 256;
    uint32 count = 0;
    PhysicsTriggerEvent events[kMaxEvents]{};
    uint32 stepCount = 0;
    PhysicsTriggerEvent stepEvents[kMaxEvents]{};

    void Clear()
    {
        count = 0;
        stepCount = 0;
    }

    void ClearFrame()
    {
        count = 0;
    }

    void ClearStep()
    {
        stepCount = 0;
    }

    bool Push(const PhysicsTriggerEvent& e)
    {
        bool ok = true;
        if (count < kMaxEvents)
            events[count++] = e;
        else
            ok = false;
        if (stepCount < kMaxEvents)
            stepEvents[stepCount++] = e;
        else
            ok = false;
        return ok;
    }
};

} // namespace GameEngine::Components

