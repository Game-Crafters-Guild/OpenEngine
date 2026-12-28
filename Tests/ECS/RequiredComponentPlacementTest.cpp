// RequiredComponentPlacementTest.cpp - an entity lands in the archetype that holds
// every component its components require, in one placement, on every structural
// add and creation path; each column it did not supply starts at its type's
// default value, and a required component it already holds keeps its value.
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "LogCapture.h"

#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace
{
// Defaults differ from zero so a column left unwritten cannot pass for one
// written with its default.
struct PlacementLeaf
{
    float Value = 7.5f;
};
struct PlacementMiddle
{
    int Value = 42;
};
struct NeedsChain
{
    int Value = 3;
};
struct Unrelated
{
    int Value = 1;
};
struct AlsoNeedsLeaf
{
    int Value = 5;
};
// Only its test registers it, in a module that the test unloads.
struct ModuleNeedsLeaf
{
    int Value = 6;
};
} // namespace

namespace GameEngine::ECS::Detail
{
template <>
struct RequiredComponents<::PlacementMiddle>
{
    using type = TypeList<::PlacementLeaf>;
};
template <>
struct RequiredComponents<::NeedsChain>
{
    using type = TypeList<::PlacementMiddle>;
};
template <>
struct RequiredComponents<::AlsoNeedsLeaf>
{
    using type = TypeList<::PlacementLeaf>;
};
template <>
struct RequiredComponents<::ModuleNeedsLeaf>
{
    using type = TypeList<::PlacementLeaf>;
};
} // namespace GameEngine::ECS::Detail

namespace
{
std::size_t s_MiddleRemoveHookCount = 0;

void CountPlacementMiddleRemoval(PlacementMiddle&)
{
    ++s_MiddleRemoveHookCount;
}

std::size_t CountRefusalLines(const std::vector<std::string>& lines,
                              std::string_view removedName,
                              std::string_view requirerName)
{
    std::size_t matches = 0;
    for (const std::string& line : lines)
    {
        if (line.find("Cannot remove") != std::string::npos &&
            line.find(removedName) != std::string::npos &&
            line.find(requirerName) != std::string::npos)
        {
            ++matches;
        }
    }
    return matches;
}

void ExpectChainDefaults(World& world, EntityHandle entity)
{
    const auto* middle = world.GetComponent<PlacementMiddle>(entity);
    const auto* leaf = world.GetComponent<PlacementLeaf>(entity);
    ASSERT_NE(middle, nullptr);
    ASSERT_NE(leaf, nullptr);
    EXPECT_EQ(middle->Value, 42);
    EXPECT_EQ(leaf->Value, 7.5f);
}
} // namespace

TEST(RequiredComponentPlacement, AddOfARequiringTypeIsOnePlacement)
{
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Unrelated{});
    const std::size_t archetypesBefore = world.GetArchetypeCount();

    world.AddComponentImmediate(entity, NeedsChain{9});

    EXPECT_EQ(world.GetArchetypeCount(), archetypesBefore + 1)
        << "the add passed through an archetype per requirement instead of landing in the closure";
    ASSERT_NE(world.GetComponent<NeedsChain>(entity), nullptr);
    EXPECT_EQ(world.GetComponent<NeedsChain>(entity)->Value, 9);
    ExpectChainDefaults(world, entity);
}

TEST(RequiredComponentPlacement, TypeErasedAddResolvesRequirements)
{
    World world;
    world.AddComponentImmediate(world.CreateEntity(), NeedsChain{}); // registers the types
    const EntityHandle entity = world.CreateEntity();

    const NeedsChain value{11};
    ASSERT_TRUE(world.SetComponentBytesImmediate(entity, GetComponentTypeId<NeedsChain>(), &value,
                                                 sizeof(value)));

    EXPECT_EQ(world.GetComponent<NeedsChain>(entity)->Value, 11);
    ExpectChainDefaults(world, entity);
}

TEST(RequiredComponentPlacement, CreationPathsPlaceRequiredColumns)
{
    World world;
    const EntityHandle typed = world.CreateHandle(NeedsChain{5});
    ExpectChainDefaults(world, typed);

    const std::vector<EntityHandle> batch = world.CreateBatchHandle(64, NeedsChain{6});
    for (const EntityHandle entity : batch)
        ExpectChainDefaults(world, entity);

    const std::vector<EntityHandle> initialized = world.CreateBatchWithInit<NeedsChain>(
        8, [](std::size_t index, NeedsChain& chain) { chain.Value = static_cast<int>(index); });
    for (const EntityHandle entity : initialized)
        ExpectChainDefaults(world, entity);

    ComponentBundle bundle;
    bundle.Add(NeedsChain{8});
    ExpectChainDefaults(world, world.CreateFromBundleHandle(bundle));
    for (const EntityHandle entity : world.CreateBatchFromBundle(4, bundle))
        ExpectChainDefaults(world, entity);
}

