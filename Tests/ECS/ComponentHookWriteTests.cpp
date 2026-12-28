#include <gtest/gtest.h>

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/StructuralChangeRefusal.h"
#include "ECS/World.h"
#include "EndsInTime.h"
#include "LogCapture.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::ECS;

struct Hooked
{
    int Value = 0;
};
struct Other
{
    int Value = 0;
};

struct Queued
{
    int Value = 0;
};

// Names the entity that goes with its owner, as a character names its health bar.
struct Owns
{
    EntityHandle Owned;
};

// The start of the text that a refused change gives.
constexpr std::string_view kHookReason = "An OnAdd, OnSet or OnRemove hook cannot change its own world at once";
constexpr std::string_view kDestroyedEntityReason = "An OnRemove hook cannot add a component to its entity or set one";
constexpr std::string_view kWorldEndsReason = "An OnRemove hook cannot change its own world while the world is cleared";
constexpr std::string_view kCaptureReason = "An OnCapture hook cannot change its own world";

// A hook gets no user data: it reaches the test through this action.
std::function<void(EntityHandle)> s_HookAction;

template <class T>
void RunHookAction(EntityHandle entity, T&)
{
    if (s_HookAction)
        s_HookAction(entity);
}

void RunCaptureAction(const World&, EntityHandle entity, Hooked&)
{
    if (s_HookAction)
        s_HookAction(entity);
}

// The text of the refusal, or "allowed".
std::string RefusalOf(const std::function<void()>& request)
{
    try
    {
        request();
    }
    catch (const std::logic_error& refusal)
    {
        return refusal.what();
    }
    return "allowed";
}

// A hook that waits on the lock of its world never returns, so each write runs on a worker with a time limit, and a
// failed test leaves its world alive.
class ComponentHookWrites : public testing::Test
{
  protected:
    std::unique_ptr<World> m_World = std::make_unique<World>();
    EntityHandle m_Entity;
    EntityHandle m_Bystander;

    void SetUp() override
    {
        s_HookAction = {};
        m_Entity = m_World->CreateHandle(Hooked{1}, Other{2});
        m_Bystander = m_World->CreateHandle(Hooked{3});
    }

    void TearDown() override { s_HookAction = {}; }

    // Runs `write`; the hook that it starts makes each change of its world at once and reads the refusals.
    void ExpectImmediateChangesRefused(const std::function<void()>& write, std::string_view reason)
    {
        World& world = *m_World;
        std::vector<std::string> refusals;
        s_HookAction = [&](EntityHandle entity)
        {
            const std::vector<std::uint8_t> bytes(sizeof(Other), 0);
            refusals = {
                RefusalOf([&] { world.CreateEntity(); }),
                RefusalOf([&] { world.CreateHandle(Other{}); }),
                RefusalOf([&] { world.AddComponentImmediate(m_Bystander, Other{}); }),
                RefusalOf([&] { world.ApplyComponentBytesImmediate(m_Bystander, GetComponentTypeId<Other>(), bytes); }),
                RefusalOf([&] { world.RemoveComponentImmediate<Hooked>(m_Bystander); }),
                RefusalOf([&] { world.SetEntityEnabledImmediate(m_Bystander, false); }),
                RefusalOf([&] { world.DestroyEntityImmediate(m_Bystander); }),
                RefusalOf([&] { world.DestroyEntityImmediate(entity); }),
                RefusalOf([&] { world.SetSingleton(Other{}); }),
                RefusalOf([&] { world.ProcessCommands(); }),
                RefusalOf([&] { world.Clear(); }),
                RefusalOf([&] { world.DeserializeWorld({}); }),
            };
        };
        if (!EndsInTime(write))
        {
            (void)m_World.release();
            FAIL() << "a change of the world from its hook waits on the lock of the world";
        }
        s_HookAction = {};
        ASSERT_EQ(refusals.size(), 12u) << "the hook did not run";
        for (const std::string& refusal : refusals)
            EXPECT_TRUE(refusal.starts_with(reason)) << refusal;
        EXPECT_TRUE(world.IsValid(m_Entity));
        EXPECT_TRUE(world.IsValid(m_Bystander));
        EXPECT_TRUE(world.HasComponent<Hooked>(m_Bystander));
        EXPECT_FALSE(world.HasComponent<Other>(m_Bystander));
        EXPECT_EQ(world.GetEntityCount(), 2u);
    }
};
} // namespace

