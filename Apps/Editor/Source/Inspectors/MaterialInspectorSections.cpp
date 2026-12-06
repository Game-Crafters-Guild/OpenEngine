#include "Inspectors/MaterialInspectorSections.h"

#include "Editor/Materials/MaterialBlendMode.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialBlend/MaterialBlend.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"

#include <array>
#include <cstddef>
#include <format>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kPatternSymmetryTooltip =
    "The turns and mirrors that leave the pattern the same. Square: a square grid or square stones, the same "
    "after a quarter turn. Rectangular: a grid of oblong tiles, the same after a half turn or a mirror. "
    "None: brick rows, planks, herringbone and photo textures. A Spline Paving's Blend seam bends the tile "
    "lines of a Square or Rectangular pattern and fades a None pattern.";

constexpr const char* kTextureFilterTooltip =
    "How the material samples its textures. Trilinear: smooth across mip levels and sharp at grazing angles. "
    "Bilinear: no blend between mip levels. Point: the nearest texel, for pixel art. Trilinear, No "
    "Anisotropy: an atlas whose reads stay inside one tile, such as an impostor's views.";

// The Texture Filter row's options, in the enum's order: the filter and the name the row shows.
struct TextureFilterOption
{
    MaterialTextureFilter Filter;
    const char* Label;
};

constexpr TextureFilterOption kTextureFilterOptions[] = {
    {MaterialTextureFilter::Trilinear, "Trilinear"},
    {MaterialTextureFilter::Bilinear, "Bilinear"},
    {MaterialTextureFilter::Point, "Point"},
    {MaterialTextureFilter::TrilinearIsotropic, "Trilinear, No Anisotropy"},
};

constexpr const char* kBlendTooltip =
    "How the material's color mixes with what is behind it. A mesh uses it when Alpha Mode is Blend, and picking "
    "another option sets Alpha Mode to Blend. Particles always use it.";

// Under the row while the material does not draw with Blend; {} is the Alpha Mode row's value. Particle renderers
// draw their material with Blend whatever it says (ParticleMaterials.cpp, BuildParticleRenderMaterialDocument).
constexpr const char* kBlendUnusedNote =
    "Blend has no effect on a mesh while Alpha Mode is {}. Set Alpha Mode to Blend to use it. Particles always "
    "use it.";

struct BlendOption
{
    MaterialRows::MaterialBlendMode Mode;
    const char* Description;
};

// In the order of MaterialBlendMode: AddMaterialBlendRow selects an option by its mode's index.
constexpr std::array<BlendOption, 3> kBlendOptions = {{
    {MaterialRows::MaterialBlendMode::Alpha,
     "Covers what is behind it in proportion to its opacity. For smoke, dust and most transparent surfaces."},
    {MaterialRows::MaterialBlendMode::Premultiplied,
     "Like Alpha, and adds its color at full strength. For textures saved with color already multiplied by "
     "opacity, such as fire and smoke in one texture."},
    {MaterialRows::MaterialBlendMode::Additive,
     "Adds its color, scaled by its opacity, to what is behind it, so it only brightens. For flames, sparks and "
     "glows."},
}};

consteval bool OptionsFollowModeOrder()
{
    for (std::size_t index = 0; index < kBlendOptions.size(); ++index)
        if (static_cast<std::size_t>(kBlendOptions[index].Mode) != index)
            return false;
    return true;
}
static_assert(OptionsFollowModeOrder(), "kBlendOptions lists the modes in the order of MaterialBlendMode");

constexpr const char* kCustomBlendDescription =
    "A blend from the material file that this list does not offer. Edit it in the file.";

constexpr const char* kDeformationTooltip = "What moves the vertices of this material: its shader graph or its "
                                            "vertex modifier file.";

constexpr const char* kEnvelopeTooltip =
    "The deformation envelope: the farthest distance that this material moves a vertex. A vertex modifier file "
    "declares it with '// @deformationEnvelope <meters>'; a shader graph cannot declare it. Culling widens the "
    "bounds of each instance by it, so a moving instance is not culled while a part of it is on screen.";

