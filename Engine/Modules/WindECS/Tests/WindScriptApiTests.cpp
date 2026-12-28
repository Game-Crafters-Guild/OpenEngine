// The Wind script API through its generated table, as a C# script calls it, on a headless engine's
// primary world: both reads answer with the wind that SceneWindSystem built from the global Wind Volume.
#include "Components/Rendering/WindVolume.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "Scripting/ScriptingABI.h"
#include "Scripting/ScriptsConfig.h"
#include "Engine/Rendering/WindField.h"
#include "WindECS/Systems/SceneWindSystem.h"
#include "scripting/Wind.script.gen.h"

#include <cstdint>
#include <memory>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

class WindScriptApplication final : public Application
{
  public:
    using Application::Application;
};

const GE_Wind_Table_v1& Table()
{
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_Wind_GetInterface(GE_Wind_Hash, &table, &size), GE_Result_Ok);
    EXPECT_EQ(size, sizeof(GE_Wind_Table_v1));
    return *static_cast<const GE_Wind_Table_v1*>(table);
}

class WindScriptApiTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "WindScriptApiTest";
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.Headless = true;
        m_Application = std::make_unique<WindScriptApplication>(config);
        ASSERT_TRUE(m_Application->Initialize());
        m_World = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(m_World, nullptr);
    }

    void TearDown() override
    {
        if (m_Application)
            m_Application->Shutdown();
        m_Application.reset();
    }

    std::unique_ptr<WindScriptApplication> m_Application;
    ECS::World* m_World = nullptr;
};

} // namespace

TEST_F(WindScriptApiTest, NoWindVolumeMeansCalmBeforeAndAfterPublication)
{
    const Mathematics::WorldPosition point{17.0, 20.0, 8.0};
    WindECS::SceneWindSystem system;
    for (bool publish : {false, true})
    {
        if (publish)
            system.Update(*m_World, 0.0f);
        WindECS::Script::WindSample mean;
        ASSERT_EQ(Table().SampleMean(&point, &mean), GE_Result_Ok);
        EXPECT_FLOAT_EQ(mean.Velocity.Length(), 0.0f);
        EXPECT_FLOAT_EQ(mean.Gustiness, 0.0f);
        Mathematics::Vector3 now;
        ASSERT_EQ(Table().SampleNow(&point, &now), GE_Result_Ok);
        EXPECT_FLOAT_EQ(now.Length(), 0.0f);
    }
}

TEST_F(WindScriptApiTest, BothReadsAnswerWithTheScenesWind)
{
    Components::WindVolume wind;
    wind.IsGlobal = true;
    wind.DirectionX = 0.0f;
    wind.DirectionZ = 1.0f;
    wind.Speed = 11.0f;
    wind.Turbulence = 0.5f;
    m_World->AddComponentImmediate(m_World->CreateEntity(), wind);
    WindECS::SceneWindSystem system;
    system.Update(*m_World, 0.0f);
    const auto query = Engine::Renderer::WindField::Read(*m_World);

    const Mathematics::WorldPosition point{1.5e5, 12.0, -3.25e4};
    WindECS::Script::WindSample mean;
    ASSERT_EQ(Table().SampleMean(&point, &mean), GE_Result_Ok);
    EXPECT_NEAR(mean.Velocity.x, 0.0f, 1.0e-5f);
    EXPECT_NEAR(mean.Velocity.y, 0.0f, 1.0e-5f);
    EXPECT_NEAR(mean.Velocity.z, 11.0f, 1.0e-5f);
    EXPECT_EQ(mean.Gustiness, 0.5f);

    Mathematics::Vector3 now;
    ASSERT_EQ(Table().SampleNow(&point, &now), GE_Result_Ok);
    const Mathematics::Vector3 expected = query.SampleNow(point);
    EXPECT_EQ(now.x, expected.x);
    EXPECT_EQ(now.y, expected.y);
    EXPECT_EQ(now.z, expected.z);
    EXPECT_NE(now.z, mean.Velocity.z) << "the wind now carries the gust";
}

TEST_F(WindScriptApiTest, AdditiveGustinessStaysWithinTheScriptRangeAndShelterStopsIt)
{
    Components::WindVolume wind;
    wind.IsGlobal = true;
    wind.Speed = 8.0f;
    wind.Turbulence = 0.8f;
    m_World->AddComponentImmediate(m_World->CreateEntity(), wind);
    wind.Priority = 1;
    wind.BlendMode = Components::WindVolumeBlendMode::Additive;
    auto entity = m_World->CreateEntity();
    m_World->AddComponentImmediate(entity, wind);
    WindECS::SceneWindSystem system;
    Mathematics::WorldPosition point{};
    WindECS::Script::WindSample mean;
    system.Update(*m_World, 0.0f);
    ASSERT_EQ(Table().SampleMean(&point, &mean), GE_Result_Ok);
    EXPECT_FLOAT_EQ(mean.Gustiness, 0.8f);
    EXPECT_NEAR(mean.Velocity.Length(), 16.0f, 1.0e-5f);

    wind.DirectionX = -wind.DirectionX;
    wind.DirectionZ = -wind.DirectionZ;
    wind.Turbulence = 0.4f;
    *m_World->GetComponentForWrite<Components::WindVolume>(entity) = wind;
    system.Update(*m_World, 0.0f);
    ASSERT_EQ(Table().SampleMean(&point, &mean), GE_Result_Ok);
    EXPECT_NEAR(mean.Velocity.Length(), 0.0f, 1.0e-5f);
    EXPECT_NEAR(mean.Gustiness, 0.6f, 1.0e-5f);

    wind.Speed = 0.0f;
    wind.Weight = 0.5f;
    *m_World->GetComponentForWrite<Components::WindVolume>(entity) = wind;
    system.Update(*m_World, 0.0f);
    ASSERT_EQ(Table().SampleMean(&point, &mean), GE_Result_Ok);
    EXPECT_NEAR(mean.Velocity.Length(), 4.0f, 1.0e-5f);
    EXPECT_FLOAT_EQ(mean.Gustiness, 0.8f);
    wind.Weight = 1.0f;
    wind.BlendMode = Components::WindVolumeBlendMode::Override;
    *m_World->GetComponentForWrite<Components::WindVolume>(entity) = wind;
    system.Update(*m_World, 0.0f);
    ASSERT_EQ(Table().SampleMean(&point, &mean), GE_Result_Ok);
    EXPECT_FLOAT_EQ(mean.Gustiness, 0.0f);
    EXPECT_FLOAT_EQ(mean.Velocity.Length(), 0.0f);
}
