#include <gtest/gtest.h>
#include "ECS/World.h"
#include "ECS/ClonePlan.h"
#include "ECS/Entity.h"
#include "ECS/EntityRemap.h"
#include "ECS/ECSTemplates.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <limits>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::ECS;
struct Resource { int Value = 0; };
int released = 0;
EntityHandle observed{};
const World* observedWorld = nullptr;
uint64 observedWorldId = 0;
void Release(Resource& resource) { released += resource.Value; }
void ReleaseWithEntity(EntityHandle entity, Resource& resource) { observed = entity; Release(resource); }
void ReleaseWithWorld(const World& world, EntityHandle entity, Resource& resource)
{
    observedWorld = &world;
    observedWorldId = world.GetWorldId();
    ReleaseWithEntity(entity, resource);
}

// A capture hook that writes the state a system computes from the stored value: the value plus 10.
void CaptureWithWorld(const World& world, EntityHandle entity, Resource& copy)
{
    observedWorld = &world;
    observed = entity;
    copy.Value += 10;
}

// The value of the one Resource in `world`, or -1 when it holds none.
int ResourceValueIn(World& world)
{
    int value = -1;
    world.Query<Read<Resource>>().Each([&value](const Resource& resource) { value = resource.Value; });
    return value;
}

ComponentHookToken Register(World& world, ComponentHookKind kind, bool entityAware)
{
    switch (kind)
    {
    case ComponentHookKind::Add:
        return entityAware ? world.RegisterOnAdd<Resource>(ReleaseWithEntity) : world.RegisterOnAdd<Resource>(Release);
    case ComponentHookKind::Set:
        return entityAware ? world.RegisterOnSet<Resource>(ReleaseWithEntity) : world.RegisterOnSet<Resource>(Release);
    case ComponentHookKind::Remove:
        return entityAware ? world.RegisterOnRemove<Resource>(ReleaseWithEntity) : world.RegisterOnRemove<Resource>(Release);
    case ComponentHookKind::Capture: // Only the world-aware form, tested on its own.
        break;
    }
    return {};
}

ScopedSubscription Subscribe(World& world, ComponentHookKind kind, bool entityAware)
{
    switch (kind)
    {
    case ComponentHookKind::Add:
        return entityAware ? world.SubscribeOnAdd<Resource>(ReleaseWithEntity) : world.SubscribeOnAdd<Resource>(Release);
    case ComponentHookKind::Set:
        return entityAware ? world.SubscribeOnSet<Resource>(ReleaseWithEntity) : world.SubscribeOnSet<Resource>(Release);
    case ComponentHookKind::Remove:
        return entityAware ? world.SubscribeOnRemove<Resource>(ReleaseWithEntity) : world.SubscribeOnRemove<Resource>(Release);
    case ComponentHookKind::Capture: // Only the world-aware form, tested on its own.
        break;
    }
    return {};
}

EntityHandle CreateAndDestroy(World& world, int value)
{
    auto entity = world.Create();
    // Exercise the component-add path for Add/Set, then the destruction path
    // for Remove. Bulk creation with initial values has separate semantics.
    entity.Set(Resource{value});
    world.ProcessCommands();
    const auto handle = entity.GetHandle();
    entity.Destroy();
    world.ProcessCommands();
    return handle;
}

class ComponentHookSubscription : public testing::Test
{
    void SetUp() override { released = 0; observed = {}; observedWorld = nullptr; observedWorldId = 0; }
};

TEST_F(ComponentHookSubscription, SameCallbackReplacementInvalidatesOldTokenForAllSixOverloads)
{
    for (const auto kind : {ComponentHookKind::Add, ComponentHookKind::Set, ComponentHookKind::Remove})
        for (const bool entityAware : {false, true})
        {
            World world(nullptr);
            const auto old = Register(world, kind, entityAware);
            const auto current = Register(world, kind, entityAware);
            EXPECT_NE(old, current);
            EXPECT_FALSE(world.UnregisterComponentHook(old));
            released = 0;
            const auto entity = CreateAndDestroy(world, 3);
            EXPECT_EQ(released, 3);
            if (entityAware)
            {
                EXPECT_EQ(observed, entity);
            }
            EXPECT_TRUE(world.UnregisterComponentHook(current));
            CreateAndDestroy(world, 7);
            EXPECT_EQ(released, 3);
        }
}