std::string CustomBlendText(const MaterialBlendState& blend)
{
    return std::format("Blend from the file: srcColor = {}, dstColor = {}, colorOp = {}, srcAlpha = {}, "
                       "dstAlpha = {}, alphaOp = {}. Edit it in the material file, or pick an option to replace it.",
                       MaterialBlendFactorToString(blend.SrcColorFactor),
                       MaterialBlendFactorToString(blend.DstColorFactor), MaterialBlendOpToString(blend.ColorOp),
                       MaterialBlendFactorToString(blend.SrcAlphaFactor),
                       MaterialBlendFactorToString(blend.DstAlphaFactor), MaterialBlendOpToString(blend.AlphaOp));
}

} // namespace

std::unique_ptr<Foldout> MakeMaterialPropertiesFoldout()
{
    auto foldout = std::make_unique<Foldout>();
    foldout->SetTitle("Material Properties");
    foldout->AddClass("material-properties-foldout");
    foldout->AddClass("rp-foldout");
    foldout->GetHeader()->AddClass("material-properties-header");
    foldout->GetContentContainer()->AddClass("material-properties-content");
    foldout->SetExpanded(true);
    return foldout;
}

std::unique_ptr<Foldout> MakeMaterialSection(const std::string& title, bool expanded)
{
    auto section = std::make_unique<Foldout>();
    section->SetTitle(title);
    section->AddClass("rp-foldout");
    section->GetHeader()->AddClass("material-section-header");
    section->GetContentContainer()->AddClass("material-section-content");
    section->SetExpanded(expanded);
    return section;
}

Label* AddMaterialLine(UIElement* parent, const std::string& text)
{
    auto line = std::make_unique<Label>();
    line->AddClass("inspector-text");
    line->AddClass("material-line");
    line->SetText(text);
    Label* raw = line.get();
    parent->AddChild(std::move(line));
    return raw;
}

Label* AddMaterialWarning(UIElement* parent, const std::string& text)
{
    // Not an inspector-text line: the asset view softens that class's colour with a rule more
    // specific than the warning's own, which would turn the warning grey.
    auto line = std::make_unique<Label>();
    line->AddClass("inspector-warning");
    line->AddClass("material-warning");
    line->SetText(text);
    Label* raw = line.get();
    parent->AddChild(std::move(line));
    return raw;
}

Dropdown* AddMaterialPatternSymmetryRow(UIElement* parent, MaterialPatternSymmetry symmetry)
{
    std::vector<Dropdown::Option> options;
    for (const MaterialPatternSymmetry option :
         {MaterialPatternSymmetry::None, MaterialPatternSymmetry::Rectangular, MaterialPatternSymmetry::Square})
    {
        const std::string name = MaterialPatternSymmetryToString(option);
        options.push_back({name, name});
    }
    return InspectorUI::AddDropdownRow(parent, "Pattern Symmetry", options, static_cast<int>(symmetry),
                                       kPatternSymmetryTooltip);
}

Dropdown* AddMaterialTextureFilterRow(UIElement* parent, MaterialTextureFilter filter)
{
    std::vector<Dropdown::Option> options;
    int selected = -1;
    for (const TextureFilterOption& option : kTextureFilterOptions)
    {
        if (option.Filter == filter)
            selected = static_cast<int>(options.size());
        options.push_back({MaterialTextureFilterToString(option.Filter), option.Label});
    }
    return InspectorUI::AddDropdownRow(parent, "Texture Filter", options, selected, kTextureFilterTooltip);
}

