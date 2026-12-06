// set_component's world position values: [x, y, z], the form get_entity_components shows, read in doubles so a
// position 300 km out keeps its last bit; any other form is refused with the form the field takes.

#include "DebugServer/Components/FieldValueReaders.h"

#include "Mathematics/WorldPosition.h"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <string>

using GameEngine::Editor::ReadWorldPositionValue;
using GameEngine::Mathematics::WorldPosition;
using nlohmann::json;

TEST(WorldPositionFieldValueTest, ThreeNumbersSetTheExactPosition)
{
    const WorldPosition expected{std::nextafter(300000.0, 1.0e9), -2.5, 300000.123456789};
    const json value = json::parse(std::format("[{}, {}, {}]", expected.X, expected.Y, expected.Z));
    WorldPosition out;
    std::string error;
    ASSERT_TRUE(ReadWorldPositionValue(value, "Anchor", out, error)) << error;
    EXPECT_EQ(std::bit_cast<std::uint64_t>(out.X), std::bit_cast<std::uint64_t>(expected.X));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(out.Y), std::bit_cast<std::uint64_t>(expected.Y));
    EXPECT_EQ(std::bit_cast<std::uint64_t>(out.Z), std::bit_cast<std::uint64_t>(expected.Z));
}

TEST(WorldPositionFieldValueTest, AnotherFormIsRefusedWithTheFormTheFieldTakes)
{
    const WorldPosition stored{1.0, 2.0, 3.0};
    for (const json& value : {json::parse("[1, 2]"), json::parse("[1, \"2\", 3]"), json::parse("{\"x\": 1}"), json(4.0)})
    {
        WorldPosition out = stored;
        std::string error;
        EXPECT_FALSE(ReadWorldPositionValue(value, "Anchor", out, error)) << value.dump();
        EXPECT_NE(error.find("Anchor takes [x, y, z], three numbers in meters"), std::string::npos) << error;
        EXPECT_EQ(out, stored) << value.dump();
    }
}

TEST(WorldPositionFieldValueTest, ANumberThatIsNotFiniteIsRefused)
{
    const WorldPosition stored{1.0, 2.0, 3.0};
    for (const double axis : {std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
    {
        WorldPosition out = stored;
        std::string error;
        EXPECT_FALSE(ReadWorldPositionValue(json::array({1.0, axis, 3.0}), "Anchor", out, error));
        EXPECT_NE(error.find("element 1 is not a finite number"), std::string::npos) << error;
        EXPECT_EQ(out, stored);
    }
}
