#include "Terrain/TerrainModifier/TerrainModifierGizmo.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "Core/CpuProfiler.h"
#include "Terrain/TerrainModifier/TerrainModifierGizmoGeometry.h"
#include "TerrainECS/SurfaceHeightQuery.h"

#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/TerrainProvisioning.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "Engine/Rendering/RenderServices.h"
#include "Scene/TerrainPicking.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"

namespace GameEngine::Editor::SceneTools
{

namespace Geo = ModifierGizmoGeometry;

using GameEngine::Components::Terrain;
using GameEngine::Components::TerrainDomain;
using GameEngine::Components::TerrainFlattenEffect;
using GameEngine::Components::TerrainModifierVolume;
using GameEngine::Components::TerrainNoiseEffect;
using GameEngine::Components::TerrainStampEffect;
using GameEngine::Components::TerrainVolumeShape;
using GameEngine::Components::TerrainModifierShape;
using GameEngine::Components::WorldTransform;

namespace
{

// Disc tessellation for footprint rings. Matches LocalVolumeGizmo's ellipse
// resolution so the two gizmos read at the same smoothness.
constexpr std::uint32_t kRingSegments = 48u;

// Footprint outline color (teal) and its dimmer falloff-ring variant.
constexpr Color kFootprintColor{0.20f, 0.85f, 0.78f};
// Draped surface-projection color (amber) — "what it affects" on the ground.
constexpr Color kSurfaceColor{1.00f, 0.78f, 0.25f};
// Placed-but-inert on this planet (a type the sphere bake does not apply yet).
constexpr Color kInertColor{0.62f, 0.62f, 0.66f};

// The active terrain the modifiers apply to, resolved once per Render. Planar
// terrains carry a heightfield the footprint is draped onto; a planet carries a
// radius and its center, the entity's exact position (as the bake and the brush read it).
struct TerrainContext
{
    bool  Valid = false;
    bool  Spherical = false;

    // Planet (Spherical).
    float PlanetRadius = 0.0f;
    Mathematics::WorldPosition PlanetCenter{};
    CBTTerrainECS::CBTRenderFeature* Feature = nullptr;