TEST_F(ComponentHookSubscription, ScopesDetachAllSixOverloads)
{
    for (const auto kind : {ComponentHookKind::Add, ComponentHookKind::Set, ComponentHookKind::Remove})
        for (const bool entityAware : {false, true})
        {
            World world(nullptr);
            released = 0;
            {
                auto scope = Subscribe(world, kind, entityAware);
                EXPECT_TRUE(scope);
                const auto entity = CreateAndDestroy(world, 3);
                EXPECT_EQ(released, 3);
                if (entityAware)
                {
                    EXPECT_EQ(observed, entity);
                }
            }
            CreateAndDestroy(world, 7);
            EXPECT_EQ(released, 3);
        }
}

TEST_F(ComponentHookSubscription, MoveAssignmentCannotEraseReplacementBySameCallback)
{
    World world(nullptr);
    auto scope = world.SubscribeOnRemove<Resource>(Release);
    scope = world.SubscribeOnRemove<Resource>(Release);
    CreateAndDestroy(world, 5);
    EXPECT_EQ(released, 5);
    ScopedSubscription moved(std::move(scope));
    EXPECT_FALSE(scope);
    moved.Reset();
    moved.Reset();
    CreateAndDestroy(world, 7);
    EXPECT_EQ(released, 5);
}

TEST_F(ComponentHookSubscription, OldScopeCannotDetachNewPersistentRegistration)
{
    World world(nullptr);
    auto scope = world.SubscribeOnRemove<Resource>(Release);
    world.RegisterOnRemove<Resource>(Release);
    scope.Reset();
    CreateAndDestroy(world, 5);
    EXPECT_EQ(released, 5);
}

TEST_F(ComponentHookSubscription, TokensAreBoundToWorldAndHookKind)
{
    World first(nullptr), second(nullptr);
    const auto firstHook = first.RegisterOnRemove<Resource>(Release);
    const auto secondHook = second.RegisterOnRemove<Resource>(Release);
    EXPECT_FALSE(second.UnregisterComponentHook(firstHook));
    const auto added = second.RegisterOnAdd<Resource>(Release);
    const auto set = second.RegisterOnSet<Resource>(Release);
    EXPECT_TRUE(second.UnregisterComponentHook(added));
    EXPECT_TRUE(second.UnregisterComponentHook(set));
    CreateAndDestroy(second, 5);
    EXPECT_EQ(released, 5);
    EXPECT_TRUE(second.UnregisterComponentHook(secondHook));
    EXPECT_TRUE(first.UnregisterComponentHook(firstHook));
}

TEST_F(ComponentHookSubscription, ClearPreservesSubscriptionsAndDoesNotReuseRegistrationIds)
{
    World world(nullptr);
    auto scope = world.SubscribeOnRemove<Resource>(Release);
    world.Create(Resource{3}); world.ProcessCommands();
    world.Clear();
    EXPECT_EQ(released, 3);
    const auto current = world.RegisterOnRemove<Resource>(Release);
    scope.Reset();
    CreateAndDestroy(world, 5);
    EXPECT_EQ(released, 8);
    EXPECT_TRUE(world.UnregisterComponentHook(current));
}

TEST_F(ComponentHookSubscription, TokenCanUnregisterItsPersistentHookAfterClear)
{
    World world(nullptr);
    const auto token = world.RegisterOnRemove<Resource>(Release);
    world.Clear();
    EXPECT_TRUE(world.UnregisterComponentHook(token));
    CreateAndDestroy(world, 3);
    EXPECT_EQ(released, 0);
}

