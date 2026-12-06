#pragma once

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>

#include <nlohmann/json.hpp>

namespace GameEngine::Serialization
{
/// Reads three numeric coordinates; returns nullopt for any other shape or element type.
inline std::optional<Mathematics::Vector3> TryReadVector3(const nlohmann::json& value)
{
    if (!value.is_array() || value.size() != 3 || !value[0].is_number() || !value[1].is_number() ||
        !value[2].is_number())
        return std::nullopt;
    return Mathematics::Vector3(value[0].get<float>(), value[1].get<float>(), value[2].get<float>());
}

/// Reads exactly three numeric coordinates; malformed values throw.
inline Mathematics::Vector3 ReadVector3(const nlohmann::json& value)
{
    const std::optional<Mathematics::Vector3> result = TryReadVector3(value);
    if (!result)
        throw std::runtime_error("Expected three coordinates");
    return *result;
}

/// Reads an integer without accepting negative values, fractions or overflow.
inline uint32_t ReadUInt32(const nlohmann::json& value)
{
    if (!value.is_number_integer() ||
        (!value.is_number_unsigned() && value.get<int64_t>() < 0) ||
        value.get<uint64_t>() > std::numeric_limits<uint32_t>::max())
        throw std::runtime_error("Expected an unsigned 32-bit integer");
    return value.get<uint32_t>();
}

/// Writes `value` as the JSON array `[x, y]`.
inline nlohmann::json ToJson(const Mathematics::Vector2& value)
{
    return nlohmann::json::array({value.x, value.y});
}

/// Writes `value` as the JSON array `[x, y, z]`.
inline nlohmann::json ToJson(const Mathematics::Vector3& value)
{
    return nlohmann::json::array({value.x, value.y, value.z});
}

/// Writes `value` as the JSON array `[x, y, z, w]`.
inline nlohmann::json ToJson(const Mathematics::Vector4& value)
{
    return nlohmann::json::array({value.x, value.y, value.z, value.w});
}
} // namespace GameEngine::Serialization
