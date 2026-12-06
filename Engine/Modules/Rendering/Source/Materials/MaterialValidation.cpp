#include "Rendering/Materials/MaterialValidation.h"

#include "Mathematics/Vector4.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderPropertyTable.h"
#include "Types/FlatSet.h"
#include "Types/FormatNumber.h"
#include "Types/NearestName.h"
#include "Types/StringUtils.h"

#include "Shader/AdapterMaterialReads.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace GameEngine { namespace Rendering {

namespace {

static bool IsTextureLikeDescriptor(uint32_t bindingTypeValue)
{
    // DescriptorBindingMeta::Type holds ShaderMetaBindingType constants (not
    // Rendering::DescriptorType — the two enums order their members differently).
    switch (bindingTypeValue)
    {
    case ShaderMetaBindingType::kSampler:
    case ShaderMetaBindingType::kSampledImage:
    case ShaderMetaBindingType::kStorageImage:
    case ShaderMetaBindingType::kCombinedImageSampler:
        return true;
    default:
        return false;
    }
}

// Engine-provided global resources (shadow map arrays, IBL cubemaps, GTAO,
// scene color/depth, the bindless texture/sampler arrays, ...) follow the
// `ge_` naming convention and are bound by the renderer per pass. A material
// never supplies them, so they must not count as required material textures —
// composed M0 adapters reflect a dozen of these and every material would
// otherwise fail validation with MissingTextureBinding errors.
static bool IsEngineProvidedBinding(const std::string& name)
{
    return name.rfind("ge_", 0) == 0;
}

static void CollectBlockMemberNames(const BlockLayout& block, FlatSet<std::string>& out)
{
    for (const auto& m : block.Members)
    {
        if (!m.Name.empty())
            out.Insert(m.Name);
        // NOTE: nested structs could be flattened later; for now, collect only top-level names.
    }
}

static void AddMaterialPropertyAliases(FlatSet<std::string>& inOutKnown)
{
    // Material v2 (M0) authoring uses user-friendly property names (e.g. "baseColor"),
    // while the composed adapter shaders expose UBO member names (e.g. "uBaseColor")
    // through reflection. Treat these as aliases so validation doesn't spam warnings
    // and the Editor can keep stable, ergonomic property keys.
    if (inOutKnown.Contains("uBaseColor"))
    {
        inOutKnown.Insert("baseColor");
        inOutKnown.Insert("BaseColor");
    }
    if (inOutKnown.Contains("uParams0") ||
        inOutKnown.Contains("uParams1") ||
        inOutKnown.Contains("uParams2") ||
        inOutKnown.Contains("uParams3") ||
        inOutKnown.Contains("uParams4") ||
        inOutKnown.Contains("uParams5") ||
        inOutKnown.Contains("uParams6") ||
        inOutKnown.Contains("uParams7") ||
        inOutKnown.Contains("uParams8"))
    {
        inOutKnown.Insert("gpuFogSimpleNoiseScale");
        inOutKnown.Insert("gpuFogSimplexNoiseScale");
        inOutKnown.Insert("gpuFogVoronoiScale");
        inOutKnown.Insert("gpuFogCombinedNoiseRemap");
        inOutKnown.Insert("gpuFogSimpleNoiseAmount");
        inOutKnown.Insert("gpuFogSimplexNoiseAmount");
        inOutKnown.Insert("gpuFogVoronoiNoiseAmount");
        inOutKnown.Insert("gpuFogRadialMaskPower");
        inOutKnown.Insert("gpuFogSimpleNoiseRemap");
        inOutKnown.Insert("gpuFogSimplexNoiseRemap");
        inOutKnown.Insert("gpuFogVoronoiNoiseRemap");
        inOutKnown.Insert("gpuFogEdgeSoftness");
        inOutKnown.Insert("gpuFogSimpleAnimationX");
        inOutKnown.Insert("gpuFogSimpleAnimationY");
        inOutKnown.Insert("gpuFogSimpleAnimationZ");
        inOutKnown.Insert("gpuFogSimpleAnimationW");
        inOutKnown.Insert("gpuFogSimplexAnimationX");
        inOutKnown.Insert("gpuFogSimplexAnimationY");
        inOutKnown.Insert("gpuFogSimplexAnimationZ");
        inOutKnown.Insert("gpuFogSimplexAnimationW");
        inOutKnown.Insert("gpuFogVoronoiAnimationX");
        inOutKnown.Insert("gpuFogVoronoiAnimationY");
        inOutKnown.Insert("gpuFogVoronoiAnimationZ");
        inOutKnown.Insert("gpuFogVoronoiAnimationW");
        inOutKnown.Insert("gpuFogSurfaceDepthFade");
        inOutKnown.Insert("gpuFogShapeDistortion");
        inOutKnown.Insert("gpuFogWispyNoiseAmount");
        inOutKnown.Insert("gpuFogDetailNoiseAmount");
        inOutKnown.Insert("gpuFogCameraDepthFadeRange");
        inOutKnown.Insert("gpuFogCameraDepthFadeOffset");
        inOutKnown.Insert("windStrength");
        inOutKnown.Insert("windParams");
    }
}

// True when a variant with these keywords reads the adapter key (kAdapterMaterialReads).
bool VariantReadsAdapterKey(const std::string& name, MaterialKeyword materialKeywords)
{
    for (const AdapterMaterialRead& read : kAdapterMaterialReads)
        if (read.Name == name)
            return read.ReadUnder == MaterialKeyword::None || HasKeyword(materialKeywords, read.ReadUnder);
    return true;
}

// A value this close to the declared default in every component is the default: a
// material file stores floats as decimal text.
constexpr float kDefaultValueTolerance = 1e-4f;

// True when the material sets the key to a value other than the declared default.
bool SetsNonDefaultValue(const MaterialPropertyMap& properties, const ShaderProperty& property)
{
    Mathematics::Vector4 value;
    if (!ReadDeclaredValue(properties, property, value))
        return false;
    for (uint32_t component = 0; component < property.ComponentCount(); ++component)
        if (std::fabs(value[component] - property.Default[component]) > kDefaultValueTolerance)
            return true;
    return false;
}

bool IsSurfaceDeclaration(const ShaderProperty& property)
{
    return property.Origin != ShaderPropertyOrigin::Adapter;
}

// These keys switch transmission on (DeriveBaseVariantKey reads a bool only), so they are never unknown keys.
constexpr std::array<std::string_view, 2> kKeywordSwitchKeys{"enableTransmission", "enableTransmissionThick"};

bool IsKeywordSwitchKey(const std::string& key)
{
    return std::find(kKeywordSwitchKeys.begin(), kKeywordSwitchKeys.end(), key) != kKeywordSwitchKeys.end();
}

// "1.5" for a scalar, "0.6, 0.9, 1" for a color or a vector.
std::string FormatComponents(const Mathematics::Vector4& value, uint32_t componentCount)
{
    std::vector<std::string> parts;
    for (uint32_t component = 0; component < componentCount; ++component)
        parts.push_back(FormatFloat(value[component]));
    return Join(parts, ", ");
}

// The surface file a message names, or a plain phrase when the material names none.
std::string SurfaceFileForMessage(const std::string& surfaceShader)
{
    return surfaceShader.empty() ? std::string("the surface file") : surfaceShader;
}

// "user0".."user15" / "userVec0".."userVec3" — the generic lanes, and only
// those: a name like "userScale" is a typo the notice should still report.
bool IsGenericLaneKey(const std::string& key)
{
    if (!key.starts_with("user"))
        return false;
    const LegacyMaterialLane* lane = FindLegacyMaterialLane(key);
    return lane != nullptr && lane->Lane >= kGenericLaneFirst;
}

} // namespace