TEST_F(ComponentHookSubscription, ResetDetachesWithoutInvokingResourceCleanup)
{
    World world(nullptr);
    auto scope = world.SubscribeOnRemove<Resource>(Release);
    world.Create(Resource{7}); world.ProcessCommands();
    scope.Reset();
    EXPECT_EQ(released, 0);
    world.Clear();
    EXPECT_EQ(released, 0);
}

TEST_F(ComponentHookSubscription, ScopeOutlivesWorldAndWorldStillRunsCleanup)
{
    ScopedSubscription scope;
    {
        World world(nullptr);
        scope = world.SubscribeOnRemove<Resource>(Release);
        world.Create(Resource{7}); world.ProcessCommands();
    }
    EXPECT_EQ(released, 7);
    scope.Reset();
    EXPECT_FALSE(scope);
}

TEST_F(ComponentHookSubscription, OldScopeCannotAffectAWorldReusingTheSameAddress)
{
    alignas(World) std::byte storage[sizeof(World)];
    auto* first = std::construct_at(reinterpret_cast<World*>(storage), nullptr);
    auto old = first->SubscribeOnRemove<Resource>(Release);
    std::destroy_at(first);
    auto* second = std::construct_at(reinterpret_cast<World*>(storage), nullptr);
    auto current = second->SubscribeOnRemove<Resource>(Release);
    old.Reset();
    CreateAndDestroy(*second, 9);
    EXPECT_EQ(released, 9);
    current.Reset();
    std::destroy_at(second);
}

TEST_F(ComponentHookSubscription, NullCallbacksDoNotReplaceExistingRegistration)
{
    World world(nullptr);
    void (*plain)(Resource&) = nullptr;
    void (*aware)(EntityHandle, Resource&) = nullptr;
    void (*worldAware)(const World&, EntityHandle, Resource&) = nullptr;
    world.RegisterOnAdd<Resource>(Release);
    world.RegisterOnSet<Resource>(Release);
    world.RegisterOnRemove<Resource>(Release);
    EXPECT_FALSE(world.RegisterOnAdd<Resource>(plain));
    EXPECT_FALSE(world.RegisterOnAdd<Resource>(aware));
    EXPECT_FALSE(world.RegisterOnSet<Resource>(plain));
    EXPECT_FALSE(world.RegisterOnSet<Resource>(aware));
    EXPECT_FALSE(world.RegisterOnRemove<Resource>(plain));
    EXPECT_FALSE(world.RegisterOnRemove<Resource>(aware));
    EXPECT_FALSE(world.RegisterOnRemove<Resource>(worldAware));
    EXPECT_FALSE(world.SubscribeOnAdd<Resource>(plain));
    EXPECT_FALSE(world.SubscribeOnAdd<Resource>(aware));
    EXPECT_FALSE(world.SubscribeOnSet<Resource>(plain));
    EXPECT_FALSE(world.SubscribeOnSet<Resource>(aware));
    EXPECT_FALSE(world.SubscribeOnRemove<Resource>(plain));
    EXPECT_FALSE(world.SubscribeOnRemove<Resource>(aware));
    EXPECT_FALSE(world.SubscribeOnRemove<Resource>(worldAware));
    CreateAndDestroy(world, 3);
    EXPECT_EQ(released, 9);
}