TEST(RequiredComponentPlacement, RequiredValueTheEntityHoldsIsKept)
{
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, PlacementLeaf{-1.0f});

    world.AddComponentImmediate(entity, NeedsChain{});

    EXPECT_EQ(world.GetComponent<PlacementLeaf>(entity)->Value, -1.0f);
    EXPECT_EQ(world.GetComponent<PlacementMiddle>(entity)->Value, 42);
}

TEST(RequiredComponentPlacement, AddedEventFiresOnceForEachRequiredType)
{
    World world;
    world.EnableLifecycleEvents<PlacementLeaf>();
    world.EnableLifecycleEvents<PlacementMiddle>();
    const EntityHandle entity = world.CreateEntity();

    world.AddComponentImmediate(entity, NeedsChain{});
    world.SwapLifecycleEvents();

    ASSERT_EQ(world.GetAdded<PlacementLeaf>().size(), 1u);
    ASSERT_EQ(world.GetAdded<PlacementMiddle>().size(), 1u);
    EXPECT_EQ(world.GetAdded<PlacementLeaf>()[0], entity);
}

// A requirement holds while its requirer does: removing it is refused,
// immediate or deferred; removing the requirer first frees it.
TEST(RequiredComponentPlacement, RemovingARequirementWhileItsRequirerStaysIsRefused)
{
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, NeedsChain{});

    world.RemoveComponentImmediate<PlacementMiddle>(entity);
    EXPECT_NE(world.GetComponent<PlacementMiddle>(entity), nullptr);
    world.RemoveComponent<PlacementLeaf>(entity);
    world.ProcessCommands();
    EXPECT_NE(world.GetComponent<PlacementLeaf>(entity), nullptr) << "PlacementMiddle requires it";
    EXPECT_FALSE(world.RemoveComponentByTypeIdImmediate(entity, GetComponentTypeId<PlacementMiddle>()));

    world.RemoveComponentImmediate<NeedsChain>(entity);
    world.RemoveComponentImmediate<PlacementMiddle>(entity);
    world.RemoveComponentImmediate<PlacementLeaf>(entity);
    EXPECT_EQ(world.GetComponent<PlacementMiddle>(entity), nullptr);
    EXPECT_EQ(world.GetComponent<PlacementLeaf>(entity), nullptr);
}

// FindRequirerOf names the component that blocks a removal: the direct requirer only, and 0 once it leaves,
// for a type nothing requires and for an entity that is not valid.
TEST(RequiredComponentPlacement, FindRequirerOfNamesTheDirectRequirerWhileItStays)
{
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, NeedsChain{});

    EXPECT_EQ(world.FindRequirerOf(entity, GetComponentTypeId<PlacementMiddle>()), GetComponentTypeId<NeedsChain>());
    EXPECT_EQ(world.FindRequirerOf(entity, GetComponentTypeId<PlacementLeaf>()), GetComponentTypeId<PlacementMiddle>());
    EXPECT_EQ(world.FindRequirerOf(entity, GetComponentTypeId<NeedsChain>()), 0u);

    world.RemoveComponentImmediate<NeedsChain>(entity);
    EXPECT_EQ(world.FindRequirerOf(entity, GetComponentTypeId<PlacementMiddle>()), 0u);

    world.DestroyEntityImmediate(entity);
    EXPECT_EQ(world.FindRequirerOf(entity, GetComponentTypeId<PlacementLeaf>()), 0u);
}