std::string PropertyDeclarationLine(const ShaderProperty& property)
{
    return std::string("// @property ") + ShaderPropertyTypeName(property.Type) + " " + property.Name;
}

std::string IgnoredValueSentence(const ShaderProperty& property, const MaterialPropertyMap& properties)
{
    const Mathematics::Vector4 shaderValue(property.Default[0], property.Default[1], property.Default[2],
                                           property.Default[3]);
    Mathematics::Vector4 materialValue;
    ReadDeclaredValue(properties, property, materialValue);
    return "The shader uses " + FormatComponents(shaderValue, property.ComponentCount()) + " for \"" + property.Name +
           "\"; the material says " + FormatComponents(materialValue, property.ComponentCount()) + ".";
}

std::string IgnoredKeysLead(const std::string& surfaceShader, size_t count)
{
    const bool one = count == 1;
    return std::string(one ? "To use the material's value, add this line to " :
                             "To use the material's values, add these lines to ") +
           SurfaceFileForMessage(surfaceShader) + ":";
}

std::string UnknownKeySentence(const std::string& key, const std::vector<std::string>& declaredNames)
{
    const std::string nearest = NearestName(key, declaredNames);
    return "Unknown key: " + key + "." + (nearest.empty() ? std::string() : " Did you mean " + nearest + "?");
}