    // Planar heightfield sampling, shared with the spline fill.
    TerrainECS::SurfaceHeightQuery Planar;
};

// The domain flag and the planet's radius come from the first terrain, as
// CBTTerrainECS::FindActiveTerrain draws it. The planar half (the heightfield the
// footprint drapes onto) is the shared query's terrain under `point`.
TerrainContext ResolveTerrainContext(ECS::World& world, const Mathematics::WorldPosition& point)
{
    TerrainContext ctx{};
    ctx.Planar = TerrainECS::ResolveSurfaceHeightQuery(world, point);

    bool found = false;
    world.Query<ECS::Read<Terrain>, ECS::Read<WorldTransform>>()
        .Each([&](const Terrain& terrain, const WorldTransform& transform)
        {
            if (found)
                return;
            found = true;
            ctx.Valid = true;
            ctx.Spherical = terrain.Domain == TerrainDomain::Spherical;
            ctx.PlanetRadius = terrain.PlanetRadius;
            ctx.PlanetCenter = transform.GetPosition();
        });

    if (ctx.Valid && ctx.Spherical)
    {
        if (auto* rs = EngineCore::GetInstance().GetRenderServices())
            ctx.Feature = rs->GetFeature<CBTTerrainECS::CBTRenderFeature>();
    }
    return ctx;
}

struct Footprint
{
    Geo::FootprintShape Shape = Geo::FootprintShape::Disc;
    Mathematics::WorldPosition Position{}; // the entity's exact position
    float Radius = 0.0f, RectHalfX = 0.0f, RectHalfZ = 0.0f, Falloff = 0.0f, Yaw = 0.0f;
    bool  SphereSupported = false; // does the sphere bake apply this modifier type?
};

// The footprints are 32-bit world geometry, so every planar footprint line draws from the world origin
// (`ToDrawFrame(WorldPosition{})`). The planet ring draws from the planet's center.

// Draw a planar footprint: the authored outline at the entity Y (teal, inner +
// falloff), both of those boundaries draped onto the terrain surface (amber, the
// outer ring at half alpha), and a few vertical spokes tying the inner pair so the
// affected column reads clearly.
void DrawPlanar(GizmoRenderContext& ctx, const TerrainContext& terrain, const Footprint& fp,
                bool selected)
{
    const float alpha = selected ? 1.0f : 0.6f;
    const float thickness = selected ? 2.0f : 1.4f;
    const GizmoPoint worldOrigin = ctx.ToDrawFrame(Mathematics::WorldPosition{});
    const Mathematics::Vector3 position = fp.Position - Mathematics::WorldPosition{};

    const float outerRadius = fp.Radius + std::max(fp.Falloff, 0.0f);
    const float outerHX = fp.RectHalfX + std::max(fp.Falloff, 0.0f);
    const float outerHZ = fp.RectHalfZ + std::max(fp.Falloff, 0.0f);

    // Authored footprint outline at the entity Y (the "where it is" volume).
    {
        const Color color(kFootprintColor.r, kFootprintColor.g, kFootprintColor.b, alpha);
        std::vector<Mathematics::Vector3> lines;
        Geo::AppendPlanarFootprint(lines, fp.Shape, position.x, position.y, position.z, fp.Radius,
                                   fp.RectHalfX, fp.RectHalfZ, fp.Yaw, kRingSegments);
        if (fp.Falloff > 0.0f)
            Geo::AppendPlanarFootprint(lines, fp.Shape, position.x, position.y, position.z, outerRadius,
                                       outerHX, outerHZ, fp.Yaw, kRingSegments);
        if (!lines.empty())
            ctx.DrawColoredLines(worldOrigin, lines.data(), lines.size() / 2u, color, thickness);
    }

    // Affected region draped onto the terrain surface (the "what it affects").
    // Both boundaries drape: the weight leaves 0 at the OUTER edge and reaches full
    // strength at the inner one, and an effect whose only authored quantity is a
    // target inside that ramp (a grass region) is tuned by the outer edge. Half alpha
    // on the outer ring, matching the spherical path.
    std::vector<Mathematics::Vector3> ring, draped;
    bool anyDraped = false;
    const auto drapeRing = [&](float radius, float halfX, float halfZ)
    {
        ring.clear();
        draped.clear();
        Geo::ComputePlanarRingPoints(ring, fp.Shape, position.x, position.y, position.z, radius,
                                     halfX, halfZ, fp.Yaw, kRingSegments);
        draped.reserve(ring.size());
        anyDraped = false;
        for (const Mathematics::Vector3& p : ring)
        {
            // A drawn ring takes a coarse answer (AcceptCoarse): far from the camera the GPU draws a
            // coarse level there too, so the ring lies on the ground the user sees.
            TerrainECS::SurfaceHeightSample sample;
            if (terrain.Planar.SampleHeight(Mathematics::WorldPosition{p.x, 0.0, p.z},
                                            TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample))
            {
                draped.emplace_back(p.x, sample.Height, p.z);
                anyDraped = true;
            }
            else
            {
                draped.push_back(p); // fall back to the authored Y where the surface is absent
            }
        }
    };

    if (fp.Falloff > 0.0f)
    {
        drapeRing(outerRadius, outerHX, outerHZ);
        if (anyDraped)
        {
            const Color outerColor(kSurfaceColor.r, kSurfaceColor.g, kSurfaceColor.b, alpha * 0.5f);
            std::vector<Mathematics::Vector3> outerLines;
            Geo::AppendClosedLoopSegments(outerLines, draped);
            ctx.DrawColoredLines(worldOrigin, outerLines.data(), outerLines.size() / 2u, outerColor, thickness);
        }
    }

    drapeRing(fp.Radius, fp.RectHalfX, fp.RectHalfZ);
    if (anyDraped)
    {
        const Color color(kSurfaceColor.r, kSurfaceColor.g, kSurfaceColor.b, alpha);
        std::vector<Mathematics::Vector3> lines;
        Geo::AppendClosedLoopSegments(lines, draped);
        ctx.DrawColoredLines(worldOrigin, lines.data(), lines.size() / 2u, color, thickness);

        // Vertical spokes at up to four ring points connect the authored footprint
        // to the draped region so the affected column is legible when the entity
        // floats above the surface.
        const Color spokeColor(kFootprintColor.r, kFootprintColor.g, kFootprintColor.b, alpha * 0.6f);
        std::vector<Mathematics::Vector3> spokes;
        const std::size_t n = ring.size();
        const std::size_t step = std::max<std::size_t>(1u, n / 4u);
        for (std::size_t i = 0; i < n; i += step)
        {
            spokes.push_back(ring[i]);
            spokes.push_back(draped[i]);
        }
        if (!spokes.empty())
            ctx.DrawColoredLines(worldOrigin, spokes.data(), spokes.size() / 2u, spokeColor, thickness);
    }
}

// Draw a planet footprint projected radially onto the sphere. Supported types
// (Noise / SculptZone) draw in teal; types the sphere bake does not apply yet
// draw greyed so a placed-but-inert modifier is honest rather than implying it
// affects the terrain.
void DrawSpherical(GizmoRenderContext& ctx, const TerrainContext& terrain, const Footprint& fp,
                   bool selected)
{
    if (terrain.PlanetRadius <= 0.0f || !terrain.Feature)
        return;
    // The ring is built in the frame of the planet's center: the center is 0, and the bake's frame comes from the
    // entity's exact position and the exact center. The lines draw from the center.
    const Mathematics::Vector3 planetCenter = {0.0f, 0.0f, 0.0f};
    const TerrainECS::PlanetModifierFrame frame(fp.Position, terrain.PlanetCenter);
    if (!frame.Valid)
        return; // modifier at the planet centre has no radial direction

    const float alpha = selected ? 1.0f : 0.6f;
    const float thickness = selected ? 2.0f : 1.4f;
    const Color& baseColor = fp.SphereSupported ? kFootprintColor : kInertColor;
    const Color color(baseColor.r, baseColor.g, baseColor.b, alpha);
    const GizmoPoint worldOrigin = ctx.ToDrawFrame(terrain.PlanetCenter);

    // Lift the ring onto the drawn surface; no ring while a page under it is not on the CPU.
    Scene::DrawnPlanetHeight heightAbove{*terrain.Feature};

    const float outerRadius = fp.Radius + std::max(fp.Falloff, 0.0f);
    const float outerHX = fp.RectHalfX + std::max(fp.Falloff, 0.0f);
    const float outerHZ = fp.RectHalfZ + std::max(fp.Falloff, 0.0f);

    std::vector<Mathematics::Vector3> lines;
    Geo::AppendSphereFootprint(lines, planetCenter, frame, terrain.PlanetRadius, fp.Shape,
                               fp.Radius, fp.RectHalfX, fp.RectHalfZ, fp.Yaw, kRingSegments,
                               heightAbove);
    if (heightAbove.Missed)
        return;
    if (fp.Falloff > 0.0f)
    {
        const Color outerColor(baseColor.r, baseColor.g, baseColor.b, alpha * 0.5f);
        std::vector<Mathematics::Vector3> outer;
        Geo::AppendSphereFootprint(outer, planetCenter, frame, terrain.PlanetRadius, fp.Shape,
                                   outerRadius, outerHX, outerHZ, fp.Yaw, kRingSegments,
                                   heightAbove);
        if (!outer.empty() && !heightAbove.Missed)
            ctx.DrawColoredLines(worldOrigin, outer.data(), outer.size() / 2u, outerColor, thickness);
    }
    if (!lines.empty())
        ctx.DrawColoredLines(worldOrigin, lines.data(), lines.size() / 2u, color, thickness);
}

void DrawFootprint(GizmoRenderContext& ctx, const TerrainContext& terrain, const Footprint& fp,
                   bool selected)
{
    if (terrain.Spherical)
        DrawSpherical(ctx, terrain, fp, selected);
    else
        DrawPlanar(ctx, terrain, fp, selected);
}

bool IsEmphasized(ECS::EntityHandle e, const std::vector<ECS::EntityHandle>& selected,
                  ECS::EntityHandle hovered, bool& outSelected)
{
    outSelected = std::find(selected.begin(), selected.end(), e) != selected.end();
    const bool hover = hovered.IsValid() && e == hovered;
    return outSelected || hover;
}

// Paintable zones (SculptZone / PaintZone) are rectangular; their world half-
// extents are the local extents times the transform's XZ scale, matching the
// bake's ExtractXZScale.
template <typename ZoneT>
void DrawZoneModifiers(GizmoRenderContext& ctx, ECS::World& world, const TerrainContext& terrain,
                       const std::vector<ECS::EntityHandle>& selected, ECS::EntityHandle hovered,
                       bool sphereSupported)
{
    world.Query<ECS::Read<ZoneT>, ECS::Read<WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const ZoneT& zone, const WorldTransform& xf)
        {
            bool sel = false;
            if (!IsEmphasized(e, selected, hovered, sel))
                return;
            const float scaleX = Mathematics::Vector3(xf.Basis[0]).Length();
            const float scaleZ = Mathematics::Vector3(xf.Basis[2]).Length();
            Footprint fp{};
            fp.Shape = Geo::FootprintShape::Rect;
            fp.Position = xf.GetPosition();
            fp.RectHalfX = zone.ExtentX * scaleX;
            fp.RectHalfZ = zone.ExtentZ * scaleZ;
            fp.Falloff = zone.Falloff;
            fp.Yaw = TerrainECS::ExtractYaw(xf);
            fp.SphereSupported = sphereSupported;
            DrawFootprint(ctx, terrain, fp, sel);
        });
}

