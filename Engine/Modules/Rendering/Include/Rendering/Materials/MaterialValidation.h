#pragma once

#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderMetaValidation.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <string>
#include <unordered_map>
#include <vector>

namespace GameEngine { namespace Rendering {

struct ShaderProperty;
struct ShaderPropertyTable;

struct MaterialValidationInput
{
    MaterialPropertyMap properties;
    std::vector<std::string> textureNames;
    // Optional explicit bindings (uniformName -> propertyKey).
    std::unordered_map<std::string, std::string> bindings;
    // The material keywords of the material's variant (DeriveBaseVariantKey).
    MaterialKeyword materialKeywords = MaterialKeyword::None;
    // The surface file the material names (MaterialDocument::surfaceShader).
    std::string surfaceShader;
};

/// The adapter reads that the surface does not declare and the material sets to a value other
/// than the default. A key counts only when the variant has the keyword that makes the adapter
/// read it (the forward adapter's own reads). Empty for a surface without declarations: it reads the lanes.
std::vector<const ShaderProperty*> FindIgnoredMaterialKeys(
    const std::vector<ShaderProperty>& declared,
    const MaterialPropertyMap& properties,
    MaterialKeyword materialKeywords);

/// The line that makes a surface declare `property`: "// @property float specularIor".
std::string PropertyDeclarationLine(const ShaderProperty& property);

/// The value the shader uses for an ignored key beside the material's value:
/// "The shader uses 1.5 for "specularIor"; the material says 1.33." The key is quoted, so it reads as a
/// name in any font.
std::string IgnoredValueSentence(const ShaderProperty& property, const MaterialPropertyMap& properties);

/// The sentence before the declaration lines of `count` ignored keys:
/// "To use the material's value, add this line to water.glsl:".
std::string IgnoredKeysLead(const std::string& surfaceShader, size_t count);

/// The line for a key that no declaration names: "Unknown key: tnit. Did you mean tint?".
std::string UnknownKeySentence(const std::string& key, const std::vector<std::string>& declaredNames);

/// One line per document key that no declaration names, with the nearest declared name. Adapter
/// reads, opacity and the other keys the transitional StandardPBR fill writes are exempt. Pass no
/// table for a surface without a declared-property table.
std::vector<std::string> UnknownKeyLines(const std::vector<std::string>& keys,
                                         const std::vector<std::string>& declaredNames,
                                         const ShaderPropertyTable* table);

// Validates a material's declared properties/textures against reflected ShaderMeta.
// Returns ValidationReport with:
// - unknown properties and keys the shader ignores (FindIgnoredMaterialKeys) -> warning
// - missing texture bindings (by name) -> error
ValidationReport ValidateMaterialAgainstMeta(const ShaderMeta& meta,
                                            const MaterialValidationInput& input);

}} // namespace GameEngine::Rendering
