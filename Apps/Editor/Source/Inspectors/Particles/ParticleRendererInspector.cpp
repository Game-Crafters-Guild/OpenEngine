#include "Inspectors/Particles/ParticleRendererInspector.h"

#include "Assets/AssetManager.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Inspectors/DefaultComponentInspector.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/Particles/ParticleSheet/ParticleSheetReference.h"
#include "Inspectors/Particles/ParticleSheet/ParticleSheetRegistration.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/ParticleStack/ParticleStackDocument.h"
#include "Particles/Processors/ParticleTrailProcessor.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/InspectorNotice.h"

#include <array>
#include <format>
#include <memory>
#include <span>
#include <string_view>

namespace GameEngine::ParticleInspectors
{
namespace
{
using Components::ParticleLightingMode;
using Components::ParticleRenderer;

constexpr std::array<std::string_view, 1> kMaterialField = {"Material"};
// The rows of the renderer's own texture sheet; a ready Particle Sheet takes them over.
constexpr std::array<std::string_view, 4> kTextureFields = {"Texture", "Columns", "Rows", "FrameCount"};
constexpr std::array<std::string_view, 4> kPlaybackFields = {"FrameRate", "StartFrame", "Loop", "BlendFrames"};
constexpr std::array<std::string_view, 1> kLightingFields = {"Lighting"};
constexpr std::array<std::string_view, 1> kSheetFields = {"Sheet"};
constexpr std::array<std::string_view, 3> kEmissionFields = {"EmissionTexture", "EmissionColor", "EmissionIntensity"};
constexpr std::array<std::string_view, 4> kOrientationFields = {"Billboard", "InheritScale", "VelocityStretch",
                                                                "DrawOrder"};
constexpr std::array<std::string_view, 1> kMeshFields = {"Meshes"};
constexpr std::array<std::string_view, 10> kTrailFields = {
    "TrailOnly",
    "TrailInheritColor",
    "TrailSizeAffectsWidth",
    "TrailFadeOverLength",
    "TrailWidthMin",
    "TrailWidthMax",
    "TrailAlphaPeak",
    "TrailTextureTile",
    "TrailTextureScaleU",
    "TrailTextureScaleV",
};
constexpr std::array<std::string_view, 3> kVisibilityFields = {
    "RenderLayers",
    "ThinningStart",
    "ThinningEnd",
};

// The renderer values that change which rows the inspector shows.
struct RendererLayout
{
    ParticleLightingMode Lighting = ParticleLightingMode::Unlit;
    ParticleSheetStatus Sheet;
    bool Thins = false;