// A modifier volume draws the region its whole effect stack shares. Rect and
// circle shapes draw the same footprint the zones do; spline
// shapes are visualized by the SplineSceneGizmo that already renders the path
// they are bound to, so they are skipped here rather than drawn as a rectangle.
// A global volume is skipped too: it has no boundary, and drawing its authored
// half-extents would show an edge the bake does not have.
//
// Sphere support follows the bake: a volume greys out on a planet unless it
// carries at least one effect the sphere path applies (noise / flatten / stamp)
// with a non-spline shape - the same predicate as IsSphereSupportedModifier.
void DrawModifierVolumes(GizmoRenderContext& ctx, ECS::World& world, const TerrainContext& terrain,
                         const std::vector<ECS::EntityHandle>& selected, ECS::EntityHandle hovered)
{
    world.Query<ECS::Read<TerrainModifierVolume>, ECS::Read<WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const TerrainModifierVolume& vol, const WorldTransform& xf)
        {
            if (vol.Shape == TerrainVolumeShape::SplinePath || vol.Shape == TerrainVolumeShape::SplineArea
                || vol.Shape == TerrainVolumeShape::Global)
                return;
            bool sel = false;
            if (!IsEmphasized(e, selected, hovered, sel))
                return;

            const auto* flatten = world.GetComponent<TerrainFlattenEffect>(e);
            const auto* noise = world.GetComponent<TerrainNoiseEffect>(e);
            const auto* stamp = world.GetComponent<TerrainStampEffect>(e);
            const bool sphereSupported = (flatten && flatten->Enabled) || (noise && noise->Enabled)
                                      || (stamp && stamp->Enabled);

            Footprint fp{};
            fp.Shape = vol.Shape == TerrainVolumeShape::Rectangle ? Geo::FootprintShape::Rect
                                                                 : Geo::FootprintShape::Disc;
            fp.Position = xf.GetPosition();
            fp.Radius = vol.Radius;
            fp.RectHalfX = vol.RectHalfX;
            fp.RectHalfZ = vol.RectHalfZ;
            fp.Falloff = vol.Falloff;
            fp.Yaw = TerrainECS::ExtractYaw(xf);
            fp.SphereSupported = sphereSupported;
            DrawFootprint(ctx, terrain, fp, sel);
        });
}

} // namespace

