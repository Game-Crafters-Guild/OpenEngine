#pragma once

#include "AIECS/AiArgument.h"
#include "Types/Types.h"

#include <cstddef>
#include <span>

// The arguments struct of a condition or a task of script code, as the host writes and reads its bytes. The game SDK
// does not include this header: a game's C++ code reads arguments through AiArguments.

namespace GameEngine::AIECS
{

/// The most bytes of an arguments struct of script code: each row of a task call carries a copy of it. The C# side
/// holds the same bound (AiArgumentNative.MaxArgumentBytes).
inline constexpr uint32 kMaxScriptArgumentBytes = 64;

/// The size in bytes of a value of `type` in an arguments struct of script code: 4 for a Number and a WholeNumber, 12
/// for a Vector3, 16 for an Asset and 8 for an Entity. Each size is a multiple of 4, so a field starts at the sum of
/// the sizes in front of it.
constexpr size_t GetArgumentByteCount(AiArgumentType type)
{
    switch (type)
    {
    case AiArgumentType::Number: return 4;
    case AiArgumentType::WholeNumber: return 4;
    case AiArgumentType::Vector3: return 12;
    case AiArgumentType::Asset: return 16;
    case AiArgumentType::Entity: return 8;
    }
    return 0;
}

/// The value of `type` that `bytes` holds as a field of an arguments struct of script code, for the default of an
/// argument that the C interface gives. `bytes` holds GetArgumentByteCount(type) bytes. An Entity gives parameter 0.
AiArgumentValue ReadScriptArgumentValue(AiArgumentType type, std::span<const uint8> bytes);

} // namespace GameEngine::AIECS