TEST_F(ComponentHookSubscription, WorldAwareRemoveSubscriptionReceivesWorldDetachesAndOutlivesWorld)
{
    World first(nullptr), second(nullptr);
    auto firstScope = first.SubscribeOnRemove<Resource>(ReleaseWithWorld);
    auto secondScope = second.SubscribeOnRemove<Resource>(ReleaseWithWorld);
    EXPECT_TRUE(firstScope);
    EXPECT_TRUE(secondScope);

    // Component removal delivers the owning world, entity handle, and payload.
    auto removedEntity = first.Create();
    removedEntity.Set(Resource{3});
    first.ProcessCommands();
    const EntityHandle removedHandle = removedEntity.GetHandle();
    removedEntity.Remove<Resource>();
    first.ProcessCommands();
    EXPECT_EQ(observedWorld, &first);
    EXPECT_EQ(observedWorldId, first.GetWorldId());
    EXPECT_EQ(observed, removedHandle);
    EXPECT_EQ(released, 3);

    // Entity destruction in another world delivers that world's identity and payload.
    observedWorld = nullptr;
    observedWorldId = 0;
    observed = {};
    const EntityHandle destroyedHandle = CreateAndDestroy(second, 4);
    EXPECT_EQ(observedWorld, &second);
    EXPECT_EQ(observedWorldId, second.GetWorldId());
    EXPECT_EQ(observed, destroyedHandle);
    EXPECT_EQ(released, 7);

    // Resetting the subscription detaches the hook so later removals do not fire it.
    firstScope.Reset();
    EXPECT_FALSE(firstScope);
    observedWorld = nullptr;
    observedWorldId = 0;
    observed = {};
    CreateAndDestroy(first, 9);
    EXPECT_EQ(observedWorld, nullptr);
    EXPECT_EQ(observedWorldId, 0u);
    EXPECT_EQ(observed, EntityHandle{});
    EXPECT_EQ(released, 7);
    secondScope.Reset();
    EXPECT_FALSE(secondScope);

    // A world-aware subscription safely outlives its world while world destruction still runs cleanup.
    ScopedSubscription outlivingScope;
    std::uintptr_t transientAddress = 0;
    uint64 transientWorldId = 0;
    EntityHandle transientHandle{};
    {
        World transient(nullptr);
        transientAddress = reinterpret_cast<std::uintptr_t>(&transient);
        transientWorldId = transient.GetWorldId();
        outlivingScope = transient.SubscribeOnRemove<Resource>(ReleaseWithWorld);
        EXPECT_TRUE(outlivingScope);
        auto entity = transient.Create(Resource{5});
        transient.ProcessCommands();
        transientHandle = entity.GetHandle();
    }
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(observedWorld), transientAddress);
    EXPECT_EQ(observedWorldId, transientWorldId);
    EXPECT_EQ(observed, transientHandle);
    EXPECT_EQ(released, 12);
    outlivingScope.Reset();
    EXPECT_FALSE(outlivingScope);
}

// A capture hook changes the copy that a capture, a world snapshot and a copy into another world take, and
// never the stored component.
TEST_F(ComponentHookSubscription, ACaptureHookChangesTheCapturedCopyAndNotTheStoredComponent)
{
    World world(nullptr);
    const ComponentHookToken token = world.RegisterOnCapture<Resource>(CaptureWithWorld);
    ASSERT_TRUE(token);
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Resource{1});

    std::vector<uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity, GetComponentTypeId<Resource>(), bytes));
    Resource captured;
    std::memcpy(&captured, bytes.data(), sizeof(captured));
    EXPECT_EQ(captured.Value, 11);
    EXPECT_EQ(observedWorld, &world);
    EXPECT_EQ(observed, entity);
    EXPECT_EQ(ResourceValueIn(world), 1) << "the stored component keeps its value";

    World restored(nullptr);
    restored.DeserializeWorld(world.SerializeWorld());
    EXPECT_EQ(ResourceValueIn(restored), 11) << "a world snapshot holds the captured copy";

    ClonePlan plan;
    ASSERT_TRUE(world.PlanClone(std::span<const EntityHandle>(&entity, 1), plan));
    World cloned(nullptr);
    EntityRemap remap;
    ASSERT_EQ(cloned.CreateBatchFromWorld(world, plan, remap), CloneResult::Created);
    EXPECT_EQ(ResourceValueIn(cloned), 11) << "a copy into another world holds the captured copy";
    EXPECT_EQ(observed, entity) << "the hook reads the source entity";
    EXPECT_EQ(ResourceValueIn(world), 1);

    ASSERT_TRUE(world.UnregisterComponentHook(token));
    ASSERT_TRUE(world.CaptureComponentBytes(entity, GetComponentTypeId<Resource>(), bytes));
    std::memcpy(&captured, bytes.data(), sizeof(captured));
    EXPECT_EQ(captured.Value, 1) << "with no hook, a capture copies the stored bytes";
}

