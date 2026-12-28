#pragma once

// ShaderPropertyTable: the material properties a shader program declares with
//
//   // @property <type> <name> ["Display Name"] [key=value ...] [flags]
//
// reflected into GPU lane placement, authoring defaults and inspector metadata.
// The table is a pure function of the adapter + surface + vertex-modifier
// sources — identical for every material that uses the program — so it can
// never fragment batching or the shader variant. The declared name is the GLSL
// spelling (Props.<name>), the .material key and the inspector identity.

#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderDeformationEnvelope.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace GameEngine::Mathematics
{
struct Vector4;
}

namespace GameEngine::Rendering
{

enum class ShaderPropertyType : uint8_t
{
    Float,
    Vec2,
    Vec3,
    Vec4,
    Color,
    Bool,
    Int,
    Enum,
};

const char* ShaderPropertyTypeName(ShaderPropertyType type);

// Which producer declared the property. Lanes are packed in this order.
enum class ShaderPropertyOrigin : uint8_t
{
    Adapter,
    Surface,
    VertexModifier,
};

struct ShaderProperty
{
    std::string Name;
    std::string DisplayName; // authored, or derived from Name ("pulseSpeed" -> "Pulse Speed")
    ShaderPropertyType Type = ShaderPropertyType::Float;
    ShaderPropertyOrigin Origin = ShaderPropertyOrigin::Surface;

    // Component defaults. Bool is 0/1, int and enum hold the integer value.
    // Four raw floats, not Mathematics::Vector4: the engine-free shader reflection tool
    // (ShaderReflectCore) compiles this header without the Mathematics module.
    std::array<float, 4> Default{};
    bool HasRange = false;
    float RangeMin = 0.0f;
    float RangeMax = 1.0f;
    std::string Group;
    std::string VisibleIf; // "name", "name=value" or "name!=value"
    std::string Tooltip;
    std::vector<std::string> EnumValues; // enum: labels; the stored value is the index
    bool Hdr = false;
    bool Hidden = false;
    bool HasAlpha = false; // color: four components instead of three

    // Placement in the MaterialGpuParams block. HasLane is false for a keyword
    // bool and for an adapter-declared name that no surface or vertex modifier
    // declares — the adapter then reads a compile-time constant.
    bool HasLane = false;
    uint32_t Lane = 0;
    uint32_t Component = 0;
    uint32_t ByteOffset = 0;
    uint32_t ByteSize = 0;

    // The declaration that won, for diagnostics.
    std::string SourceFile;
    uint32_t SourceLine = 0;

    uint32_t ComponentCount() const;
    // GLSL type of the Props member (color -> vec3/vec4, enum -> int).
    const char* GlslType() const;
};

struct ShaderPropertyDiagnostic
{
    std::string File;
    uint32_t Line = 0;
    std::string Message;

    // "<file>:<line>: <severity>: <message>" — the shape the Shader Errors
    // panel parses into a file:line row.
    std::string Format(const char* severity) const;
};

struct ShaderPropertyTable
{
    std::vector<ShaderProperty> Properties; // declaration order
    std::vector<ShaderPropertyDiagnostic> Errors;
    std::vector<ShaderPropertyDiagnostic> Warnings;
    // True when the surface itself declared at least one property and replaces
    // the fixed lane map. False when the surface reads lanes by name, even when
    // a vertex modifier declares properties.
    bool HasSurfaceDeclarations = false;
    uint32_t LanesUsed = 0;
    // The vertex modifier's @deformationEnvelope, its scaledBy checked against
    // this table. Read whether or not the surface declares properties.
    DeformationEnvelopeDeclaration DeformationEnvelope;

    bool Rejected() const { return !Errors.empty(); }
    const ShaderProperty* Find(std::string_view name) const;
};

// One producer's source text and the file it came from (for diagnostics).
struct ShaderPropertySource
{
    std::string Text;
    std::string File;
    ShaderPropertyOrigin Origin = ShaderPropertyOrigin::Surface;
};

// Parse one producer's `// @property` declarations. Grammar errors land in
// Errors; nothing is packed.
ShaderPropertyTable ParseDeclaredProperties(const ShaderPropertySource& source);

// Parse producers, merge same-name declarations (type conflicts error), and pack lanes first-fit.
// Without surface declarations, lanes before kGenericLaneFirst stay fixed, matching float names
// share their fixed lane, and other modifier properties pack from kGenericLaneFirst.
ShaderPropertyTable BuildShaderPropertyTable(const std::vector<ShaderPropertySource>& sources);

/// Convert a float to int32_t by truncating toward zero without undefined behavior:
/// NaN maps to 0 and values outside the int32_t range saturate to INT32_MIN / INT32_MAX.
int32_t FloatToInt32Clamped(float value);

/// The current value of a declared property: the material's value when `properties` holds
/// the key (coerced to the declared width), otherwise the declared default. Returns true
/// when the material sets the key.
bool ReadDeclaredValue(const MaterialPropertyMap& properties,
                       const ShaderProperty& property, Mathematics::Vector4& out);

/// Coerce a single material value to int32_t for a declared int or enum property,
/// matching the runtime GPU parameter cache. Falls back to FloatToInt32Clamped(defaultFloat)
/// when the variant carries no scalar (e.g. an empty float vector).
int32_t CoerceDeclaredIntValue(const MaterialValue& value, float defaultFloat);

/// The current int32_t value of a declared int or enum property: preserves authored int32_t
/// bits above 2^24 and converts authored floats or defaults via FloatToInt32Clamped.
/// Returns true when `properties` sets the key.
bool ReadDeclaredIntValue(const MaterialPropertyMap& properties,
                          const ShaderProperty& property, int32_t& out);

/// Whether a declared property's row shows for `document`: `expression` is its visibleIf,
/// `name`, `name=value` or `name!=value`. `name` resolves against the declared properties,
/// then alphaMode and lightingModel; an unknown name or an empty expression shows the row.
bool EvaluateVisibleIf(const std::string& expression, const ShaderPropertyTable& table,
                       const MaterialDocument& document);

} // namespace GameEngine::Rendering