std::vector<std::string> UnknownKeyLines(const std::vector<std::string>& keys,
                                         const std::vector<std::string>& declaredNames,
                                         const ShaderPropertyTable* table)
{
    const MaterialDocument seeded = MaterialDocument::CreateDefaultPBR("");
    std::vector<std::string> lines;
    for (const std::string& key : keys)
    {
        if (key == "opacity" || seeded.properties.count(key) != 0)
            continue;
        // An adapter read is never unknown: the ignored-values notice reports its lost value.
        const ShaderProperty* entry = table ? table->Find(key) : nullptr;
        if (entry && !entry->HasLane)
            continue;
        // On a surface with no declarations the generic-lane keys reach the shader: MaterialRegistry
        // wires user0..15 and userVec0..3 to the lanes it reads. A declared surface replaces that wiring.
        if (!table && IsGenericLaneKey(key))
            continue;
        lines.push_back(UnknownKeySentence(key, declaredNames));
    }
    std::sort(lines.begin(), lines.end());
    return lines;
}

std::vector<const ShaderProperty*> FindIgnoredMaterialKeys(
    const std::vector<ShaderProperty>& declared,
    const MaterialPropertyMap& properties,
    MaterialKeyword materialKeywords)
{
    std::vector<const ShaderProperty*> ignored;
    if (std::none_of(declared.begin(), declared.end(), IsSurfaceDeclaration))
        return ignored;
    for (const ShaderProperty& property : declared)
    {
        if (IsSurfaceDeclaration(property) || property.HasLane)
            continue;
        if (!VariantReadsAdapterKey(property.Name, materialKeywords))
            continue;
        if (SetsNonDefaultValue(properties, property))
            ignored.push_back(&property);
    }
    return ignored;
}

