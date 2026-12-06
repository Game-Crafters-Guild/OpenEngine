#pragma once

#include "Mathematics/WorldPosition.h"
#include "UI/Controls/DoubleField.h"
#include "UI/Controls/RealVector3Field.h"

namespace GameEngine {

// Field for one world position through three DoubleFields (X, Y, Z): a position at 300 km shows to
// 1 micrometer, and an edit keeps the exact double.
class WorldPositionField : public RealVector3Field<Mathematics::WorldPosition, DoubleField, &Mathematics::WorldPosition::X,
                                                   &Mathematics::WorldPosition::Y, &Mathematics::WorldPosition::Z>
{
};

} // namespace GameEngine
