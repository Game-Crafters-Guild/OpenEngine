#include "Rendering/ShaderGraph/SgTypes.h"

#include "Types/FormatNumber.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine::ShaderGraph
{
namespace
{

bool IsVectorGraphType(std::string_view t)
{
    return t == "float2" || t == "float3" || t == "float4";
}

std::string_view StripMatchingQuotes(std::string_view text)
{
    const std::string_view trimmed = TrimWhitespaceView(text);
    if (trimmed.size() >= 2 &&
        ((trimmed.front() == '"' && trimmed.back() == '"') ||
         (trimmed.front() == '\'' && trimmed.back() == '\'')))
    {
        return TrimWhitespaceView(trimmed.substr(1, trimmed.size() - 2));
    }
    return trimmed;
}

bool IsWrappedInMatchingParens(std::string_view text)
{
    if (text.size() < 2 || text.front() != '(' || text.back() != ')')
        return false;
    int depth = 0;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '(')
            ++depth;
        else if (text[i] == ')')
        {
            --depth;
            if (depth == 0 && i + 1 < text.size())
                return false;
            if (depth < 0)
                return false;
        }
    }
    return depth == 0;
}

bool HasTopLevelComma(std::string_view text)
{
    int depth = 0;
    for (const char c : text)
    {
        if (c == '(' || c == '[' || c == '{')
            ++depth;
        else if (c == ')' || c == ']' || c == '}')
        {
            --depth;
            if (depth < 0)
                return true;
        }
        else if (c == ',' && depth == 0)
        {
            return true;
        }
    }
    return depth != 0;
}

bool ParseGlslFloatLiteral(std::string_view text, double& outValue)
{
    const std::string_view trimmed = TrimWhitespaceView(text);
    if (trimmed.empty())
        return false;

    std::string_view candidate = trimmed;
    if (trimmed.back() == 'f' || trimmed.back() == 'F')
    {
        const std::string_view stem = trimmed.substr(0, trimmed.size() - 1);
        // GLSL 450 §4.1.4: floating-constant suffix f/F requires a decimal point or exponent
        // with no whitespace separating it from the suffix.
        if (!stem.empty() && TrimWhitespaceView(stem).size() == stem.size() &&
            stem.find_first_of(".eE") != std::string_view::npos)
        {
            candidate = stem;
        }
    }
    return ParseStrictDecimal(candidate, outValue);
}

// Rejects numeric literals with an invalid GLSL 450 §4.1.4 float suffix (e.g. "1f", "1F",
// "1.0 f") so FormatPortDefaultExpression never pastes invalid GLSL verbatim, while leaving
// valid float literals (e.g. "0.0f") and GLSL identifiers (e.g. "cutoff") intact.
bool IsMalformedGlslFloatSuffix(std::string_view text)
{
    const std::string_view trimmed = TrimWhitespaceView(text);
    if (trimmed.size() < 2 || (trimmed.back() != 'f' && trimmed.back() != 'F'))
        return false;
    double number = 0.0;
    if (ParseGlslFloatLiteral(trimmed, number))
        return false;
    const std::string_view stem = TrimWhitespaceView(trimmed.substr(0, trimmed.size() - 1));
    return ParseStrictDecimal(stem, number);
}

bool ContainsMalformedGlslFloatSuffix(std::string_view inner)
{
    for (const std::string_view part : Split(inner, ','))
    {
        if (IsMalformedGlslFloatSuffix(part))
            return true;
    }
    return false;
}

std::string FormatGlslFloatLiteral(double value)
{
    if (value == 0.0)
        return "0.0";
    std::string text = FormatDouble(value);
    if (text.find_first_of(".eE") == std::string::npos)
        text += ".0";
    return text;
}

std::optional<std::string> TryFormatNumericTuple(std::string_view inner, std::string_view glslType,
                                                 std::size_t arity, bool allowScalarBroadcast)
{
    const std::vector<std::string_view> parts = Split(inner, ',');
    const bool validCount = parts.size() == arity || (allowScalarBroadcast && parts.size() == 1);
    if (!validCount)
        return std::nullopt;

    std::vector<std::string> formatted;
    formatted.reserve(parts.size());
    for (const std::string_view part : parts)
    {
        double number = 0.0;
        if (!ParseGlslFloatLiteral(part, number))
            return std::nullopt;
        formatted.push_back(FormatGlslFloatLiteral(number));
    }
    return std::string(glslType) + "(" + Join(formatted, ", ") + ")";
}

