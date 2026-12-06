#pragma once

#include "Mathematics/Matrix3x3.h"

#include <glm/glm.hpp>

namespace GameEngine::Testing
{
// The basis of a model's mesh node: a parent scaled (2, 1, 1) times the node turned 45 degrees about +Z. Columns 0
// and 1 have a dot product of -1.5, so no rotation times a scale gives this basis.
inline Mathematics::Matrix3x3 ShearedNodeBasis()
{
    constexpr float kHalfSqrt2 = 0.70710678f;
    return Mathematics::Matrix3x3(glm::mat3(glm::vec3(2.0f * kHalfSqrt2, kHalfSqrt2, 0.0f),
                                            glm::vec3(-2.0f * kHalfSqrt2, kHalfSqrt2, 0.0f),
                                            glm::vec3(0.0f, 0.0f, 1.0f)));
}
} // namespace GameEngine::Testing