// A requirement holds also while the module of the requirer is not loaded: its value is still in the world.
TEST(RequiredComponentPlacement, AComponentWhoseModuleIsNotLoadedKeepsWhatItRequires)
{
    constexpr const char* module = "RequirerModule";
    const std::string requirerName = "ModuleNeedsLeaf";
    const ComponentTypeId requirer = GetComponentTypeId<ModuleNeedsLeaf>();
    // This program registered the type at its start, with no module.
    ComponentRegistry::UnregisterComponentForTests(requirer);
    SetActiveRegistrationModule(module, 1);
    ComponentRegistry::RegisterComponent<ModuleNeedsLeaf>(requirerName);
    ClearActiveRegistrationModule();
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, ModuleNeedsLeaf{});
    const ComponentTypeId leaf = GetComponentTypeId<PlacementLeaf>();
    ASSERT_EQ(ComponentRegistry::PurgeModuleComponents(module, 1), 1u);

    EXPECT_EQ(world.FindRequirerOf(entity, leaf), requirer);
    std::vector<std::string> lines;
    {
        TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);
        EXPECT_FALSE(world.RemoveComponentByTypeIdImmediate(entity, leaf));
        Logger::Log::Flush();
    }
    EXPECT_TRUE(world.HasComponent(entity, leaf));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "its " + requirerName + " requires it"), 1u);

    EXPECT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, requirer));
    EXPECT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, leaf));
}

// P3 parity: the closure placement leaves the same bytes in every column as
// adding each required component with its default, then the requiring one.
TEST(RequiredComponentPlacement, ClosurePlacementEqualsSequentialAdds)
{
    World world;
    const EntityHandle closure = world.CreateEntity();
    world.AddComponentImmediate(closure, NeedsChain{17});

    const EntityHandle sequential = world.CreateEntity();
    world.AddComponentImmediate(sequential, PlacementLeaf{});
    world.AddComponentImmediate(sequential, PlacementMiddle{});
    world.AddComponentImmediate(sequential, NeedsChain{17});

    EXPECT_EQ(std::memcmp(world.GetComponent<PlacementLeaf>(closure),
                          world.GetComponent<PlacementLeaf>(sequential), sizeof(PlacementLeaf)), 0);
    EXPECT_EQ(std::memcmp(world.GetComponent<PlacementMiddle>(closure),
                          world.GetComponent<PlacementMiddle>(sequential), sizeof(PlacementMiddle)), 0);
    EXPECT_EQ(std::memcmp(world.GetComponent<NeedsChain>(closure),
                          world.GetComponent<NeedsChain>(sequential), sizeof(NeedsChain)), 0);
}

// A refused removal does not touch component bytes, hooks, lifecycle events, or
// structuralChangeVersion, and logs an error naming both components on every path.
TEST(RequiredComponentPlacement, RefusedRemovalLogsBothNamesAndPreservesValueAndSideEffects)
{
    constexpr int kCustomMiddleValue = 123;
    World world;
    world.EnableLifecycleEvents<PlacementMiddle>();
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, NeedsChain{9});
    world.GetComponentForWrite<PlacementMiddle>(entity)->Value = kCustomMiddleValue;
    world.SwapLifecycleEvents();

    s_MiddleRemoveHookCount = 0;
    const ScopedSubscription removeHook = world.SubscribeOnRemove<PlacementMiddle>(&CountPlacementMiddleRemoval);
    const std::size_t versionBefore = world.GetStructuralChangeVersion();

    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);

    world.RemoveComponentImmediate<PlacementMiddle>(entity);
    EXPECT_FALSE(world.RemoveComponentByTypeIdImmediate(entity, GetComponentTypeId<PlacementMiddle>()));
    Entity(&world, entity).Remove<PlacementMiddle>();
    world.ProcessCommands();
    Logger::Log::Flush();

    ASSERT_NE(world.GetComponent<PlacementMiddle>(entity), nullptr);
    EXPECT_EQ(world.GetComponent<PlacementMiddle>(entity)->Value, kCustomMiddleValue)
        << "refused removal must keep existing bytes rather than removing and re-adding";
    EXPECT_EQ(s_MiddleRemoveHookCount, 0u);
    world.SwapLifecycleEvents();
    EXPECT_TRUE(world.GetRemoved<PlacementMiddle>().empty());
    EXPECT_EQ(world.GetStructuralChangeVersion(), versionBefore);
    EXPECT_EQ(CountRefusalLines(lines, "PlacementMiddle", "NeedsChain"), 3u);
}

