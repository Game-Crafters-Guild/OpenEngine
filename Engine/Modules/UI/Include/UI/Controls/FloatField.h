#pragma once

#include "UI/Controls/RealNumberField.h"

namespace GameEngine {

// Numeric field for one 32-bit float: 7 significant digits on display, the exact float while editing.
class FloatField : public RealNumberField<float32>
{
public:
    FloatField() : RealNumberField<float32>("float-input-") {}
};

} // namespace GameEngine
