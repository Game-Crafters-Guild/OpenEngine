// A world position field through the scene file: the save writes "(x, y, z)" in doubles, and the load reads back
// the same position to the last bit, 300 km from the origin.

#include <gtest/gtest.h>

#include "Components/MathReflectionTraits.h"
#include "Components/Measure/MeasureComponent.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Reflection.h"
#include "Mathematics/WorldPosition.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"

#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>

using namespace GameEngine;

struct SceneWorldPositionProbe
{
    Mathematics::WorldPosition Point;
    float Weight = 1.0f;
};
GE_REFLECT(SceneWorldPositionProbe, Point, Weight);

namespace
{

// The registries are process-wide, so the probe joins them once.
void EnsureProbeRegistered()
{
    static const bool registered = []
    {
        const auto type = ECS::GetComponentTypeId<SceneWorldPositionProbe>();
        ECS::ComponentFieldRegistry::Register(type, ECS::Reflection<SceneWorldPositionProbe>::Fields,
                                              ECS::ComponentTypeName<SceneWorldPositionProbe>());
        const SceneWorldPositionProbe defaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(defaults), true);
        Scene::SceneSchemaRegistry::Register(
            std::make_unique<Scene::ReflectionSceneSchema>(type, "SceneWorldPositionProbe"));
        return true;
    }();
    ASSERT_TRUE(registered);
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

bool SameBits(double a, double b)
{
    return std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b);
}

} // namespace

TEST(SceneWorldPositionField, SavesAndLoadsTheExactDoubles)
{
    EnsureProbeRegistered();
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("SceneWorldPositionFieldTests_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    const std::filesystem::path path = directory / "position.scene";

    SceneWorldPositionProbe expected;
    expected.Point = {std::nextafter(300000.0, 1.0e9), -2.5, 300000.123456789};
    ECS::World source;
    source.Create(expected);
    ASSERT_TRUE(Scene::WriteSceneFile(source, path));
    const std::string line = "SceneWorldPositionProbe.Point = " + Scene::FormatWorldPosition(expected.Point);
    EXPECT_NE(ReadText(path).find(line), std::string::npos) << ReadText(path);

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty());
    int count = 0;
    loaded.Query<ECS::Read<SceneWorldPositionProbe>>().Each(
        [&count, &expected](const SceneWorldPositionProbe& actual)
        {
            ++count;
            EXPECT_TRUE(SameBits(actual.Point.X, expected.Point.X)) << actual.Point.X;
            EXPECT_TRUE(SameBits(actual.Point.Y, expected.Point.Y)) << actual.Point.Y;
            EXPECT_TRUE(SameBits(actual.Point.Z, expected.Point.Z)) << actual.Point.Z;
        });
    EXPECT_EQ(count, 1);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}

// A measure 300 km from the origin saves and loads its two ends with their exact doubles.
TEST(SceneWorldPositionField, AMeasureSavesAndLoadsItsExactEnds)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("SceneWorldPositionFieldTests_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(directory);
    const std::filesystem::path path = directory / "measure.scene";

    Components::MeasureComponent expected{};
    expected.Start = {300000.012, 2.004, 300000.017};
    expected.End = {300003.511, 2.004, 299998.006};
    ECS::World source;
    source.Create(expected);
    ASSERT_TRUE(Scene::WriteSceneFile(source, path));

    ECS::World loaded;
    const Scene::SceneInstantiateResult readResult = Scene::ReadSceneInto(loaded, path, Scene::SceneReadOptions{});
    ASSERT_TRUE(readResult) << readResult.Error->message;
    int count = 0;
    loaded.Query<ECS::Read<Components::MeasureComponent>>().Each(
        [&count, &expected](const Components::MeasureComponent& actual)
        {
            ++count;
            EXPECT_TRUE(SameBits(actual.Start.X, expected.Start.X)) << actual.Start.X;
            EXPECT_TRUE(SameBits(actual.Start.Z, expected.Start.Z)) << actual.Start.Z;
            EXPECT_TRUE(SameBits(actual.End.X, expected.End.X)) << actual.End.X;
            EXPECT_TRUE(SameBits(actual.End.Z, expected.End.Z)) << actual.End.Z;
        });
    EXPECT_EQ(count, 1);

    std::error_code error;
    std::filesystem::remove_all(directory, error);
}