ValidationReport ValidateMaterialAgainstMeta(const ShaderMeta& meta,
                                            const MaterialValidationInput& input)
{
    ValidationReport report{};

    FlatSet<std::string> materialTextures;
    for (const std::string& textureName : input.textureNames)
        materialTextures.Insert(textureName);

    // Gather material-relevant texture binding names from descriptor sets.
    FlatSet<std::string> knownTextureBindings;
    for (const auto& set : meta.Sets)
    {
        for (const auto& b : set.Bindings)
        {
            if (IsTextureLikeDescriptor(b.Type) && !b.Name.empty() && !IsEngineProvidedBinding(b.Name))
            {
                knownTextureBindings.Insert(b.Name);
            }
        }
    }

    // Missing textures -> error
    for (const auto& requiredName : knownTextureBindings)
    {
        if (!materialTextures.Contains(requiredName))
        {
            ValidationIssue iss{};
            iss.Severity = IssueSeverity::Error;
            iss.Code = "MissingTextureBinding";
            iss.Message = "Material is missing texture binding '" + requiredName + "'";
            report.Issues.push_back(std::move(iss));
        }
    }

    // Unknown textures -> warning
    for (const auto& provided : materialTextures)
    {
        if (!provided.empty() && !knownTextureBindings.Contains(provided))
        {
            ValidationIssue iss{};
            iss.Severity = IssueSeverity::Warning;
            iss.Code = "UnknownTextureBinding";
            iss.Message = "Material provides texture '" + provided + "' but shader does not declare a matching binding";
            report.Issues.push_back(std::move(iss));
        }
    }

    // Gather known property names (best-effort).
    FlatSet<std::string> knownProperties;
    for (const auto& sc : meta.SpecConstants)
    {
        if (!sc.Name.empty())
            knownProperties.Insert(sc.Name);
    }
    for (const auto& pc : meta.PushConstants)
    {
        CollectBlockMemberNames(pc.Block, knownProperties);
    }
    for (const auto& set : meta.Sets)
    {
        for (const auto& b : set.Bindings)
        {
            if (b.Block.has_value())
            {
                CollectBlockMemberNames(*b.Block, knownProperties);
            }
        }
    }
    AddMaterialPropertyAliases(knownProperties);

    // The `// @property` declarations are the key set of a declared surface and its typo suggestions.
    // A laneless declaration is an adapter read: FindIgnoredMaterialKeys decides if its value is lost.
    std::vector<std::string> declaredNames;
    FlatSet<std::string> lanelessDeclared;
    for (const auto& p : meta.DeclaredProperties)
    {
        if (p.Name.empty())
            continue;
        if (p.HasLane)
        {
            knownProperties.Insert(p.Name);
            declaredNames.push_back(p.Name);
        }
        else
        {
            lanelessDeclared.Insert(p.Name);
        }
    }

    // Treat explicitly-bound property keys as known when the target uniform exists.
    // This avoids warnings when users author with ergonomic names and map them to
    // shader variables via the MaterialDocument bindings.
    if (!knownProperties.Empty() && !input.bindings.empty())
    {
        for (const auto& kv : input.bindings)
        {
            const std::string& uniform = kv.first;
            const std::string& propKey = kv.second;
            if (uniform.empty() || propKey.empty())
                continue;
            if (knownProperties.Contains(uniform))
                knownProperties.Insert(propKey);
        }
    }

    for (const ShaderProperty* ignored :
         FindIgnoredMaterialKeys(meta.DeclaredProperties, input.properties, input.materialKeywords))
    {
        ValidationIssue iss{};
        iss.Severity = IssueSeverity::Warning;
        iss.Code = "IgnoredMaterialProperty";
        // The declaration line ends the message, so a copy of it carries no period.
        iss.Message = IgnoredValueSentence(*ignored, input.properties) + " " + IgnoredKeysLead(input.surfaceShader, 1) +
                      " " + PropertyDeclarationLine(*ignored);
        report.Issues.push_back(std::move(iss));
    }

    // Unknown properties -> warning (only when we actually have any reflected property names).
    if (!knownProperties.Empty())
    {
        for (const auto& entry : input.properties)
        {
            const std::string& prop = entry.first;
            if (prop.empty())
                continue;
            if (knownProperties.Contains(prop) || lanelessDeclared.Contains(prop))
                continue;
            ValidationIssue iss{};
            iss.Severity = IssueSeverity::Warning;
            iss.Code = "UnknownMaterialProperty";
            if (IsKeywordSwitchKey(prop))
            {
                if (std::holds_alternative<bool>(entry.second))
                    continue;
                iss.Code = "SwitchKeyNotABool";
                iss.Message = prop + " takes true or false; another value counts as false.";
            }
            else
            {
                iss.Message = declaredNames.empty()
                                  ? "Material property '" + prop + "' is not declared in shader reflection"
                                  : UnknownKeySentence(prop, declaredNames);
            }
            report.Issues.push_back(std::move(iss));
        }
    }

    return report;
}

}} // namespace GameEngine::Rendering
