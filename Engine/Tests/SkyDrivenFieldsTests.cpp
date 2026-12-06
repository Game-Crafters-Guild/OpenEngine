// The fields of its sun light that a sky drives: the sky's driven field lister names exactly the fields that its frames
// write, and a scene with a driven sun saves no line of a driven field.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "Components/Hierarchy.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Scene/DrivenFields.h"
#include "Scene/SceneIO.h"
#include "SkySunAnchorHarness.h"
#include "TestTempDir.h"
#include "Types/StringUtils.h"

using namespace GameEngine;

namespace
{
// A sky that drives its linked sun, as issue 8912 found it: the file holds a rotation and a color of the sun that
// the sky does not compute at the sky's hour.
constexpr std::string_view kDrivenSunScene = "[scene name=\"DrivenSun\" version=1]\n"
                                             "\n"
                                             "[entity id=\"sun\"]\n"
                                             "Light.type = 0\n"
                                             "Light.intensity = 1e+05\n"
                                             "Light.intensityUnit = Lux\n"
                                             "Light.color = (0.6977822, 0.64338684, 0.6249578)\n"
                                             "Name.value = \"Sun\"\n"
                                             "Transform.position = (0, 3, 0)\n"
                                             "Transform.rotation = (0.408218, -0.23457, 0.109382, 0.875426)\n"
                                             "Transform.scale = (1, 1, 1)\n"
                                             "\n"
                                             "[entity id=\"sky\"]\n"
                                             "Name.value = \"Sky\"\n"
                                             "SkyEnvironment.SunLight = \"sun\"\n";

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

void WriteText(const std::filesystem::path& path, std::string_view text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

// The lines of the block `[entity id="<id>" ...]` of a scene's text, without the header and the empty lines.
std::vector<std::string> EntityLines(const std::string& text, std::string_view id)
{
    std::vector<std::string> lines;
    const std::string header = "[entity id=\"" + std::string(id) + "\"";
    std::size_t at = text.find(header);
    if (at == std::string::npos)
        return lines;
    at = text.find('\n', at);
    while (at != std::string::npos && at + 1 < text.size() && text[at + 1] != '[')
    {
        const std::size_t end = text.find('\n', at + 1);
        std::string line = text.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
        if (!line.empty())
            lines.push_back(std::move(line));
        at = end;
    }
    return lines;
}

bool HoldsKey(const std::vector<std::string>& lines, std::string_view key)
{
    for (const std::string& line : lines)
    {
        if (line.starts_with(key) && line.size() > key.size() && (line[key.size()] == ' ' || line[key.size()] == '='))
            return true;
    }
    return false;
}

std::string Joined(const std::vector<std::string>& lines)
{
    std::string text;
    for (const std::string& line : lines)
        text.append(line).append(1, '\n');
    return text;
}

// The world of a sky test and the sky system of a run with no render services, as a headless Player and a test of
// the editor's frames tick it.
struct SceneRig
{
    SkyTerrainServiceScope TerrainScope;
    ECS::World World;
    Engine::Renderer::SkyEnvironmentSystem System{nullptr};

    void Frames(int count)
    {
        for (int frame = 0; frame < count; ++frame)
            System.Update(World, 1.0f / 60.0f);
    }
};
// The seven conditions of the sky's drive, one bit each (design driven fields 3a, guard 2).
constexpr uint32_t kDriveOff = 1u << 0;
constexpr uint32_t kPointLight = 1u << 1;
constexpr uint32_t kParented = 1u << 2;
constexpr uint32_t kNotFirstSky = 1u << 3;
constexpr uint32_t kHdriSkybox = 1u << 4;
constexpr uint32_t kCurveSource = 1u << 5;
constexpr uint32_t kSunColorOff = 1u << 6;
constexpr uint32_t kDriveCells = 1u << 7;

std::string DescribeCell(uint32_t cell)
{
    std::string text = "cell " + FormatGroupedInteger(cell) + ":";
    const std::pair<uint32_t, const char*> names[] = {{kDriveOff, " drive off"},       {kPointLight, " point light"},
                                                      {kParented, " parented"},        {kNotFirstSky, " not the first sky"},
                                                      {kHdriSkybox, " HDRI skybox"},   {kCurveSource, " curve"},
                                                      {kSunColorOff, " sun color off"}};
    for (const auto& [bit, name] : names)
    {
        if (cell & bit)
            text += name;
    }
    return text;
}

// A curve with one value all day.
Math::Curve FlatCurve(float lux)
{
    Math::Curve curve{};
    curve.TryInsert(Math::CurveKey{0.0f, lux});
    curve.TryInsert(Math::CurveKey{12.0f, lux});
    return curve;
}

// The world of one cell: a light with a rotation, a color and an Intensity that the sky computes in no cell, linked
// to a sky with the cell's conditions. Returns the light.
ECS::EntityHandle BuildCell(ECS::World& world, uint32_t cell)
{
    if (cell & kNotFirstSky)
        world.AddComponentImmediate(world.CreateEntity(), Components::SkyEnvironment{});
    const ECS::EntityHandle light = world.CreateEntity();
    Components::Light authored{};
    authored.Type = (cell & kPointLight) ? Components::LightType::Point : Components::LightType::Directional;
    authored.Intensity = 100000.0f;
    authored.IntensityUnit = Components::LightUnit::Lux;
    authored.Color[0] = 0.6977822f;
    authored.Color[1] = 0.64338684f;
    authored.Color[2] = 0.6249578f;
    world.AddComponentImmediate(light, authored);
    world.AddComponentImmediate(
        light, Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 3.0, 0.0},
                                              Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3(1.0f, 0.0f, 0.0f), 0.9f),
                                              Mathematics::Vector3(1.0f, 1.0f, 1.0f)));
    if (cell & kParented)
    {
        const ECS::EntityHandle parent = world.CreateEntity();
        world.AddComponentImmediate(parent, Components::Transform{});
        world.AddComponentImmediate(light, Components::Parent{parent});
    }
    Components::SkyEnvironment sky{};
    sky.SunLight = light;
    sky.TimeOfDayDrivesSunLight = (cell & kDriveOff) == 0;
    sky.SunIlluminanceSource =
        (cell & kCurveSource) ? Components::SkySunIlluminanceSource::Curve : Components::SkySunIlluminanceSource::Light;
    sky.SunIlluminanceCurve = FlatCurve(50000.0f);
    sky.DriveSunColor = (cell & kSunColorOff) == 0;
    world.AddComponentImmediate(world.CreateEntity(), sky);
    if (cell & kHdriSkybox)
    {
        Components::Skybox box{};
        box.HDRIAssetGuid[0] = 'x';
        world.AddComponentImmediate(world.CreateEntity(), box);
    }
    return light;
}

