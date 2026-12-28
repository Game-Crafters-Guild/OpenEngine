#include "Components/Rendering/WindVolume.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "GlslShim.h"
#include "Engine/Rendering/WindField.h"
#include "Engine/Rendering/WindFieldPublisher.h"
#include <bit>
#include <gtest/gtest.h>

namespace Shader
{
using namespace GameEngine::GlslShim;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::abs;
#include "GrassWindVolumesExtracted.h"
}
using namespace GameEngine;
using namespace Engine::Renderer;

namespace
{
ECS::EntityHandle AddWind(ECS::World& world, Components::WindVolume v,
                          Components::WorldTransform xf = {})
{
    const auto e = world.CreateEntity();
    world.AddComponentImmediate(e, v);
    world.AddComponentImmediate(e, xf);
    return e;
}

WindField Publish(ECS::World& world)
{
    WindFieldPublisher publisher;
    publisher.Update(world, {}, 0.0);
    return WindField::Read(world);
}

std::vector<Rendering::WindVolumeGPU> ExtractGPU(const WindField& field,
                                                 const Mathematics::WorldPosition& frameOrigin = {})
{
    std::vector<Rendering::WindVolumeGPU> out;
    field.ExtractOverlays(frameOrigin, out);
    return out;
}
// The shader reads (x, y, z) in the frame of `frameOrigin`; the CPU reads the same point in world.
void CheckParity(const WindField& field, float x, float y, float z, const Mathematics::WorldPosition& frameOrigin = {})
{
    const auto point = frameOrigin + Mathematics::Vector3(x, y, z);
    const auto base = field.Profile().SampleMean(point).Velocity;
    const Shader::vec3 velocity(base.x, base.y, base.z);
    Shader::GrassResolvedWind gpu{velocity, velocity};
    for (const auto& packed : ExtractGPU(field, frameOrigin))
    {
        const auto volume = std::bit_cast<Shader::GrassWindVolume>(packed);
        const float weight = Shader::grassVolumeWeight(volume, Shader::vec3(x, y, z));
        gpu = Shader::grassBlendVolume(gpu, volume, weight, 0.0f, 1.0f);
    }
    const auto cpu = field.SampleMean(point).Velocity;
    EXPECT_NEAR(cpu.x, gpu.velocity.x, 1e-5f);
    EXPECT_NEAR(cpu.y, gpu.velocity.y, 1e-5f);
    EXPECT_NEAR(cpu.z, gpu.velocity.z, 1e-5f);
}
}

TEST(GrassWindVolumes, ShaderMatchesCpuForEveryShapeAndBlendAtRotatedScaledSites)
{
    for (int shape = 0; shape < 4; ++shape)
    for (int mode = 0; mode < 2; ++mode)
    {
        ECS::World world;
        Components::WindVolume v{};
        v.Shape = static_cast<Components::WindVolumeShape>(shape);
        v.BlendMode = static_cast<Components::WindVolumeBlendMode>(mode);
        v.Weight = 0.65f;
        v.Speed = 3.0f;
        Components::WorldTransform xf{};
        xf.Basis[0] = glm::vec3(0.0f, 0.0f, -4.0f);
        xf.Basis[1] = glm::vec3(0.0f, 8.0f, 0.0f);
        xf.Basis[2] = glm::vec3(2.0f, 0.0f, 0.0f);
        xf.Position = Mathematics::WorldPosition{10.0, 2.0, -4.0};
        AddWind(world, v, xf);
        const auto field = Publish(world);
        for (int x = 5; x <= 15; ++x)
        for (int y = -4; y <= 8; ++y)
        for (int z = -9; z <= 1; ++z)
            CheckParity(field, float(x), float(y), float(z));
    }
}

TEST(GrassWindVolumes, PriorityTiesGlobalLocalAndCalmBlendMatchCpu)
{
    for (int mode = 0; mode < 2; ++mode)
    {
        ECS::World world;
        Components::WindVolume v{};
        v.IsGlobal = true; v.Priority = 5; v.Speed = 2;
        AddWind(world, v);
        v.Priority = -1; v.Speed = 8; v.BlendMode = Components::WindVolumeBlendMode::Additive;
        AddWind(world, v);
        v.IsGlobal = false; v.Priority = 5; v.Speed = 0;
        v.Weight = 0.5f; v.BlendMode = static_cast<Components::WindVolumeBlendMode>(mode);
        AddWind(world, v);
        const auto field = Publish(world);
        CheckParity(field, 0, 0, 0);
        CheckParity(field, 1.5f, 0, 0);
        CheckParity(field, 100, 0, 0);
    }
}

