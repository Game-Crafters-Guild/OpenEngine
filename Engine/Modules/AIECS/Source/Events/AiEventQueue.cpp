#include "Events/AiEventQueue.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/Components/AiClock.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <memory>
#include <mutex>

namespace GameEngine::AIECS
{

namespace
{

// The queues of the worlds by world id. A world id is never used again, so a key names one world. The lock
// covers only the map. The main thread takes it once per AI system update and once per PostAiEvent and SendAiSignal;
// no job takes it.
struct WorldQueues
{
    std::mutex Mutex;
    FlatMap<uint64, std::unique_ptr<AiEventQueue>> Queues;
};

WorldQueues& GetWorldQueues()
{
    static WorldQueues queues;
    return queues;
}

bool DeliversFirst(const AiEvent& left, const AiEvent& right)
{
    return left.Tick != right.Tick ? left.Tick < right.Tick : left.Source < right.Source;
}

// Sets the event's tick to the world's AI tick and adds it to the world's queue. `caller` names the call in the error.
bool PostToWorld(ECS::World& world, AiEvent event, const char* caller)
{
    assert(!JobSystem::WorkStealingThreadPool::IsExecutingJob() &&
           "AIECS::PostAiEvent and SendAiSignal run on the main thread only, outside any job: call them from a "
           "native system's OnUpdate, a command, or a system that asks for an exclusive update");
    const Components::AiClock* clock = world.GetSingleton<Components::AiClock>();
    if (clock == nullptr)
    {
        Logger::Log::Error("{}: the world runs no AI systems, so the event of type {} is dropped. Add them with "
                           "AiRegistry::AddSystemsToSchedule and post after the first AI step.",
                           caller, event.Type);
        return false;
    }
    event.Tick = clock->Tick;
    AiEventQueue& queue = AiEventQueue::FindOrMakeForWorld(world.GetWorldId());
    queue.DropEventsOfAnEarlierReset(world.GetLifecycleResetGeneration());
    queue.Post(event);
    return true;
}

} // namespace

AiEventQueue* AiEventQueue::FindForWorld(uint64 worldId)
{
    WorldQueues& worlds = GetWorldQueues();
    std::lock_guard lock(worlds.Mutex);
    std::unique_ptr<AiEventQueue>* found = worlds.Queues.Find(worldId);
    return found != nullptr ? found->get() : nullptr;
}

AiEventQueue& AiEventQueue::FindOrMakeForWorld(uint64 worldId)
{
    WorldQueues& worlds = GetWorldQueues();
    std::lock_guard lock(worlds.Mutex);
    if (std::unique_ptr<AiEventQueue>* found = worlds.Queues.Find(worldId))
        return **found;
    worlds.Queues.EraseIf([](uint64 id, const std::unique_ptr<AiEventQueue>&)
                          { return !ECS::World::FindLiveEntityHandleEpoch(id).has_value(); });
    return *worlds.Queues.InsertOrAssign(worldId, std::make_unique<AiEventQueue>());
}

void AiEventQueue::DropEventsOfAnEarlierReset(uint64 resetGeneration)
{
    if (resetGeneration == m_ResetGeneration)
        return;
    m_ResetGeneration = resetGeneration;
    m_Pending.clear();
    for (Delivery& delivery : m_Deliveries)
        m_Spare.push_back(std::move(delivery));
    m_Deliveries.clear();
}

void AiEventQueue::Deliver(uint32 tick)
{
    size_t dropped = 0;
    while (dropped < m_Deliveries.size() && m_Deliveries[dropped].Events.back().Tick + m_KeepTicks < tick)
        ++dropped;
    for (size_t index = 0; index < dropped; ++index)
        m_Spare.push_back(std::move(m_Deliveries[index]));
    m_Deliveries.erase(m_Deliveries.begin(), m_Deliveries.begin() + static_cast<std::ptrdiff_t>(dropped));

    const auto waiting = std::stable_partition(m_Pending.begin(), m_Pending.end(),
                                               [tick](const AiEvent& event) { return event.Tick < tick; });
    if (waiting == m_Pending.begin())
        return;
    if (m_Spare.empty())
        m_Spare.emplace_back();
    Delivery& delivery = m_Deliveries.emplace_back(std::move(m_Spare.back()));
    m_Spare.pop_back();
    delivery.Events.assign(m_Pending.begin(), waiting);
    m_Pending.erase(m_Pending.begin(), waiting);
    std::stable_sort(delivery.Events.begin(), delivery.Events.end(), &DeliversFirst);
    delivery.ByTarget.clear();
    for (size_t index = 0; index < delivery.Events.size(); ++index)
        delivery.ByTarget.emplace_back(delivery.Events[index].Target, static_cast<uint32>(index));
    std::sort(delivery.ByTarget.begin(), delivery.ByTarget.end());
}

bool PostAiEvent(ECS::World& world, AiEvent event)
{
    if (IsSignalType(event.Type))
    {
        Logger::Log::Error("PostAiEvent: {:#x} is the number of a signal, so the event is dropped. Send a signal with "
                           "SendAiSignal: each agent whose program waits for it gets it.",
                           event.Type);
        return false;
    }
    return PostToWorld(world, event, "PostAiEvent");
}

bool SendAiSignal(ECS::World& world, uint16 signal, ECS::EntityHandle source, std::array<uint32, 2> payload)
{
    if (signal == AiRegistry::kNoId)
    {
        Logger::Log::Error("SendAiSignal: AiRegistry::FindSignal found no signal of the name, so nothing is sent. Use a "
                           "name of the list that AiRegistry::SetSignals took, or add the signal to that list.");
        return false;
    }
    if (!IsSignalType(signal))
    {
        Logger::Log::Error("SendAiSignal: {} is the type of an event, not a signal, so nothing is sent. Post an event "
                           "with PostAiEvent, or get the number of a signal from AiRegistry::FindSignal.",
                           signal);
        return false;
    }
    return PostToWorld(world, {.Type = signal, .Source = source, .Payload = payload}, "SendAiSignal");
}

} // namespace GameEngine::AIECS