TEST_F(ComponentHookWrites, ARemovedComponentsHookCannotChangeItsWorld)
{
    m_World->RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    ExpectImmediateChangesRefused([this] { m_World->RemoveComponentImmediate<Hooked>(m_Entity); }, kHookReason);
    if (!m_World)
        return;
    EXPECT_FALSE(m_World->HasComponent<Hooked>(m_Entity));
    EXPECT_EQ(m_World->GetComponent<Other>(m_Entity)->Value, 2);
}

TEST_F(ComponentHookWrites, ADeferredRemovalsHookCannotChangeItsWorld)
{
    m_World->RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    ExpectImmediateChangesRefused(
        [this]
        {
            m_World->RemoveComponent<Hooked>(m_Entity);
            m_World->ProcessCommands();
        },
        kHookReason);
    if (!m_World)
        return;
    EXPECT_FALSE(m_World->HasComponent<Hooked>(m_Entity));
}

// A game takes the health bar away when the health goes. In the first case the worker has no command buffer in this
// world before the hook runs.
TEST_F(ComponentHookWrites, ARemovedComponentsHookQueuesAChange)
{
    World& world = *m_World;
    world.RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    const std::function<void(EntityHandle)> takeTheOtherToo = [&](EntityHandle entity)
    {
        world.RemoveComponent<Other>(entity);
        world.AddComponent(entity, Queued{6});
        world.DestroyEntity(m_Bystander);
    };
    const std::pair<const char*, std::function<void()>> removals[] = {
        {"at once", [&world, this] { world.RemoveComponentImmediate<Hooked>(m_Entity); }},
        {"queued",
         [&world, this]
         {
             world.RemoveComponent<Hooked>(m_Entity);
             world.ProcessCommands();
         }}};
    for (const auto& [name, remove] : removals)
    {
        SCOPED_TRACE(name);
        m_Entity = world.CreateHandle(Hooked{1}, Other{2});
        m_Bystander = world.CreateHandle(Other{3});
        s_HookAction = takeTheOtherToo;
        std::string refusal;
        if (!EndsInTime([&] { refusal = RefusalOf(remove); }))
        {
            (void)m_World.release();
            FAIL() << "a queued change from a hook waits on the lock of the world";
        }
        s_HookAction = {};
        EXPECT_EQ(refusal, "allowed");
        world.ProcessCommands();
        EXPECT_FALSE(world.HasComponent<Hooked>(m_Entity));
        EXPECT_FALSE(world.HasComponent<Other>(m_Entity));
        EXPECT_TRUE(world.HasComponent<Queued>(m_Entity));
        EXPECT_FALSE(world.IsValid(m_Bystander));
    }
}

namespace
{
World* s_OwnerWorld = nullptr;

void DestroyOwned(Owns& owner)
{
    s_OwnerWorld->DestroyEntity(owner.Owned);
}

// A character takes its health bar away, and the bar its frame, however the character is destroyed.
class DestroyedWithItsOwner : public testing::Test
{
  protected:
    World m_World;
    EntityHandle m_Frame;
    EntityHandle m_Bar;
    EntityHandle m_Hero;

    void SetUp() override
    {
        s_OwnerWorld = &m_World;
        m_World.RegisterOnRemove<Owns>(&DestroyOwned);
        m_Frame = m_World.CreateHandle(Other{1});
        m_Bar = m_World.CreateHandle(Owns{m_Frame});
        m_Hero = m_World.CreateHandle(Owns{m_Bar});
    }

    void TearDown() override
    {
        m_World.Clear(); // the hooks of the entities that are left need the pointer
        s_OwnerWorld = nullptr;
    }
};
} // namespace

