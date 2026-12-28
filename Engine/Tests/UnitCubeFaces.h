#pragma once

#include "Mathematics/Vector3.h"

#include <array>

namespace GameEngine::TestUtils
{

/// One quad face of a synthetic unit cube with its outward unit normal and four corners in source order.
struct UnitCubeFace
{
    Mathematics::Vector3 Normal;
    std::array<Mathematics::Vector3, 4> Corners;
};

/// Six counter-clockwise quad faces of [-1, +1]^3 in right-handed source coordinates with outward normals.
inline std::array<UnitCubeFace, 6> RightHandedUnitCubeFaces()
{
    return {{
        {Mathematics::Vector3(1.0f, 0.0f, 0.0f),
         {Mathematics::Vector3(1.0f, -1.0f, 1.0f), Mathematics::Vector3(1.0f, -1.0f, -1.0f),
          Mathematics::Vector3(1.0f, 1.0f, -1.0f), Mathematics::Vector3(1.0f, 1.0f, 1.0f)}},
        {Mathematics::Vector3(-1.0f, 0.0f, 0.0f),
         {Mathematics::Vector3(-1.0f, -1.0f, -1.0f), Mathematics::Vector3(-1.0f, -1.0f, 1.0f),
          Mathematics::Vector3(-1.0f, 1.0f, 1.0f), Mathematics::Vector3(-1.0f, 1.0f, -1.0f)}},
        {Mathematics::Vector3(0.0f, 1.0f, 0.0f),
         {Mathematics::Vector3(-1.0f, 1.0f, 1.0f), Mathematics::Vector3(1.0f, 1.0f, 1.0f),
          Mathematics::Vector3(1.0f, 1.0f, -1.0f), Mathematics::Vector3(-1.0f, 1.0f, -1.0f)}},
        {Mathematics::Vector3(0.0f, -1.0f, 0.0f),
         {Mathematics::Vector3(-1.0f, -1.0f, -1.0f), Mathematics::Vector3(1.0f, -1.0f, -1.0f),
          Mathematics::Vector3(1.0f, -1.0f, 1.0f), Mathematics::Vector3(-1.0f, -1.0f, 1.0f)}},
        {Mathematics::Vector3(0.0f, 0.0f, 1.0f),
         {Mathematics::Vector3(-1.0f, -1.0f, 1.0f), Mathematics::Vector3(1.0f, -1.0f, 1.0f),
          Mathematics::Vector3(1.0f, 1.0f, 1.0f), Mathematics::Vector3(-1.0f, 1.0f, 1.0f)}},
        {Mathematics::Vector3(0.0f, 0.0f, -1.0f),
         {Mathematics::Vector3(1.0f, -1.0f, -1.0f), Mathematics::Vector3(-1.0f, -1.0f, -1.0f),
          Mathematics::Vector3(-1.0f, 1.0f, -1.0f), Mathematics::Vector3(1.0f, 1.0f, -1.0f)}},
    }};
}

} // namespace GameEngine::TestUtils
