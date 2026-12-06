#include "Mathematics/CubeFaces.h"

#include <gtest/gtest.h>

using GameEngine::Mathematics::CubeMapCoordinate;
using GameEngine::Mathematics::CubeMapCoordinateOf;
using GameEngine::Mathematics::Vector3;

namespace
{
struct Lookup
{
    Vector3 Direction;
    uint32_t Face;
    float S;
    float T;
};
} // namespace

// Each face of the order +X, -X, +Y, -Y, +Z, -Z holds its axis at its center, and S and T run along the
// axes of the Vulkan specification's cube map face selection table: one direction off the center per face.
TEST(CubeFacesTests, ACubeMapLookupReadsTheFaceAndTexelOfTheGraphicsApis)
{
    const Lookup lookups[] = {
        {Vector3(1.0f, 0.0f, 0.0f), 0u, 0.5f, 0.5f},   {Vector3(-1.0f, 0.0f, 0.0f), 1u, 0.5f, 0.5f},
        {Vector3(0.0f, 1.0f, 0.0f), 2u, 0.5f, 0.5f},   {Vector3(0.0f, -1.0f, 0.0f), 3u, 0.5f, 0.5f},
        {Vector3(0.0f, 0.0f, 1.0f), 4u, 0.5f, 0.5f},   {Vector3(0.0f, 0.0f, -1.0f), 5u, 0.5f, 0.5f},
        {Vector3(1.0f, 0.25f, 0.5f), 0u, 0.25f, 0.375f},  // +X: s from -z, t from -y
        {Vector3(-1.0f, 0.25f, 0.5f), 1u, 0.75f, 0.375f}, // -X: s from +z, t from -y
        {Vector3(0.5f, 1.0f, 0.25f), 2u, 0.75f, 0.625f},  // +Y: s from +x, t from +z
        {Vector3(0.5f, -1.0f, 0.25f), 3u, 0.75f, 0.375f}, // -Y: s from +x, t from -z
        {Vector3(0.5f, 0.25f, 1.0f), 4u, 0.75f, 0.375f},  // +Z: s from +x, t from -y
        {Vector3(0.5f, 0.25f, -1.0f), 5u, 0.25f, 0.375f}, // -Z: s from -x, t from -y
    };
    for (const Lookup& lookup : lookups)
    {
        const CubeMapCoordinate coordinate = CubeMapCoordinateOf(lookup.Direction);
        EXPECT_EQ(coordinate.Face, lookup.Face)
            << lookup.Direction.x << ", " << lookup.Direction.y << ", " << lookup.Direction.z;
        EXPECT_FLOAT_EQ(coordinate.S, lookup.S) << "face " << lookup.Face;
        EXPECT_FLOAT_EQ(coordinate.T, lookup.T) << "face " << lookup.Face;
    }
}

// The coordinate depends on the direction only, not its length.
TEST(CubeFacesTests, ACubeMapLookupIgnoresTheDirectionsLength)
{
    const CubeMapCoordinate unit = CubeMapCoordinateOf(Vector3(0.6f, 0.0f, -0.8f));
    const CubeMapCoordinate longer = CubeMapCoordinateOf(Vector3(6.0f, 0.0f, -8.0f));
    EXPECT_EQ(unit.Face, longer.Face);
    EXPECT_FLOAT_EQ(unit.S, longer.S);
    EXPECT_FLOAT_EQ(unit.T, longer.T);
}