TEST_F(DestroyedWithItsOwner, AtOnce)
{
    m_World.DestroyEntityImmediate(m_Hero);
    EXPECT_FALSE(m_World.IsValid(m_Hero));
    EXPECT_TRUE(m_World.IsValid(m_Bar)) << "the hook only queues";
    m_World.ProcessCommands();
    EXPECT_FALSE(m_World.IsValid(m_Bar));
    EXPECT_FALSE(m_World.IsValid(m_Frame));
    EXPECT_EQ(m_World.GetEntityCount(), 0u);
}

TEST_F(DestroyedWithItsOwner, ThroughTheQueue)
{
    m_World.DestroyEntity(m_Hero);
    m_World.ProcessCommands();
    EXPECT_EQ(m_World.GetEntityCount(), 0u) << "one ProcessCommands destroys the chain";
}

// The set names the bar too, so the change that its owner queued finds it gone.
TEST_F(DestroyedWithItsOwner, InASet)
{
    const EntityHandle second = m_World.CreateHandle(Owns{m_World.CreateHandle(Other{2})});
    const EntityHandle bystander = m_World.CreateHandle(Other{3});
    const EntityHandle set[] = {m_Hero, m_Bar, second};
    m_World.DestroyEntitiesImmediate(set);
    m_World.ProcessCommands();
    EXPECT_TRUE(m_World.IsValid(bystander));
    EXPECT_EQ(m_World.GetEntityCount(), 1u);
}

// The slot of the dead hero is free before the queued change runs, so a new entity can have it.
TEST_F(DestroyedWithItsOwner, NotANewEntityInAFreedSlot)
{
    m_World.DestroyEntityImmediate(m_Hero);
    m_World.DestroyEntityImmediate(m_Bar);
    const EntityHandle inTheSlotOfTheBar = m_World.CreateHandle(Other{4});
    ASSERT_EQ(inTheSlotOfTheBar.Index, m_Bar.Index);
    m_World.ProcessCommands();
    EXPECT_TRUE(m_World.IsValid(inTheSlotOfTheBar));
    EXPECT_FALSE(m_World.IsValid(m_Frame));
}

// An undo brings back the hero alone, so the bar must be there still.
TEST_F(DestroyedWithItsOwner, NotWhenTheEditorDeletesTheOwner)
{
    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
    m_World.DestroyEntityImmediatePreserveHandle(m_Hero);
    m_World.ProcessCommands();
    Logger::Log::Flush();
    EXPECT_FALSE(m_World.IsValid(m_Hero));
    EXPECT_TRUE(m_World.IsValid(m_Bar));
    EXPECT_TRUE(m_World.IsValid(m_Frame));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("an undo brings back only the deleted entity"), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("::Owns."), std::string::npos) << lines[0];

    // The bar and its frame are deleted too, the last one first, as the editor deletes a branch.
    capture.Clear();
    ASSERT_TRUE(m_World.ReviveEntityImmediatePreserveHandle(m_Hero));
    m_World.AddComponentImmediate(m_Hero, Owns{m_Bar});
    for (const EntityHandle entity : {m_Frame, m_Bar, m_Hero})
        m_World.DestroyEntityImmediatePreserveHandle(entity);
    Logger::Log::Flush();
    EXPECT_TRUE(lines.empty()) << lines[0];
    EXPECT_EQ(m_World.GetEntityCount(), 0u);
}

// A new scene comes after a Clear, so a change that a hook left in the queue would hit one of its entities.
TEST_F(DestroyedWithItsOwner, NothingStaysInTheQueueAfterAClear)
{
    m_World.Clear();
    const EntityHandle ofTheNewScene[] = {m_World.CreateHandle(Other{5}), m_World.CreateHandle(Other{6}),
                                          m_World.CreateHandle(Other{7})};
    m_World.ProcessCommands();
    for (const EntityHandle entity : ofTheNewScene)
        EXPECT_TRUE(m_World.IsValid(entity));
}

