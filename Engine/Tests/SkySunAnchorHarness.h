#pragma once

// World + headless RenderServices + the production SkyEnvironmentSystem: what the sky tests run a
// frame through and read back. Shared by the sky's test files in this executable.

#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"
#include "TerrainECS/TerrainService.h"

#include <gtest/gtest.h>

#include <cmath>

namespace GameEngine
{

// The terrain service the sky reads for its planet and the ground under the camera (TerrainECS::FindSurfaceTerrainsAt),
// as the editor and the Player run it. A harness that finds one already running leaves it alone.
struct SkyTerrainServiceScope
{
    bool Owns = !TerrainECS::TerrainService::IsInitialized();

    SkyTerrainServiceScope()
    {
        if (Owns)
            TerrainECS::TerrainService::Initialize();
    }
    ~SkyTerrainServiceScope()
    {
        if (Owns && TerrainECS::TerrainService::IsInitialized())
            TerrainECS::TerrainService::Shutdown();
    }
    SkyTerrainServiceScope(const SkyTerrainServiceScope&) = delete;
    SkyTerrainServiceScope& operator=(const SkyTerrainServiceScope&) = delete;
};

// The rotation that turns +Z onto the unit `to`: a light posed with it shines along `to`.
inline Mathematics::Quaternion RotationFromPlusZ(const Mathematics::Vector3& to)
{
    const Mathematics::Vector3 plusZ(0.0f, 0.0f, 1.0f);
    const float cosine = Mathematics::Vector3::Dot(plusZ, to);
    if (cosine < -0.999999f)
        return Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(0.0f, 1.0f, 0.0f), Mathematics::Pi);
    if (cosine > 0.999999f)
        return Mathematics::Quaternion::Identity();
    return Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3::Cross(plusZ, to).Normalize(), std::acos(cosine));
}

// One tick, then read SkySettings.
struct SkySunAnchorHarness
{
    SkyTerrainServiceScope TerrainScope;
    ECS::World World;
    Engine::Renderer::RenderServices Services;
    Engine::Renderer::SkyEnvironmentSystem System{&Services};
    ECS::EntityHandle SkyEntity;

    ECS::EntityHandle AddDirectional(float intensity, Components::LightUnit unit)
    {
        const ECS::EntityHandle e = World.CreateEntity();
        Components::Light light{};
        light.Type = Components::LightType::Directional;
        light.Intensity = intensity;
        light.IntensityUnit = unit;
        World.AddComponentImmediate(e, light);
        World.AddComponentImmediate(e, Components::Transform{});
        return e;
    }

    // A physical sky exactly as an author gets it out of the box: enabled, Physical, no SunLight.
    void AddDefaultSky()
    {
        SkyEntity = World.CreateEntity();
        World.AddComponentImmediate(SkyEntity, Components::SkyEnvironment{});
    }

    void SetSky(const Components::SkyEnvironment& sky)
    {
        SkyEntity = World.IsValid(SkyEntity) ? SkyEntity : World.CreateEntity();
        World.AddComponentImmediate(SkyEntity, sky);
    }

    Components::SkyEnvironment Sky() const
    {
        const auto* sky = World.GetComponent<Components::SkyEnvironment>(SkyEntity);
        return sky ? *sky : Components::SkyEnvironment{};
    }

    float RunAndReadAnchor()
    {
        System.Update(World, 0.0f);
        auto* feature = Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
        EXPECT_NE(feature, nullptr);
        EXPECT_TRUE(feature->HasActiveSettings());
        return feature->GetSettings().primarySunIntensity;
    }
};

} // namespace GameEngine
