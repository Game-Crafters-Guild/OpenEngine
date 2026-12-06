#include "Editor/Materials/MaterialBlendMode.h"

#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialBlend/MaterialBlend.h"
#include "Rendering/Materials/MaterialDocument.h"

#include <array>

namespace GameEngine::Editor::MaterialRows
{

namespace
{

// The color is already multiplied by its opacity: it is added in full, and the opacity hides what
// is behind it. The alpha channel keeps the default accumulation.
constexpr MaterialBlendState kPremultipliedBlock{MaterialBlendFactor::One, MaterialBlendFactor::OneMinusSrcAlpha};

// The color, scaled by its opacity, is added to what is behind it. The alpha channel keeps the
// default accumulation.
constexpr MaterialBlendState kAdditiveBlock{MaterialBlendFactor::SrcAlpha, MaterialBlendFactor::One};

struct NamedMode
{
    MaterialBlendMode Mode;
    std::string_view Name;
};

constexpr std::array<NamedMode, 4> kNames = {{
    {MaterialBlendMode::Alpha, "Alpha"},
    {MaterialBlendMode::Premultiplied, "Premultiplied"},
    {MaterialBlendMode::Additive, "Additive"},
    {MaterialBlendMode::Custom, "Custom"},
}};

} // namespace

MaterialBlendMode BlendModeOf(const std::optional<MaterialBlendState>& blend)
{
    if (!blend || *blend == MaterialBlendState{})
        return MaterialBlendMode::Alpha;
    if (*blend == kPremultipliedBlock)
        return MaterialBlendMode::Premultiplied;
    if (*blend == kAdditiveBlock)
        return MaterialBlendMode::Additive;
    return MaterialBlendMode::Custom;
}

bool ApplyBlendMode(MaterialDocument& doc, MaterialBlendMode mode)
{
    if (mode == MaterialBlendMode::Custom)
        return false;
    if (doc.alphaMode == MaterialAlphaMode::Blend && BlendModeOf(doc.blend) == mode)
        return false;
    doc.alphaMode = MaterialAlphaMode::Blend;
    switch (mode)
    {
    case MaterialBlendMode::Alpha:
        doc.blend.reset();
        break;
    case MaterialBlendMode::Premultiplied:
        doc.blend = kPremultipliedBlock;
        break;
    case MaterialBlendMode::Additive:
        doc.blend = kAdditiveBlock;
        break;
    case MaterialBlendMode::Custom:
        break;
    }
    return true;
}

std::string_view BlendModeName(MaterialBlendMode mode)
{
    for (const NamedMode& named : kNames)
        if (named.Mode == mode)
            return named.Name;
    return kNames.front().Name;
}

std::optional<MaterialBlendMode> BlendModeFromName(std::string_view name)
{
    for (const NamedMode& named : kNames)
        if (named.Name == name)
            return named.Mode;
    return std::nullopt;
}

} // namespace GameEngine::Editor::MaterialRows
