#include "Terrain/TerrainBrush/TerrainBrushBarOverlay.h"

#include "SceneView/SceneViewController.h"
#include "Terrain/TerrainBrush/TerrainBrushBar.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainBrush/TerrainBrushToolStripEntry.h"
#include "Terrain/TerrainRoleMaterials.h"

#include "AssetCore/GUID.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

namespace
{

// What a bar's material list was built from; the list is built again only when it changes.
struct MaterialSource
{
    ECS::EntityHandle Terrain;
    GUID Library;
    bool LibraryResident = false; // a library that loads later renames the roles
    std::array<uint8_t, 4> RoleSlots{};
    bool operator==(const MaterialSource&) const = default;
};

// The view's Terrain Brush while it is the view's active tool; null otherwise.
SceneTools::TerrainBrushTool* ActiveBrush(SceneViewController* controller)
{
    if (!controller || controller->GetActiveRegisteredToolId() != kTerrainBrushToolId)
        return nullptr;
    return static_cast<SceneTools::TerrainBrushTool*>(controller->GetRegisteredTool(kTerrainBrushToolId));
}

std::string_view NameOf(ECS::World& world, ECS::EntityHandle entity)
{
    if (!entity.IsValid() || !world.IsValid(entity))
        return {};
    const auto* name = world.GetComponent<Components::Name>(entity);
    return name ? std::string_view(name->value) : std::string_view{};
}

// The name of the terrain of `zone` when that is not `brushTerrain`, the terrain under the brush; empty when it is.
std::string_view OtherTerrainNameOf(ECS::World& world, ECS::EntityHandle zone, ECS::EntityHandle brushTerrain)
{
    const auto* parent = world.GetComponent<Components::Parent>(zone);
    if (!parent || parent->Entity == brushTerrain)
        return {};
    const std::string_view name = NameOf(world, parent->Entity);
    return name.empty() ? SceneTools::TerrainHandZones::kUnnamedTerrainName : name;
}

} // namespace

struct TerrainBrushBarOverlay::Placed
{
    UIElement::WeakRef<TerrainBrushBar> Bar;
    ViewOverlayCamera Camera;
    MaterialSource Materials;
    bool HasMaterials = false;
    // The name of the material Paint paints, for the bar's caption of a new Hand Paint.
    uint32_t MaterialLayer = 0;
    std::string MaterialName;
    // The bar's target list, filled again each frame into the same storage.
    std::vector<ECS::EntityHandle> Choices;
    std::vector<TerrainBrushBar::Modifier> Modifiers;
};

TerrainBrushBarOverlay::TerrainBrushBarOverlay() = default;

TerrainBrushBarOverlay::~TerrainBrushBarOverlay() = default;

void TerrainBrushBarOverlay::Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& camera)
{
    if (view != ViewOverlayView::Scene)
        return;
    auto bar = std::make_unique<TerrainBrushBar>();
    m_Bars.push_back({UIElement::MakeWeakRef(bar.get()), camera});
    layer.AddChild(std::move(bar));
}

void TerrainBrushBarOverlay::Update()
{
    std::erase_if(m_Bars, [](const Placed& placed) { return placed.Bar.Get() == nullptr; });
    for (Placed& placed : m_Bars)
        UpdateBar(placed);
}

void TerrainBrushBarOverlay::UpdateBar(Placed& placed)
{
    TerrainBrushBar* bar = placed.Bar.Get();
    SceneViewController* controller = placed.Camera ? placed.Camera() : nullptr;
    SceneTools::TerrainBrushTool* brush = ActiveBrush(controller);
    bar->Bind(brush ? &brush->GetSettings() : nullptr);
    if (!brush)
        return;

    ECS::World& world = controller->GetWorld();
    const ECS::EntityHandle terrainEntity = brush->TargetTerrain();
    const auto* terrain = terrainEntity.IsValid() && world.IsValid(terrainEntity)
                              ? world.GetComponent<Components::Terrain>(terrainEntity)
                              : nullptr;
    if (terrain && !brush->GetSettings().IsSculpt())
    {
        const TerrainMaterialLibraryAsset* library = TerrainRoleMaterials::ResolveLibrary(*terrain);
        MaterialSource source{terrainEntity, terrain->MaterialLibraryGuid.ToGuid(), library != nullptr, {}};
        std::copy(std::begin(terrain->LayerRoleSlot), std::end(terrain->LayerRoleSlot), source.RoleSlots.begin());
        const uint32_t layer = brush->GetSettings().GetPaintLayer();
        if (!placed.HasMaterials || !(source == placed.Materials))
            bar->SetMaterials(TerrainRoleMaterials::BuildRoleOptions(*terrain, library));
        if (!placed.HasMaterials || !(source == placed.Materials) || layer != placed.MaterialLayer)
            placed.MaterialName = TerrainRoleMaterials::RoleLabel(*terrain, library, layer);
        placed.Materials = source;
        placed.MaterialLayer = layer;
        placed.HasMaterials = true;
    }
    // A rename in the Hierarchy changes no structure, so the names are read each frame; the bar rebuilds its list
    // only when one changed.
    brush->ListTargetChoices(placed.Choices);
    placed.Modifiers.resize(placed.Choices.size());
    for (size_t index = 0; index < placed.Choices.size(); ++index)
    {
        placed.Modifiers[index].Zone = placed.Choices[index];
        placed.Modifiers[index].Name.assign(NameOf(world, placed.Choices[index]));
        placed.Modifiers[index].Terrain.assign(OtherTerrainNameOf(world, placed.Choices[index], terrainEntity));
    }
    bar->SetModifiers(placed.Modifiers, world.GetEntityHandleRun());
    const SceneTools::TerrainStrokeTarget target = brush->NextStrokeTarget();
    bar->Refresh(target.Surface, target.Zone, NameOf(world, target.Zone), placed.MaterialName);
}

} // namespace GameEngine::Editor