std::string FormatVectorDefaultExpression(std::string_view text, std::string_view glslType, std::size_t arity)
{
    if (text.starts_with(glslType) && IsWrappedInMatchingParens(text.substr(glslType.size())))
    {
        const std::string_view inner = text.substr(glslType.size() + 1, text.size() - glslType.size() - 2);
        if (const std::optional<std::string> formatted = TryFormatNumericTuple(inner, glslType, arity, true))
            return *formatted;
        if (ContainsMalformedGlslFloatSuffix(inner))
            return {};
        return std::string(text);
    }

    if (IsWrappedInMatchingParens(text))
    {
        const std::string_view inner = text.substr(1, text.size() - 2);
        if (const std::optional<std::string> formatted = TryFormatNumericTuple(inner, glslType, arity, true))
            return *formatted;
        return (HasTopLevelComma(inner) || IsMalformedGlslFloatSuffix(inner)) ? std::string{} : std::string(text);
    }

    if (HasTopLevelComma(text))
    {
        if (const std::optional<std::string> formatted = TryFormatNumericTuple(text, glslType, arity, false))
            return *formatted;
        return {};
    }

    double scalar = 0.0;
    if (ParseGlslFloatLiteral(text, scalar))
        return std::string(glslType) + "(" + FormatGlslFloatLiteral(scalar) + ")";
    if (IsMalformedGlslFloatSuffix(text))
        return {};

    return std::string(text);
}

} // namespace

std::string GlslTypeToGraphType(std::string_view glslType)
{
    if (glslType == "float")
        return "float";
    if (glslType == "vec2")
        return "float2";
    if (glslType == "vec3")
        return "float3";
    if (glslType == "vec4")
        return "float4";
    if (glslType == "int" || glslType == "uint")
        return "int";
    if (glslType == "bool")
        return "bool";
    if (glslType == "sampler2D")
        return "texture2d";
    if (glslType == "sampler2DArray")
        return "texture2d_array";
    if (glslType == "samplerCube")
        return "texture_cube";
    return std::string(glslType);
}

std::string GraphTypeToGlslType(std::string_view graphType)
{
    if (graphType == "float")
        return "float";
    if (graphType == "float2")
        return "vec2";
    if (graphType == "float3")
        return "vec3";
    if (graphType == "float4")
        return "vec4";
    if (graphType == "int")
        return "int";
    if (graphType == "bool")
        return "bool";
    if (graphType == "texture2d")
        return "sampler2D";
    if (graphType == "texture2d_array")
        return "sampler2DArray";
    if (graphType == "texture_cube")
        return "samplerCube";
    return std::string(graphType);
}

bool ArePortTypesCompatible(std::string_view sourceGraphType, std::string_view targetGraphType)
{
    if (sourceGraphType.empty() || targetGraphType.empty() || sourceGraphType == "any" ||
        targetGraphType == "any")
        return true;
    if (sourceGraphType == targetGraphType)
        return true;
    if (sourceGraphType == "float" && IsVectorGraphType(targetGraphType))
        return true;
    if (sourceGraphType == "int" && targetGraphType == "float")
        return true;
    return false;
}

std::string BroadcastScalarToVector(std::string_view scalarExpr, std::string_view targetGlslType)
{
    if (targetGlslType == "vec2")
        return "vec2(" + std::string(scalarExpr) + ")";
    if (targetGlslType == "vec3")
        return "vec3(" + std::string(scalarExpr) + ")";
    if (targetGlslType == "vec4")
        return "vec4(" + std::string(scalarExpr) + ")";
    return std::string(scalarExpr);
}

std::string FormatPortDefaultExpression(std::string_view rawDefault, std::string_view glslType)
{
    const std::string_view text = StripMatchingQuotes(rawDefault);
    if (text.empty())
        return {};

    if (glslType == "vec2")
        return FormatVectorDefaultExpression(text, glslType, 2u);
    if (glslType == "vec3")
        return FormatVectorDefaultExpression(text, glslType, 3u);
    if (glslType == "vec4")
        return FormatVectorDefaultExpression(text, glslType, 4u);

    if (HasTopLevelComma(text))
        return {};

    if (glslType == "float")
    {
        double number = 0.0;
        if (ParseGlslFloatLiteral(text, number))
            return FormatGlslFloatLiteral(number);
        if (IsMalformedGlslFloatSuffix(text))
            return {};
        return std::string(text);
    }

    if (glslType == "int")
    {
        if (const std::optional<int64_t> value = ParseInt(text))
            return std::in_range<int>(*value) ? std::to_string(*value) : std::string{};
        return std::string(text);
    }

    if (glslType == "uint")
    {
        if (const std::optional<uint64_t> value = ParseUnsigned(text))
            return std::in_range<uint32_t>(*value) ? (std::to_string(*value) + "u") : std::string{};
        if (ParseInt(text).has_value())
            return {};
        return std::string(text);
    }

    if (glslType == "bool")
    {
        if (EqualsIgnoreCase(text, "true") || text == "1")
            return "true";
        if (EqualsIgnoreCase(text, "false") || text == "0")
            return "false";
        return std::string(text);
    }

    return std::string(text);
}

std::string DefaultSurfacePortExpression(const SgPortMeta& port)
{
    if (port.GlslType == "vec3")
    {
        if (port.Name == "normal")
            return "normalize(sIn.normalWS)";
        if (port.Name == "view" || port.Hint == "view")
            return "normalize(sIn.viewDirWS)";
        if (port.Name == "position" || port.Name == "worldPosition" || port.Hint == "position")
            return "sIn.positionWS";
        if (port.Hint == "normal")
            return "normalize(sIn.normalWS)";
    }
    if (port.GlslType == "vec2" && (port.Name == "uv" || port.Name == "UV0" || port.Hint == "uv"))
        return "sIn.uv0";
    return {};
}

} // namespace GameEngine::ShaderGraph