TEST(GrassWindVolumes, DisabledAndRemovedVolumesLeaveNoSnapshot)
{
    ECS::World world;
    Components::WindVolume v{};
    ECS::Entity(&world, AddWind(world, v)).SetEnabled<Components::WindVolume>(false);
    auto disabled = AddWind(world, v);
    world.AddComponentImmediate(disabled, ECS::Disabled{});
    auto live = AddWind(world, v);
    EXPECT_EQ(ExtractGPU(Publish(world)).size(), 1u);
    CheckParity(Publish(world), 0, 0, 0);
    world.RemoveComponentImmediate<Components::WindVolume>(live);
    EXPECT_TRUE(ExtractGPU(Publish(world)).empty());
}

TEST(GrassWindVolumes, DegenerateTransformOnlyAffectsGlobalVolumes)
{
    ECS::World world;
    Components::WorldTransform xf{};
    xf.Basis[0].x = 0.0f;
    Components::WindVolume v{};
    AddWind(world, v, xf);
    CheckParity(Publish(world), 0, 0, 0);
    v.IsGlobal = true;
    v.DirectionX = v.DirectionY = v.DirectionZ = 0;
    AddWind(world, v, xf);
    CheckParity(Publish(world), 500, -20, 10);
}

namespace
{
// A 4 m box with a 2 m blend and full weight at `center`.
void AddBlendBox(ECS::World& world, const Mathematics::WorldPosition& center)
{
    Components::WindVolume v{};
    v.Shape = Components::WindVolumeShape::Box;
    v.BlendDistance = 2.0f;
    v.Weight = 1.0f;
    // A unit east wind makes the sampled X velocity equal to the blend weight.
    v.DirectionX = 1.0f;
    v.DirectionZ = 0.0f;
    v.Speed = 1.0f;
    Components::WorldTransform xf{};
    xf.Basis[0] = glm::vec3(4.0f, 0.0f, 0.0f);
    xf.Basis[1] = glm::vec3(0.0f, 4.0f, 0.0f);
    xf.Basis[2] = glm::vec3(0.0f, 0.0f, 4.0f);
    xf.Position = center;
    AddWind(world, v, xf);
}

float WeightAt(ECS::World& world, const Mathematics::WorldPosition& point)
{
    return Publish(world).SampleMean(point).Velocity.x;
}

// Offsets from the volume center: 5 mm inside the +X face, and points across the blend band.
constexpr Mathematics::Vector3F64 kEdgeOffsets[] = {
    {1.995, 0.0, 0.0}, {3.005, 0.0, 0.0}, {0.0, 0.0, -2.517}, {-2.6031, 0.25, 1.0}, {3.993, 0.0, 0.0}};
} // namespace

TEST(GrassWindVolumes, AVolumeThreeHundredKilometersOutWeighsItsEdgeAsAtTheOrigin)
{
    const Mathematics::WorldPosition nearCenter{0.0, 2.0, 0.0};
    const Mathematics::WorldPosition farCenter{300000.012, 2.0, 299999.987};
    ECS::World nearWorld;
    ECS::World farWorld;
    AddBlendBox(nearWorld, nearCenter);
    AddBlendBox(farWorld, farCenter);
    for (const Mathematics::Vector3F64& offset : kEdgeOffsets)
    {
        const float nearWeight = WeightAt(nearWorld, nearCenter + offset);
        const float farWeight = WeightAt(farWorld, farCenter + offset);
        EXPECT_NEAR(farWeight, nearWeight, 1e-4f) << "offset " << offset.X << ", " << offset.Y << ", " << offset.Z;
    }
}

TEST(GrassWindVolumes, WeightsWithinTheNearOriginBoundKeepTheirBits)
{
    // The bits of float(point) - float(center), the 32-bit world offset: inside the bound the anchor is 0.
    const Mathematics::WorldPosition centers[] = {{1000.1, 2.0, -700.7}, {16378.3, 1.5, -16378.7}};
    constexpr uint32 kPinnedWeightBits[2][std::size(kEdgeOffsets)] = {
        {1065353216u, 1056838657u, 1062569858u, 1061696647u, 941093267u},
        {1065353216u, 1056841729u, 1062573389u, 1061702468u, 940747328u}};
    for (std::size_t centerIndex = 0; centerIndex < std::size(centers); ++centerIndex)
    {
        ECS::World world;
        AddBlendBox(world, centers[centerIndex]);
        for (std::size_t offsetIndex = 0; offsetIndex < std::size(kEdgeOffsets); ++offsetIndex)
        {
            const float weight = WeightAt(world, centers[centerIndex] + kEdgeOffsets[offsetIndex]);
            EXPECT_EQ(std::bit_cast<uint32>(weight), kPinnedWeightBits[centerIndex][offsetIndex])
                << "center " << centerIndex << " offset " << offsetIndex;
        }
    }
}