// The same hook runs when the entity is destroyed. There a change of another entity is queued, and a change of the
// entity itself is lost with it: an add says so, a removal has nothing to do.
TEST_F(ComponentHookWrites, ADestroyedEntitysHookQueuesAChangeOfAnotherEntity)
{
    World& world = *m_World;
    world.RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    const std::pair<const char*, std::function<void()>> destructions[] = {
        {"at once", [&world, this] { world.DestroyEntityImmediate(m_Entity); }},
        {"queued",
         [&world, this]
         {
             world.DestroyEntity(m_Entity);
             world.ProcessCommands();
         }}};
    for (const auto& [name, destroy] : destructions)
    {
        SCOPED_TRACE(name);
        m_Entity = world.CreateHandle(Hooked{1}, Other{2});
        m_Bystander = world.CreateHandle(Other{3});
        std::vector<std::string> answers;
        s_HookAction = [&](EntityHandle entity)
        {
            answers = {RefusalOf([&] { world.AddComponent(m_Bystander, Queued{6}); }),
                       RefusalOf([&] { world.RemoveComponent<Other>(m_Bystander); }),
                       RefusalOf([&] { world.RemoveComponent<Other>(entity); }),
                       RefusalOf([&] { world.DestroyEntity(entity); }),
                       RefusalOf([&] { world.AddComponent(entity, Queued{6}); })};
        };
        if (!EndsInTime(destroy))
        {
            (void)m_World.release();
            FAIL() << "a queued change from a hook waits on the lock of the world";
        }
        s_HookAction = {};
        ASSERT_EQ(answers.size(), 5u) << "the hook did not run";
        for (std::size_t request = 0; request < 4; ++request)
            EXPECT_EQ(answers[request], "allowed") << request;
        EXPECT_TRUE(answers[4].starts_with(kDestroyedEntityReason)) << answers[4];
        world.ProcessCommands();
        EXPECT_FALSE(world.IsValid(m_Entity));
        EXPECT_TRUE(world.HasComponent<Queued>(m_Bystander));
        EXPECT_FALSE(world.HasComponent<Other>(m_Bystander));
        world.DestroyEntityImmediate(m_Bystander);
    }
}

TEST_F(ComponentHookWrites, AClearedWorldsHookQueuesNothing)
{
    World& world = *m_World;
    world.RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    std::vector<std::string> answers;
    const auto queueACreate = [&world]
    {
        Command create;
        create.type = Command::CREATE_ENTITY;
        world.TryPushCommand(std::move(create));
    };
    s_HookAction = [&](EntityHandle entity)
    {
        const EntityHandle another = entity == m_Entity ? m_Bystander : m_Entity;
        answers = {RefusalOf([&] { world.AddComponent(another, Queued{6}); }),
                   RefusalOf([&] { world.RemoveComponent<Hooked>(another); }),
                   RefusalOf([&] { world.DestroyEntity(another); }),
                   RefusalOf([&] { world.AddComponent(entity, Queued{6}); }),
                   RefusalOf(queueACreate)};
    };
    world.Clear();
    s_HookAction = {};
    ASSERT_EQ(answers.size(), 5u) << "the hook did not run";
    for (std::size_t request = 0; request < 3; ++request)
        EXPECT_EQ(answers[request], "allowed") << request;
    EXPECT_TRUE(answers[3].starts_with(kDestroyedEntityReason)) << answers[3];
    EXPECT_TRUE(answers[4].starts_with(kWorldEndsReason)) << answers[4];
    world.ProcessCommands();
    EXPECT_EQ(world.GetEntityCount(), 0u);
}