Dropdown* AddMaterialBlendRow(UIElement* parent, const MaterialDocument& doc)
{
    const MaterialRows::MaterialBlendMode current = MaterialRows::BlendModeOf(doc.blend);
    std::vector<Dropdown::Option> options;
    for (const BlendOption& blendOption : kBlendOptions)
    {
        Dropdown::Option option;
        option.value = std::string(MaterialRows::BlendModeName(blendOption.Mode));
        option.label = option.value;
        option.description = blendOption.Description;
        options.push_back(std::move(option));
    }
    const bool custom = current == MaterialRows::MaterialBlendMode::Custom;
    if (custom)
    {
        Dropdown::Option option;
        option.value = std::string(MaterialRows::BlendModeName(MaterialRows::MaterialBlendMode::Custom));
        option.label = option.value;
        option.description = kCustomBlendDescription;
        options.push_back(std::move(option));
    }
    Dropdown* dropdown =
        InspectorUI::AddDropdownRow(parent, "Blend", options, static_cast<int>(current), kBlendTooltip);
    // Both notices can show at once (a Custom block on an Opaque or Mask material): the Custom line comes first.
    if (custom)
        InspectorUI::AddNotice(parent, CustomBlendText(*doc.blend), EditorUI::InspectorNotice::Kind::Information);
    const MaterialAlphaMode drawnAlphaMode = Engine::Renderer::GetEffectiveMaterialAlphaMode(doc);
    if (drawnAlphaMode != MaterialAlphaMode::Blend)
        InspectorUI::AddNotice(parent, std::format(kBlendUnusedNote, MaterialAlphaModeToString(drawnAlphaMode)),
                               EditorUI::InspectorNotice::Kind::Information);
    return dropdown;
}

void MakeMaterialRowInactive(const InspectorDrag::SliderWithFloatValueRow& row)
{
    if (row.Row)
        row.Row->SetEnabled(false);
    if (row.Label)
        row.Label->SetEnabled(false);
    if (row.Slider)
        row.Slider->SetEnabled(false);
    if (row.ValueField)
        row.ValueField->SetEnabled(false);
}

void AddMaterialDeformationRows(UIElement* parent, const Engine::Renderer::Material& runtime)
{
    namespace R = Rendering;
    if (!Engine::Renderer::MaterialHasVertexModifier(runtime))
        return;
    const bool fullOutput =
        R::HasKeyword(runtime.GetVariantKey().materialKeywords, R::MaterialKeyword::HasVertexOutputMod);
    // The value names the source of the motion first, so a narrow column still tells a graph from a modifier file.
    if (fullOutput)
        InspectorUI::AddReadoutRow(parent, "Deformation", kDeformationTooltip, "Vertex modifier (whole output)",
                                   "The vertex modifier writes the whole vertex output. The draw path it belongs "
                                   "to culls its own geometry, so the deformation envelope is optional.");
    else if (Engine::Renderer::MaterialModifierIsShaderGraph(runtime))
        InspectorUI::AddReadoutRow(parent, "Deformation", kDeformationTooltip, "Shader graph",
                                   "The shader graph's Vertex Output node moves each vertex position. A shader graph "
                                   "cannot declare a deformation envelope, so culling does not widen the bounds "
                                   "of its instances.");
    else
        InspectorUI::AddReadoutRow(parent, "Deformation", kDeformationTooltip, "Vertex modifier",
                                   "The vertex modifier moves each vertex position. Culling widens the bounds of "
                                   "its instances by the deformation envelope the modifier declares.");

    // A modifier that writes the whole vertex output culls in its own draw path: no envelope row without a declaration.
    const R::DeformationEnvelopeDeclaration& envelope = runtime.GetDeformationEnvelope();
    if (!envelope.Declared && fullOutput)
        return;
    const Engine::Renderer::DeformationMargin margin = Engine::Renderer::ResolveDeformationMargin(runtime);
    std::string text;
    std::string tooltip = margin.Problem;
    if (!envelope.Declared)
        text = "Not declared: no culling margin";
    else if (!margin.Problem.empty())
        text = "Refused: no culling margin";
    else if (envelope.ScaledBy.empty())
    {
        text = std::format("{:g} m", envelope.Meters);
        tooltip = std::format("Culling widens the bounds of each instance by {:g} m.", envelope.Meters);
    }
    else
    {
        text = std::format("{:g} m ({:g} m × {})", margin.Meters, envelope.Meters, envelope.ScaledBy);
        tooltip = std::format("The declared {:g} m times the property {}: culling widens the bounds of each "
                              "instance by {:g} m.",
                              envelope.Meters, envelope.ScaledBy, margin.Meters);
    }
    InspectorUI::AddReadoutRow(parent, "Deformation Envelope", kEnvelopeTooltip, text, tooltip.c_str());
}

} // namespace GameEngine::Editor