void TerrainModifierGizmo::SetSelection(const std::vector<GameEngine::ECS::EntityHandle>& entities)
{
    m_SelectedEntities = entities;
}

void TerrainModifierGizmo::SetHovered(GameEngine::ECS::EntityHandle entity)
{
    m_HoveredEntity = entity;
}

void TerrainModifierGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.TerrainModifiers");
    if (m_SelectedEntities.empty() && !m_HoveredEntity.IsValid())
        return;

    ECS::World* world = context.GetWorld();
    if (!world)
        return;

    const ECS::EntityHandle focus = m_HoveredEntity.IsValid() ? m_HoveredEntity : m_SelectedEntities.front();
    const auto* focusTransform = world->GetComponent<WorldTransform>(focus);
    const TerrainContext terrain = ResolveTerrainContext(
        *world, focusTransform ? focusTransform->GetPosition() : Mathematics::WorldPosition{});
    if (!terrain.Valid)
        return;

    DrawModifierVolumes(context, *world, terrain, m_SelectedEntities, m_HoveredEntity);
    // A zone kind the sphere bake does not apply is drawn greyed on a planet.
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        DrawZoneModifiers<TZone>(context, *world, terrain, m_SelectedEntities, m_HoveredEntity,
                                 TerrainECS::TerrainZoneKind<TZone>::SphereSupported);
    });
}

} // namespace GameEngine::Editor::SceneTools
