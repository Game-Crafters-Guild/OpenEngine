#pragma once

#include "Rendering/Common/Math.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/RealVector3Field.h"

namespace GameEngine {

// Field for one Rendering::Vector3 through three FloatFields (X, Y, Z).
class Vector3Field : public RealVector3Field<Rendering::Vector3, FloatField, &Rendering::Vector3::x, &Rendering::Vector3::y,
                                             &Rendering::Vector3::z>
{
};

} // namespace GameEngine
