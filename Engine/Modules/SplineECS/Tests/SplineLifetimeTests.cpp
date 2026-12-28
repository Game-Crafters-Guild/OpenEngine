// The points of a spline live as long as the component that names them (SplineService::RegisterWorldHooks).

#include "Components/Spline/SplineComponent.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "SplineECS/SplineService.h"
#include "SplineECS/Systems/SplineExtractionSystem.h"

#include <gtest/gtest.h>

#include <vector>

namespace GameEngine::SplineECS
{
namespace
{

class SplineLifetime : public testing::Test
{
  protected:
    void SetUp() override
    {
        SplineService::Initialize();
        SplineService::RegisterWorldHooks(m_World);
    }

    void TearDown() override { SplineService::Shutdown(); }

    // An entity with a path from 0 to `length` along X.
    ECS::EntityHandle Spawn(float32 length = 4.0f)
    {
        SplineService& service = SplineService::Get();
        const SplineHandle path = service.CreateSpline(Spline::SplineType::Linear);
        service.GetSplineData(path)->AddPoint({}, 1.0f);
        service.GetSplineData(path)->AddPoint({length, 0.0f, 0.0f}, 1.0f);
        service.RebuildCache(path);
        Components::SplineComponent component{};
        component.SplineDataIndex = path.Index();
        component.SplineDataGeneration = path.Generation();
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, component);
        return entity;
    }

    // The length of the entity's path; -1 when it has no points.
    float32 LengthOf(ECS::EntityHandle entity)
    {
        const auto* component = m_World.GetComponent<Components::SplineComponent>(entity);
        const Spline::SplineData* data =
            component ? SplineService::Get().GetSplineData(
                            SplineHandle(component->SplineDataIndex, component->SplineDataGeneration))
                      : nullptr;
        return data && data->IsValid() ? data->Points.back().Position.x : -1.0f;
    }

    static uint32 Count() { return SplineService::Get().GetActiveSplineCount(); }

    ECS::World m_World;
};

} // namespace

TEST_F(SplineLifetime, AThousandSpawnsAndDestroysLeaveNoPoints)
{
    const ECS::EntityHandle stays = Spawn(7.0f);
    for (int i = 0; i < 1000; ++i)
        m_World.DestroyEntityImmediate(Spawn());
    EXPECT_EQ(Count(), 1u);
    EXPECT_EQ(LengthOf(stays), 7.0f);
}

// The component starts with no spline, and SplineExtractionSystem makes one.
TEST_F(SplineLifetime, TheSplineThatTheFirstFrameMakesEndsWithItsEntity)
{
    const ECS::EntityHandle entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(entity, Components::SplineComponent{});
    SplineExtractionSystem{}.Update(m_World, 0.0f);
    ASSERT_EQ(Count(), 1u);
    m_World.DestroyEntityImmediate(entity);
    EXPECT_EQ(Count(), 0u);
}

TEST_F(SplineLifetime, TheEndOfTheComponentAloneAndOfAllEntitiesFreeThePoints)
{
    const ECS::EntityHandle entity = Spawn();
    Spawn();
    m_World.RemoveComponentImmediate<Components::SplineComponent>(entity);
    EXPECT_EQ(Count(), 1u);
    m_World.Clear();
    EXPECT_EQ(Count(), 0u);
}

// A save and a build of impostors place prefabs in a world of their own, also beside a world that the editor keeps.
TEST_F(SplineLifetime, TheEndOfAWorldFreesItsPointsBesideAWorldThatKeepsThem)
{
    SplineService::Get().KeepReleasedSplinesOf(m_World.GetWorldId());
    {
        ECS::World shortLived;
        SplineService::RegisterWorldHooks(shortLived);
        shortLived.AddComponentImmediate(shortLived.CreateEntity(), Components::SplineComponent{});
        SplineExtractionSystem{}.Update(shortLived, 0.0f);
        ASSERT_EQ(Count(), 1u);
    }
    EXPECT_EQ(Count(), 0u);
}

// CloneEntityBytes copies the bytes of the component, so the copy names the spline of the original until
// GiveCopyItsOwnSpline.
TEST_F(SplineLifetime, ACopyFreesOnlyThePointsOfItsOwnSpline)
{
    const ECS::EntityHandle original = Spawn();
    m_World.DestroyEntityImmediate(m_World.CloneEntityBytes(original));
    EXPECT_EQ(LengthOf(original), 4.0f) << "the copy freed the points of the original";

    const ECS::EntityHandle copy = m_World.CloneEntityBytes(original);
    GiveCopyItsOwnSpline(m_World, copy);
    m_World.DestroyEntityImmediate(original);
    EXPECT_EQ(LengthOf(copy), 4.0f);
    m_World.DestroyEntityImmediate(copy);
    EXPECT_EQ(Count(), 0u);
}

// Another world can have an entity with the same handle and the bytes of the component, as the prefab library has.
TEST_F(SplineLifetime, TheSameHandleInAnotherWorldFreesNothing)
{
    const ECS::EntityHandle original = Spawn();
    ECS::World other;
    SplineService::RegisterWorldHooks(other);
    const ECS::EntityHandle twin = other.CreateEntity();
    ASSERT_EQ(twin, original);
    other.AddComponentImmediate(twin, *m_World.GetComponent<Components::SplineComponent>(original));
    other.DestroyEntityImmediate(twin);
    EXPECT_EQ(LengthOf(original), 4.0f);
}

// As Play and Stop in the editor: the snapshot has the handles and not the points.
TEST_F(SplineLifetime, AWorldThatComesBackHasItsPointsWhenReleasedSplinesStay)
{
    SplineService::Get().KeepReleasedSplinesOf(m_World.GetWorldId());
    const ECS::EntityHandle path = Spawn(7.0f);
    const std::vector<uint8> snapshot = m_World.SerializeWorld();
    for (int round = 0; round < 2; ++round)
    {
        m_World.DestroyEntityImmediate(path);
        Spawn();
        ASSERT_TRUE(m_World.DeserializeWorld(snapshot));
        EXPECT_EQ(LengthOf(path), 7.0f) << "round " << round;
    }
}

} // namespace GameEngine::SplineECS