// A game can have many hooks, so the text names the component of the one that ran.
TEST_F(ComponentHookWrites, ARefusalNamesTheComponentOfTheHook)
{
    World& world = *m_World;
    world.RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    world.RegisterOnRemove<Other>(&RunHookAction<Other>);
    std::vector<std::string> refusals;
    // This request takes no lock, so a world that does not refuse it goes on.
    s_HookAction = [&](EntityHandle) { refusals.push_back(RefusalOf([&] { world.EnableLifecycleEvents<Queued>(); })); };
    world.RemoveComponentImmediate<Other>(m_Entity);
    world.DestroyEntityImmediate(m_Entity);
    world.Clear();
    s_HookAction = {};
    ASSERT_EQ(refusals.size(), 3u) << "one of the entity that stays, one that is destroyed, one of the world";
    EXPECT_TRUE(refusals[0].ends_with("::Other.")) << refusals[0];
    EXPECT_TRUE(refusals[1].ends_with("::Hooked.")) << refusals[1];
    EXPECT_TRUE(refusals[2].ends_with("::Hooked.")) << refusals[2];
}

TEST_F(ComponentHookWrites, ARefusalThatLeavesTheHookKeepsTheComponent)
{
    World& world = *m_World;
    world.RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    s_HookAction = [&](EntityHandle) { world.DestroyEntityImmediate(m_Bystander); };
    std::string refusal;
    if (!EndsInTime([&] { refusal = RefusalOf([&] { world.RemoveComponentImmediate<Hooked>(m_Entity); }); }))
    {
        (void)m_World.release();
        FAIL() << "a change of the world from its hook waits on the lock of the world";
    }
    EXPECT_TRUE(refusal.starts_with(kHookReason)) << refusal;
    EXPECT_EQ(world.GetComponent<Hooked>(m_Entity)->Value, 1);
    EXPECT_TRUE(world.IsValid(m_Bystander));

    // The refusal ends with the hook.
    s_HookAction = {};
    EXPECT_TRUE(world.RemoveComponentByTypeIdImmediate(m_Entity, GetComponentTypeId<Hooked>()));
    world.DestroyEntityImmediate(m_Bystander);
    EXPECT_FALSE(world.IsValid(m_Bystander));
}

TEST_F(ComponentHookWrites, AnEnabledEntitysHookCannotChangeItsWorld)
{
    ASSERT_TRUE(m_World->SetEntityEnabledImmediate(m_Entity, false));
    m_World->RegisterOnRemove<Disabled>(&RunHookAction<Disabled>);
    ExpectImmediateChangesRefused([this] { m_World->SetEntityEnabledImmediate(m_Entity, true); }, kHookReason);
}

TEST_F(ComponentHookWrites, AnAddedComponentsHookCannotChangeItsWorldAtOnce)
{
    ASSERT_TRUE(m_World->RemoveComponentByTypeIdImmediate(m_Entity, GetComponentTypeId<Hooked>()));
    m_World->RegisterOnAdd<Hooked>(&RunHookAction<Hooked>);
    ExpectImmediateChangesRefused([this] { m_World->AddComponentImmediate(m_Entity, Hooked{4}); }, kHookReason);
    if (!m_World)
        return;
    EXPECT_EQ(m_World->GetComponent<Hooked>(m_Entity)->Value, 4);
}

TEST_F(ComponentHookWrites, ASetComponentsHookCannotChangeItsWorldAtOnce)
{
    m_World->RegisterOnSet<Hooked>(&RunHookAction<Hooked>);
    ExpectImmediateChangesRefused([this] { m_World->AddComponentImmediate(m_Entity, Hooked{4}); }, kHookReason);
    if (!m_World)
        return;
    EXPECT_EQ(m_World->GetComponent<Hooked>(m_Entity)->Value, 4);
}

// The worker has no command buffer in this world before the hook runs.
TEST_F(ComponentHookWrites, AnAddOrSetHookQueuesAChange)
{
    World& world = *m_World;
    world.RegisterOnAdd<Hooked>(&RunHookAction<Hooked>);
    world.RegisterOnSet<Other>(&RunHookAction<Other>);
    s_HookAction = [&](EntityHandle entity)
    {
        world.AddComponent(entity, Queued{6});
        world.DestroyEntity(m_Bystander);
    };
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(m_Entity, GetComponentTypeId<Hooked>()));
    if (!EndsInTime([&world, this] { world.AddComponentImmediate(m_Entity, Hooked{4}); }) ||
        !EndsInTime([&world, this] { world.AddComponentImmediate(m_Entity, Other{5}); }))
    {
        (void)m_World.release();
        FAIL() << "a queued change from a hook waits on the lock of the world";
    }
    s_HookAction = {};
    EXPECT_TRUE(world.IsValid(m_Bystander));
    EXPECT_FALSE(world.HasComponent<Queued>(m_Entity));
    world.ProcessCommands();
    EXPECT_FALSE(world.IsValid(m_Bystander));
    EXPECT_TRUE(world.HasComponent<Queued>(m_Entity));
}