bool Listed(const Scene::DrivenFieldList& list, ECS::EntityHandle target, ECS::ComponentTypeId type,
            std::string_view property)
{
    return std::any_of(list.Entries.begin(), list.Entries.end(),
                       [target, type, property](const Scene::DrivenFieldList::Entry& entry)
                       { return entry.Target == target && entry.TargetType == type && entry.Property == property; });
}
} // namespace

// Design driven fields 3a, guard 2: in each of the 128 cells of the drive's seven conditions, a field of the light is
// in the list of the world exactly when two frames moved its value away from the file's value.
TEST(SkyDrivenFields, AFieldIsInTheListExactlyWhenTheFramesMovedItsValue)
{
    constexpr ECS::ComponentTypeId kTransform = ECS::GetComponentTypeId<Components::Transform>();
    constexpr ECS::ComponentTypeId kLight = ECS::GetComponentTypeId<Components::Light>();
    int drivenCells = 0;
    for (uint32_t cell = 0; cell < kDriveCells; ++cell)
    {
        SceneRig rig;
        const ECS::EntityHandle light = BuildCell(rig.World, cell);
        const Components::Transform poseBefore = *rig.World.GetComponent<Components::Transform>(light);
        const Components::Light lightBefore = *rig.World.GetComponent<Components::Light>(light);
        rig.Frames(2);
        const Components::Transform& poseAfter = *rig.World.GetComponent<Components::Transform>(light);
        const Components::Light& lightAfter = *rig.World.GetComponent<Components::Light>(light);

        const Scene::SceneWriteContext context = Scene::SceneWriteContext::ForWorld(rig.World);
        const Scene::DrivenFieldList& list = context.DrivenFields;
        const bool rotationMoved = std::memcmp(&poseBefore.Basis, &poseAfter.Basis, sizeof(poseBefore.Basis)) != 0;
        const bool colorMoved = std::memcmp(lightBefore.Color, lightAfter.Color, sizeof(lightBefore.Color)) != 0;
        const bool intensityMoved = lightBefore.Intensity != lightAfter.Intensity;
        EXPECT_EQ(Listed(list, light, kTransform, "rotation"), rotationMoved) << DescribeCell(cell);
        EXPECT_EQ(Listed(list, light, kLight, "color"), colorMoved) << DescribeCell(cell);
        EXPECT_EQ(Listed(list, light, kLight, "intensity"), intensityMoved) << DescribeCell(cell);
        const std::size_t moved = std::size_t(rotationMoved) + std::size_t(colorMoved) + std::size_t(intensityMoved);
        EXPECT_EQ(list.Entries.size(), moved) << DescribeCell(cell) << ": the list names another field";
        drivenCells += rotationMoved ? 1 : 0;
    }
    EXPECT_EQ(drivenCells, 4) << "the sky drives in the 4 cells of the curve and the color switch alone";
}