    bool operator==(const RendererLayout&) const = default;
};

RendererLayout LayoutOf(const ParticleRenderer& renderer)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    const bool lit = renderer.Lighting == ParticleLightingMode::Lit;
    const ParticleSheetStatus sheet =
        lit && assets ? ResolveParticleSheetStatus(*assets, renderer.Sheet.ToGuid()) : ParticleSheetStatus{};
    return {renderer.Lighting, sheet, renderer.ThinningEnd > 0.0f};
}

// Whether the stack the entity's emitter runs records trails. True when that cannot be told yet
// (its stack asset is still loading), so the trail rows stay reachable.
bool EmitterRecordsTrails(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* emitter = world.GetComponent<Components::ParticleEmitter3D>(entity);
    if (!emitter || emitter->Stack.IsNull())
        return false;
    auto* assets = EngineCore::GetInstance().TryGetAssetManager();
    const auto asset =
        assets ? std::dynamic_pointer_cast<Particles::ParticleStackAsset>(assets->GetAsset(emitter->Stack.ToGuid()))
               : nullptr;
    if (!asset || !asset->Document())
        return true;
    for (const auto& phase : asset->Document()->Phases)
        for (const auto& processor : phase.Processors)
            if (processor.Descriptor == &Particles::ParticleTrailProcessor())
                return true;
    return false;
}

void AddFieldRows(const InspectorContext& context, UIElement& parent, std::span<const std::string_view> fields)
{
    InspectorContext rows = context;
    rows.Parent = &parent;
    RenderReflectedFieldRows(rows, ECS::GetComponentTypeId<ParticleRenderer>(), fields);
}

// A section of the reflected rows `fields` names; returns its content, for a note under the rows.
UIElement* AddFieldSection(const InspectorContext& context, std::string_view key, std::string_view title,
                           std::span<const std::string_view> fields)
{
    auto* section = InspectorUI::AddComponentSection(context.Parent, key, title);
    AddFieldRows(context, *section->GetContentContainer(), fields);
    return section->GetContentContainer();
}

// Where a user makes a Particle Sheet, for the notices that ask for one: the create item's menu path, as the menu
// shows it ("Create > Particle Sheet from Textures").
std::string HowToMakeASheet()
{
    return std::format("To make one, select its light maps in the Assets panel, right-click them, and choose {}.",
                       ReplaceAll(std::string(kCreateParticleSheetItemPath), "/", " > "));
}

// That the missing light maps of `sheet` light the particle the same from every side, and which map to pick again.
std::string MissingLightMapsText(const ParticleSheetStatus& sheet, const std::string& name)
{
    const bool missingA = sheet.LightMapA.State != ParticleSheetTexture::Present;
    const bool missingB = sheet.LightMapB.State != ParticleSheetTexture::Present;
    if (missingA && missingB)
        return std::format("Lit the same from every side: {} and {} of {} are missing. Pick both light maps in {}.",
                           NameSheetTexture("Light Map A", sheet.LightMapA),
                           NameSheetTexture("Light Map B", sheet.LightMapB), name, name);
    const std::string_view label = missingA ? "Light Map A" : "Light Map B";
    return std::format("Lit the same from every side: {} of {} is missing. Pick a light map for {} in {}.",
                       NameSheetTexture(label, missingA ? sheet.LightMapA : sheet.LightMapB), name, label, name);
}

// What a loaded sheet gives the particle, by the textures it names.
std::string ReadySheetText(const ParticleSheetStatus& sheet, const std::string& name)
{
    if (!sheet.LightMapsPresent())
        return MissingLightMapsText(sheet, name);
    switch (sheet.ColorTexture.State)
    {
    case ParticleSheetTexture::Present:
        return std::format("The texture, the grid, and the light from each side come from {}.", name);
    case ParticleSheetTexture::Missing:
        return std::format("The grid and the light from each side come from {}. Its color texture is missing.", name);
    case ParticleSheetTexture::Absent:
        break;
    }
    if (sheet.OpacityInLightMapA)
        return std::format("The grid and the light from each side come from {}. It has no color texture: the particles "
                           "take their shape from Light Map A's opacity.",
                           name);
    return std::format("The grid and the light from each side come from {}. It has no color texture, so the particles "
                       "show the material's texture or the procedural shape.",
                       name);
}

// The one notice under a Lit renderer's Sheet row: what its sheet gives it, or that it is lit the same from every side
// and how to change that. A sheet still loading gets none; the inspector rebuilds when it is ready.
void AddSheetNotice(const InspectorContext& context, UIElement& parent, const ParticleSheetStatus& sheet,
                    const AssetMetadata& sheetFile)
{
    using Particles::kParticleSheetName;
    const std::string& name = sheetFile.Name;
    std::string text;
    switch (sheet.Reference)
    {
    case ParticleSheetReference::Loading:
        return;
    case ParticleSheetReference::Ready:
        text = ReadySheetText(sheet, name);
        break;
    case ParticleSheetReference::Unavailable:
        text = sheetFile.Path.empty()
                   ? std::format("Lit the same from every side: its {} is missing. Assign another one. {}",
                                 kParticleSheetName, HowToMakeASheet())
                   : std::format("Lit the same from every side: {} does not load. Open it to see why.", name);
        break;
    case ParticleSheetReference::None:
        text = std::format("Lit the same from every side. To light it from each side, assign a {}. {}",
                           kParticleSheetName, HowToMakeASheet());
        break;
    }
    auto* notice = InspectorUI::AddNotice(&parent, text, EditorUI::InspectorNotice::Kind::Information);
    if (notice && sheet.Reference != ParticleSheetReference::None && context.OpenAsset && !sheetFile.Path.empty())
        notice->SetAction("Open", std::format("Open {}", name),
                          [open = context.OpenAsset, path = sheetFile.Path] { open(path); });
}

// The material, the lighting, the Particle Sheet of a Lit renderer under it (so choosing Lit adds rows below the control
// and moves nothing above it), and the texture sheet rows that a ready sheet does not take over.
void AddMaterialSection(const InspectorContext& context, const ParticleRenderer& renderer, const RendererLayout& layout)
{
    auto* section =
        InspectorUI::AddComponentSection(context.Parent, "ParticleRenderer/Material", "Material and Texture");
    UIElement& rows = *section->GetContentContainer();
    AddFieldRows(context, rows, kMaterialField);
    AddFieldRows(context, rows, kLightingFields);
    if (renderer.Lighting == ParticleLightingMode::Lit)
    {
        AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
        AddFieldRows(context, rows, kSheetFields);
        AddSheetNotice(context, rows, layout.Sheet,
                       assets ? FindParticleSheetMetadata(*assets, renderer.Sheet.ToGuid()) : AssetMetadata{});
        // The layout check rebuilds the inspector once the sheet is loaded.
        if (assets && layout.Sheet.Reference == ParticleSheetReference::Loading)
            assets->LoadAsset(renderer.Sheet.ToGuid(), [](auto) {});
    }
    if (layout.Sheet.Reference != ParticleSheetReference::Ready)
        AddFieldRows(context, rows, kTextureFields);
    AddFieldRows(context, rows, kPlaybackFields);
}

// Rebuilds the inspector when a value that decides which rows it shows changes.
void RefreshWhenLayoutChanges(const InspectorContext& context, const RendererLayout& built)
{
    if (!context.SimulationRefreshCallbacks || !context.RequestInspectorRefresh)
        return;
    context.SimulationRefreshCallbacks->push_back(
        [world = context.World, entity = context.Entity, built, refresh = context.RequestInspectorRefresh,
         requested = false]() mutable
        {
            const auto* current = world ? world->GetComponent<ParticleRenderer>(entity) : nullptr;
            if (requested || !current || LayoutOf(*current) == built)
                return;
            requested = true;
            refresh();
        });
}

void BuildParticleRendererInspector(const InspectorContext& context)
{
    if (!context.Parent || !context.World || !context.Entity.IsValid())
        return;
    const auto* current = context.World->GetComponent<ParticleRenderer>(context.Entity);
    if (!current)
        return;
    const ParticleRenderer renderer = *current;
    const RendererLayout layout = LayoutOf(renderer);
    if (!context.World->HasComponent<Components::ParticleEmitter3D>(context.Entity))
        InspectorUI::AddInfoCard(context.Parent, "Draws the particles of a Particle Emitter on this entity, and this "
                                                 "entity has none.");
    AddMaterialSection(context, renderer, layout);
    AddFieldSection(context, "ParticleRenderer/Emission", "Emission", kEmissionFields);
    AddFieldSection(context, "ParticleRenderer/Orientation", "Orientation", kOrientationFields);
    AddFieldSection(context, "ParticleRenderer/Meshes", "Meshes", kMeshFields);
    if (EmitterRecordsTrails(*context.World, context.Entity))
        AddFieldSection(context, "ParticleRenderer/Trails", "Trails", kTrailFields);
    auto* visibility = AddFieldSection(context, "ParticleRenderer/Visibility", "Visibility", kVisibilityFields);
    if (!layout.Thins)
        InspectorUI::AddTextBlock(visibility, "Thinning: off. Set Thinning End above 0 to thin the particles out with "
                                              "distance.");
    RefreshWhenLayoutChanges(context, layout);
}
} // namespace

void RegisterParticleRendererInspector()
{
    InspectorRegistry::Get().RegisterComponentInspector<ParticleRenderer>(BuildParticleRendererInspector);
}

} // namespace GameEngine::ParticleInspectors