TEST_F(ComponentHookWrites, ARefusalInsideAnAddHookPutsTheQueueBack)
{
    World& world = *m_World;
    world.RegisterOnSet<Hooked>(&RunHookAction<Hooked>);
    std::string inside;
    s_HookAction = [&](EntityHandle)
    {
        {
            const StructuralChangeRefusal refusal(world, "the caller only reads");
            inside = RefusalOf([&] { world.DestroyEntity(m_Bystander); });
        }
        world.DestroyEntity(m_Bystander);
    };
    if (!EndsInTime([&world, this] { world.AddComponentImmediate(m_Entity, Hooked{4}); }))
    {
        (void)m_World.release();
        FAIL() << "a queued change from a hook waits on the lock of the world";
    }
    EXPECT_EQ(inside, "the caller only reads");
    world.ProcessCommands();
    EXPECT_FALSE(world.IsValid(m_Bystander));
}

TEST_F(ComponentHookWrites, ACaptureHookCannotChangeItsWorld)
{
    m_World->RegisterOnCapture<Hooked>(&RunCaptureAction);
    std::vector<std::uint8_t> bytes;
    std::string queued;
    s_HookAction = [&](EntityHandle) { queued = RefusalOf([&] { m_World->DestroyEntity(m_Bystander); }); };
    if (!EndsInTime([&] { m_World->CaptureComponentBytes(m_Entity, GetComponentTypeId<Hooked>(), bytes); }))
    {
        (void)m_World.release();
        FAIL() << "a queued change from a hook waits on the lock of the world";
    }
    EXPECT_TRUE(queued.starts_with(kCaptureReason)) << queued;
    bytes.clear();
    ExpectImmediateChangesRefused(
        [&] { m_World->CaptureComponentBytes(m_Entity, GetComponentTypeId<Hooked>(), bytes); }, kCaptureReason);
    EXPECT_EQ(bytes.size(), sizeof(Hooked));
}

namespace
{
// A game keeps two worlds in step: the hook of one changes the other, whose hook changes the first one again.
class HooksOfTwoWorlds : public testing::Test
{
  protected:
    std::unique_ptr<World> m_First = std::make_unique<World>();
    std::unique_ptr<World> m_Second = std::make_unique<World>();
    EntityHandle m_InFirst;
    EntityHandle m_InSecond;

    void SetUp() override
    {
        s_HookAction = {};
        m_InFirst = m_First->CreateHandle(Hooked{1});
        m_InSecond = m_Second->CreateHandle(Other{2});
    }

    void TearDown() override { s_HookAction = {}; }

    // Runs `write`, a change of the first world. Its hook runs `inner`, a change of the second world, and the hook of
    // that one runs `request` on the first world. Returns the refusal that `request` gets, or "allowed".
    std::string AskFromTheSecondWorld(const std::function<void()>& write, const std::function<void()>& inner,
                                      const std::function<void()>& request)
    {
        std::string answer = "the hook of the second world did not run";
        bool isInFirst = true;
        s_HookAction = [&](EntityHandle)
        {
            if (!std::exchange(isInFirst, false))
                answer = RefusalOf(request);
            else
                inner();
        };
        if (!EndsInTime(write))
        {
            (void)m_First.release();
            (void)m_Second.release();
            return "the request waits on the lock of the first world";
        }
        s_HookAction = {};
        return answer;
    }
};
} // namespace