TEST(GrassWindVolumes, ShaderMatchesCpuInAFarBladeFrame)
{
    // The far volume's anchor (293 sectors on X and Z) is the blade frame's origin.
    const Mathematics::WorldPosition frameOrigin{300032.0, 0.0, 300032.0};
    const Mathematics::WorldPosition center{300000.012, 2.0, 299999.987};
    ECS::World world;
    AddBlendBox(world, center);
    const Mathematics::Vector3 frameCenter = center - frameOrigin;
    for (const Mathematics::Vector3F64& offset : kEdgeOffsets)
    {
        const Mathematics::Vector3 framePoint = (center + offset) - frameOrigin;
        CheckParity(Publish(world), framePoint.x, framePoint.y, framePoint.z, frameOrigin);
    }
    const Rendering::WindVolumeGPU packed = ExtractGPU(Publish(world), frameOrigin).front();
    EXPECT_EQ(packed.CenterShape.x, frameCenter.x);
    EXPECT_EQ(packed.CenterShape.z, frameCenter.z);
}

TEST(GrassWindVolumes, AVolumeIsInvisibleUntilPublished)
{
    ECS::World world;
    AddWind(world, Components::WindVolume{});
    const auto before = WindField::Read(world);
    EXPECT_TRUE(ExtractGPU(before).empty());
    EXPECT_FLOAT_EQ(before.SampleMean({}).Velocity.Length(), 0.0f);
    const auto after = Publish(world);
    EXPECT_EQ(ExtractGPU(after).size(), 1u);
    EXPECT_FLOAT_EQ(after.SampleMean({}).Velocity.Length(), 1.0f);
}

TEST(GrassWindVolumes, TheGrassSnapshotFollowsAMovedBladeFrame)
{
    ECS::World world;
    const Mathematics::WorldPosition center{1000.1, 2.0, -700.7};
    AddBlendBox(world, center);
    const auto field = Publish(world);
    std::vector<Rendering::WindVolumeGPU> packed;
    field.ExtractOverlays({}, packed);
    ASSERT_EQ(packed.size(), 1u);
    EXPECT_EQ(packed.front().CenterShape.x, static_cast<float>(center.X));
    const Mathematics::WorldPosition movedOrigin{2048.0, 0.0, 0.0};
    field.ExtractOverlays(movedOrigin, packed);
    ASSERT_EQ(packed.size(), 1u);
    EXPECT_EQ(packed.front().CenterShape.x, static_cast<float>(center.X - movedOrigin.X));
}

TEST(GrassWindVolumes, AGlobalOverlayPublishesHeightLayersAndEditsWithoutATransform)
{
    ECS::World world;
    Components::WindVolume wind{};
    wind.IsGlobal = true;
    wind.BlendMode = Components::WindVolumeBlendMode::Additive;
    wind.Speed = 2.0f;
    wind.LayerCount = 1;
    wind.Layers[0] = {10.0f, 0.0f, 9.0f};
    const auto entity = world.CreateEntity();
    world.AddComponentImmediate(entity, wind);
    WindFieldPublisher publisher;
    publisher.Update(world, {}, 0.0);
    const auto field = WindField::Read(world);
    const auto packed = ExtractGPU(field);
    ASSERT_EQ(packed.size(), 1u);
    EXPECT_EQ(packed[0].Gust.w, 1.0f);
    EXPECT_NEAR(field.SampleMean({0.0, 10.0, 0.0}).Velocity.x, 9.0f, 1e-5f);
    world.GetComponentForWrite<Components::WindVolume>(entity)->Speed = 4.0f;
    publisher.Update(world, {}, 0.0);
    const auto updated = ExtractGPU(WindField::Read(world));
    ASSERT_EQ(updated.size(), 1u);
    EXPECT_NEAR(updated[0].VelocityWeight.x, 2.828427f, 1e-5f);
    EXPECT_EQ(ExtractGPU(field).front().VelocityWeight.x, packed[0].VelocityWeight.x);
}