// The values that a capture reads outside the component, by source entity, as the clip times of a part are.
FastHashMap<EntityHandle, int, EntityHandleHash> liveValues;
void CaptureLiveValue(const World&, EntityHandle entity, Resource& copy)
{
    copy.Value = liveValues.at(entity);
}

// A copy of several entities into another world gives each copy the capture of its own source.
TEST_F(ComponentHookSubscription, ABatchCopyGivesEachCopyTheCaptureOfItsOwnSource)
{
    World world(nullptr);
    ASSERT_TRUE(world.RegisterOnCapture<Resource>(CaptureLiveValue));
    std::vector<EntityHandle> sources;
    liveValues.clear();
    for (int value : {1, 2, 3})
    {
        const EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Resource{value});
        liveValues.emplace(entity, 10 * value);
        sources.push_back(entity);
    }

    ClonePlan plan;
    ASSERT_TRUE(world.PlanClone(sources, plan));
    World cloned(nullptr);
    EntityRemap remap;
    ASSERT_EQ(cloned.CreateBatchFromWorld(world, plan, remap), CloneResult::Created);
    std::vector<int> copies;
    cloned.Query<Read<Resource>>().Each([&copies](const Resource& resource) { copies.push_back(resource.Value); });
    std::sort(copies.begin(), copies.end());
    EXPECT_EQ(copies, (std::vector<int>{10, 20, 30}));
    liveValues.clear();
}

TEST_F(ComponentHookSubscription, ImagePinEndsWhenScopeResets)
{
    World world(nullptr);
    auto scope = world.SubscribeOnRemove<Resource>(Release);
    const auto address = reinterpret_cast<std::uintptr_t>(&Release);
    EXPECT_EQ(World::CountComponentHooksOwnedByImage(address, 1), 1u);
    scope.Reset();
    EXPECT_EQ(World::CountComponentHooksOwnedByImage(address, 1), 0u);
}

TEST_F(ComponentHookSubscription, FailedWorldConstructionDoesNotPublishARegistryEntry)
{
    World world(nullptr);
    auto scope = world.SubscribeOnRemove<Resource>(Release);
    WorldConfig impossible;
    impossible.ExpectedEntityCount = std::numeric_limits<std::size_t>::max();
    EXPECT_THROW({ World rejected(impossible, nullptr); }, std::length_error);
    const auto address = reinterpret_cast<std::uintptr_t>(&Release);
    EXPECT_EQ(World::CountComponentHooksOwnedByImage(address, 1), 1u);
    scope.Reset();
    EXPECT_EQ(World::CountComponentHooksOwnedByImage(address, 1), 0u);
}

std::promise<void>* enteredDestruction = nullptr;
std::shared_future<void> allowDestruction;
void BlockDestruction(Resource&)
{
    enteredDestruction->set_value();
    allowDestruction.wait();
}

TEST_F(ComponentHookSubscription, ResetDuringWorldDestructionDoesNotTouchItsLockedStorage)
{
    using namespace std::chrono_literals;
    std::promise<void> entered, proceed;
    auto enteredFuture = entered.get_future();
    enteredDestruction = &entered;
    allowDestruction = proceed.get_future().share();
    auto world = std::make_unique<World>(nullptr);
    auto scope = world->SubscribeOnRemove<Resource>(BlockDestruction);
    world->Create(Resource{1}); world->ProcessCommands();
    std::jthread destroyer([owned = std::move(world)]() mutable { owned.reset(); });
    const auto enteredStatus = enteredFuture.wait_for(5s);
    EXPECT_EQ(enteredStatus, std::future_status::ready);
    auto reset = std::async(std::launch::async, [&scope] { scope.Reset(); });
    const auto resetStatus = reset.wait_for(5s);
    // Always release the destructor before any failure can unwind the threads.
    proceed.set_value();
    EXPECT_EQ(resetStatus, std::future_status::ready);
    reset.get();
    destroyer.join();
    enteredDestruction = nullptr;
    allowDestruction = {};
}

} // namespace
