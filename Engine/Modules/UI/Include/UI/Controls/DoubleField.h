#pragma once

#include "UI/Controls/RealNumberField.h"

namespace GameEngine {

// Numeric field for one 64-bit double: up to 15 significant digits and at most 6 decimals on
// display, the exact double while editing. A world position at 300 km shows "300 000.125" and edits as
// "300000.125", where a FloatField shows "300 000.1".
class DoubleField : public RealNumberField<float64>
{
public:
    DoubleField() : RealNumberField<float64>("double-input-") {}
};

} // namespace GameEngine