// Issue 8912: a scene whose sky drives its sun is opened, four frames run and it is saved with no edit. The light's
// block holds no rotation line and no color line, and its other lines are the file's. A second save gives the same
// file.
TEST(SkyDrivenFields, ASaveAfterFramesWritesNoLineOfTheSunThatTheSkyDrives)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("SkyDrivenFields"));
    const std::filesystem::path opened = folder.Path() / "opened" / "DrivenSun.scene";
    const std::filesystem::path first = folder.Path() / "first" / "DrivenSun.scene";
    const std::filesystem::path second = folder.Path() / "second" / "DrivenSun.scene";
    WriteText(opened, kDrivenSunScene);
    std::filesystem::create_directories(first.parent_path());
    std::filesystem::create_directories(second.parent_path());

    SceneRig rig;
    ASSERT_TRUE(Scene::ReadSceneInto(rig.World, opened));
    rig.Frames(4);
    ASSERT_TRUE(Scene::WriteSceneFile(rig.World, first));
    const std::vector<std::string> sun = EntityLines(ReadText(first), "sun");
    EXPECT_FALSE(HoldsKey(sun, "Transform.rotation")) << Joined(sun);
    EXPECT_FALSE(HoldsKey(sun, "Light.color")) << Joined(sun);
    std::vector<std::string> authored = EntityLines(std::string(kDrivenSunScene), "sun");
    std::erase_if(authored, [](const std::string& line)
                  { return line.starts_with("Transform.rotation") || line.starts_with("Light.color"); });
    for (const std::string& line : authored)
        EXPECT_NE(std::find(sun.begin(), sun.end(), line), sun.end()) << "the save changed the line " << line << "\n"
                                                                      << Joined(sun);

    rig.Frames(4);
    ASSERT_TRUE(Scene::WriteSceneFile(rig.World, second));
    EXPECT_EQ(ReadText(second), ReadText(first));
}

// A sun whose basis holds a shear and whose direction is already the sky's: the first frame of the drive writes it
// as a rotation times a scale, so its block holds no basis line.
TEST(SkyDrivenFields, TheFirstFrameOfADriveGivesASunWithAShearNoBasisLine)
{
    // The direction that the sky gives the sun in its first frame.
    SkySunAnchorHarness reference;
    const ECS::EntityHandle referenceSun = reference.AddDirectional(100000.0f, Components::LightUnit::Lux);
    Components::SkyEnvironment sky{};
    sky.SunLight = referenceSun;
    reference.SetSky(sky);
    Engine::Renderer::SkyEnvironmentSystem referenceSystem{nullptr};
    referenceSystem.Update(reference.World, 0.0f);
    const Mathematics::Matrix3x3 driven = reference.World.GetComponent<Components::Transform>(referenceSun)->Basis;

    // The same direction in a basis with a shear: the second column leans toward the first.
    SkySunAnchorHarness sheared;
    const ECS::EntityHandle sun = sheared.AddDirectional(100000.0f, Components::LightUnit::Lux);
    Components::Transform pose{};
    pose.Basis = driven;
    for (int row = 0; row < 3; ++row)
        pose.Basis[1][row] += 0.3f * driven[0][row];
    ASSERT_FALSE(Mathematics::IsRotationTimesScale(pose.Basis));
    sheared.World.AddComponentImmediate(sun, pose);
    sky.SunLight = sun;
    sheared.SetSky(sky);
    Engine::Renderer::SkyEnvironmentSystem system{nullptr};
    system.Update(sheared.World, 0.0f);

    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("SkyDrivenFields"));
    const std::filesystem::path saved = folder.Path() / "Sheared.scene";
    std::filesystem::create_directories(saved.parent_path());
    ASSERT_TRUE(Scene::WriteSceneFile(sheared.World, saved));
    const std::string text = ReadText(saved);
    EXPECT_EQ(text.find("Transform.basis"), std::string::npos) << text;
    EXPECT_NE(text.find("Transform.scale"), std::string::npos) << text;
}