TEST_F(HooksOfTwoWorlds, AHookOfTheSecondWorldCannotChangeTheFirstOne)
{
    const auto destroy = [this] { m_First->DestroyEntityImmediate(m_InFirst); };
    const auto clear = [this] { m_First->Clear(); };
    const auto remove = [this] { m_First->RemoveComponentImmediate<Hooked>(m_InFirst); };
    const auto addInSecond = [this] { m_Second->AddComponentImmediate(m_InSecond, Queued{3}); };
    const auto destroyInSecond = [this] { m_Second->DestroyEntityImmediate(m_InSecond); };
    const struct
    {
        const char* Name;
        std::function<void()> Write;
        std::function<void()> Inner;
        std::string_view Reason;
    } cases[] = {{"destroy, then add", destroy, addInSecond, kHookReason},
                 {"clear, then add", clear, addInSecond, kWorldEndsReason},
                 {"remove, then add", remove, addInSecond, kHookReason},
                 {"destroy, then destroy", destroy, destroyInSecond, kHookReason}};
    for (const auto& [name, write, inner, reason] : cases)
    {
        SCOPED_TRACE(name);
        m_First = std::make_unique<World>();
        m_Second = std::make_unique<World>();
        SetUp();
        m_First->RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
        m_Second->RegisterOnAdd<Queued>(&RunHookAction<Queued>);
        m_Second->RegisterOnRemove<Other>(&RunHookAction<Other>);
        const std::string answer = AskFromTheSecondWorld(write, inner, [this] { m_First->CreateEntity(); });
        EXPECT_TRUE(answer.starts_with(reason)) << answer;
        if (!m_First)
            return;
    }
}

// The hook of the first world can queue, so the hook of the second one can too.
TEST_F(HooksOfTwoWorlds, AHookOfTheSecondWorldQueuesAChangeOfTheFirstOne)
{
    m_First->RegisterOnSet<Hooked>(&RunHookAction<Hooked>);
    m_Second->RegisterOnSet<Other>(&RunHookAction<Other>);
    EXPECT_EQ(AskFromTheSecondWorld([this] { m_First->AddComponentImmediate(m_InFirst, Hooked{4}); },
                                    [this] { m_Second->AddComponentImmediate(m_InSecond, Other{5}); },
                                    [this] { m_First->DestroyEntity(m_InFirst); }),
              "allowed");
    ASSERT_TRUE(m_First);
    EXPECT_TRUE(m_First->IsValid(m_InFirst));
    m_First->ProcessCommands();
    EXPECT_FALSE(m_First->IsValid(m_InFirst));
}

// Clear and the destruction of an entity are known to be under way, also from the second world.
TEST_F(HooksOfTwoWorlds, ASecondDestroyFromTheSecondWorldDoesNothing)
{
    m_First->RegisterOnRemove<Hooked>(&RunHookAction<Hooked>);
    m_Second->RegisterOnAdd<Queued>(&RunHookAction<Queued>);
    EXPECT_EQ(AskFromTheSecondWorld([this] { m_First->Clear(); },
                                    [this] { m_Second->AddComponentImmediate(m_InSecond, Queued{3}); },
                                    [this]
                                    {
                                        m_First->Clear();
                                        m_First->DestroyEntityImmediate(m_InFirst);
                                    }),
              "allowed");
    ASSERT_TRUE(m_First);
    EXPECT_EQ(m_First->GetEntityCount(), 0u);
}

TEST_F(HooksOfTwoWorlds, ARefusalHoldsInTheHookOfAnotherWorld)
{
    m_Second->RegisterOnSet<Other>(&RunHookAction<Other>);
    std::string answer = "the hook did not run";
    s_HookAction = [&](EntityHandle) { answer = RefusalOf([this] { m_First->DestroyEntityImmediate(m_InFirst); }); };
    {
        const StructuralChangeRefusal refusal(*m_First, "the caller only reads");
        m_Second->AddComponentImmediate(m_InSecond, Other{5});
    }
    EXPECT_EQ(answer, "the caller only reads");
    EXPECT_TRUE(m_First->IsValid(m_InFirst));
}