// Disabling a requirer or the entity keeps the requirement enforced; with two
// requirers on one entity, removing one leaves the requirement protected.
TEST(RequiredComponentPlacement, RefusalHoldsWhileRequirerIsDisabledAndWhileAnotherRequirerStays)
{
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, PlacementMiddle{});
    world.AddComponentImmediate(entity, AlsoNeedsLeaf{});

    Entity handle(&world, entity);
    handle.SetEnabled<PlacementMiddle>(false);
    handle.SetEnabled<AlsoNeedsLeaf>(false);
    handle.SetEnabled(false);

    world.RemoveComponentImmediate<PlacementLeaf>(entity);
    EXPECT_FALSE(world.RemoveComponentByTypeIdImmediate(entity, GetComponentTypeId<PlacementLeaf>()));
    EXPECT_NE(world.GetComponent<PlacementLeaf>(entity), nullptr);

    handle.SetEnabled(true);
    world.RemoveComponentImmediate<PlacementMiddle>(entity);
    world.RemoveComponentImmediate<PlacementLeaf>(entity);
    EXPECT_NE(world.GetComponent<PlacementLeaf>(entity), nullptr) << "AlsoNeedsLeaf still requires it";

    world.RemoveComponentImmediate<AlsoNeedsLeaf>(entity);
    EXPECT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, GetComponentTypeId<PlacementLeaf>()));
    EXPECT_EQ(world.GetComponent<PlacementLeaf>(entity), nullptr);
}

// Deferred removals run in FIFO order inside ProcessCommands: removing the requirer
// first frees the required component in the same flush; the reverse order refuses it.
TEST(RequiredComponentPlacement, DeferredRemovalOrderInOneFlushDeterminesWhetherRequirementIsRemoved)
{
    World world;
    const EntityHandle requirerFirst = world.CreateEntity();
    world.AddComponentImmediate(requirerFirst, NeedsChain{});
    world.RemoveComponent<NeedsChain>(requirerFirst);
    world.RemoveComponent<PlacementMiddle>(requirerFirst);

    const EntityHandle requirementFirst = world.CreateEntity();
    world.AddComponentImmediate(requirementFirst, NeedsChain{});
    world.RemoveComponent<PlacementMiddle>(requirementFirst);
    world.RemoveComponent<NeedsChain>(requirementFirst);

    world.ProcessCommands();

    EXPECT_EQ(world.GetComponent<NeedsChain>(requirerFirst), nullptr);
    EXPECT_EQ(world.GetComponent<PlacementMiddle>(requirerFirst), nullptr);
    EXPECT_NE(world.GetComponent<PlacementLeaf>(requirerFirst), nullptr);

    EXPECT_EQ(world.GetComponent<NeedsChain>(requirementFirst), nullptr);
    EXPECT_NE(world.GetComponent<PlacementMiddle>(requirementFirst), nullptr)
        << "PlacementMiddle removal ran before NeedsChain was removed";
}

// Transform declares RequiredComponents<Transform> = WorldTransform: removing
// WorldTransform while Transform stays is refused across every removal entry point
// with its bytes preserved, and succeeds once Transform is removed first.
TEST(RequiredComponentPlacement, WorldTransformCannotBeRemovedWhileTransformStays)
{
    const Mathematics::WorldPosition kExpectedPosition(12.0, 34.0, 56.0);
    World world;
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::Transform{});
    ASSERT_NE(world.GetComponent<Components::WorldTransform>(entity), nullptr);
    world.GetComponentForWrite<Components::WorldTransform>(entity)->Position = kExpectedPosition;

    std::vector<std::string> lines;
    TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Error);

    world.RemoveComponentImmediate<Components::WorldTransform>(entity);
    EXPECT_FALSE(world.RemoveComponentByTypeIdImmediate(entity, GetComponentTypeId<Components::WorldTransform>()));
    Entity(&world, entity).Remove<Components::WorldTransform>();
    world.ProcessCommands();
    Logger::Log::Flush();

    const auto* worldTransform = world.GetComponent<Components::WorldTransform>(entity);
    ASSERT_NE(worldTransform, nullptr);
    EXPECT_DOUBLE_EQ(worldTransform->Position.X, kExpectedPosition.X);
    EXPECT_DOUBLE_EQ(worldTransform->Position.Y, kExpectedPosition.Y);
    EXPECT_DOUBLE_EQ(worldTransform->Position.Z, kExpectedPosition.Z);
    const std::string requirerClause =
        "its " + std::string(ComponentTypeName<Components::Transform>()) + " requires";
    EXPECT_EQ(CountRefusalLines(lines, "WorldTransform", requirerClause), 3u);

    world.RemoveComponentImmediate<Components::Transform>(entity);
    world.RemoveComponentImmediate<Components::WorldTransform>(entity);
    EXPECT_EQ(world.GetComponent<Components::Transform>(entity), nullptr);
    EXPECT_EQ(world.GetComponent<Components::WorldTransform>(entity), nullptr);
}
