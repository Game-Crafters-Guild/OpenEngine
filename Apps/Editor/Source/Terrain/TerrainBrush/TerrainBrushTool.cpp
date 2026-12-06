#include "Terrain/TerrainBrush/TerrainBrushTool.h"

#include "Terrain/Planet/PlanetSculptStrokeCommand.h"
#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "SceneView/SceneViewController.h"
#include "Scene/TerrainPicking.h"
#include "UndoRedo/UndoRedoService.h"
#include "EditorChangeNotifications.h"

#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/TerrainProvisioning.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h" // World::GetComponent/AddComponentImmediate<T> definitions (cross-DLL)
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::Editor::SceneTools {

using TerrainECS::TerrainService;

namespace {

constexpr float kRayDirEpsilon = 1e-6f;
constexpr float kMaxPickDistance = 100000.0f;

} // namespace

// ---------------------------------------------------------------------------
// TerrainBrushCursorGizmo
// ---------------------------------------------------------------------------
void TerrainBrushCursorGizmo::Render(GizmoRenderContext& context)
{
    if (!Active)
        return;
    // Green = raise, amber = lower, blue = paint.
    Color color(0.35f, 0.9f, 0.4f, 0.9f);
    if (Mode == TerrainBrushMode::Lower)
        color = Color(0.95f, 0.65f, 0.25f, 0.9f);
    else if (Mode == TerrainBrushMode::Paint)
        color = Color(0.4f, 0.6f, 0.95f, 0.9f);
    context.DrawWireCircle(context.ToDrawFrame(Center), Normal, Radius, color, 2.0f);
}

// ---------------------------------------------------------------------------
// TerrainBrushTool
// ---------------------------------------------------------------------------
TerrainBrushTool::TerrainBrushTool(SceneViewController& owner)
    : m_Owner(owner)
{
}

void TerrainBrushTool::OnActivated()
{
    m_IsStroking = false;
    m_Cursor.Active = false;
}

void TerrainBrushTool::OnDeactivated()
{
    ApplyStrokePhase(TerrainStrokePhase::End, Mathematics::WorldPosition{}, 0.0f);
    m_IsStroking = false;
    m_Hold.Release();
    m_Cursor.Active = false;
}

void TerrainBrushTool::OnFrame(std::chrono::steady_clock::time_point now)
{
    // A brush that arrives on a planet in a mode the planet does not take changes to one it takes.
    m_Surface = StrokeSurface();
    s_Settings.KeepToSurface(m_Surface);
    KeepPinToTerrain();
    // The ring follows a size or mode the bar or a key changed while the pointer stood still.
    m_Cursor.Radius = s_Settings.GetRadius();
    m_Cursor.Mode = s_Settings.GetMode();
    // A held brush dabs here once a frame, moving or still, for the time since the frame before.
    Mathematics::WorldPosition point;
    float seconds = 0.0f;
    if (m_Hold.FrameDab(now, point, seconds) && m_IsStroking)
        ApplyStrokePhase(TerrainStrokePhase::Continue, point, seconds);
}

bool TerrainBrushTool::RaycastTerrain(const Mathematics::WorldRay& ray, Mathematics::WorldPosition& outHit,
                                      Mathematics::Vector3& outNormal)
{
    auto* world = &m_Owner.GetWorld();
    if (std::abs(ray.Direction.x) < kRayDirEpsilon && std::abs(ray.Direction.y) < kRayDirEpsilon
        && std::abs(ray.Direction.z) < kRayDirEpsilon)
        return false;

    Scene::TerrainPickHit hit{};
    if (!Scene::RaycastTerrain(ray, *world, kMaxPickDistance, hit))
        return false;
    outHit = hit.Point;
    outNormal = hit.WorldNormal;
    m_PointedTerrain = hit.Entity;
    return true;
}

ECS::EntityHandle TerrainBrushTool::TargetTerrain() const
{
    ECS::World& world = m_Owner.GetWorld();
    if (m_PointedTerrain.IsValid() && world.IsValid(m_PointedTerrain))
        return m_PointedTerrain;
    return CBTTerrainECS::FindActiveTerrainEntity(world);
}

TerrainStrokeSurface TerrainBrushTool::StrokeSurface() const
{
    PlanetSphere planet;
    return IsSphericalPlanet(planet) ? TerrainStrokeSurface::Planet : TerrainStrokeSurface::HandZone;
}

HandZoneDab TerrainBrushTool::DabAtRing() const
{
    HandZoneDab dab;
    dab.Kind = s_Settings.IsSculpt() ? HandZoneKind::Sculpt : HandZoneKind::Paint;
    dab.PaintLayer = s_Settings.GetPaintLayer();
    dab.X = m_Cursor.Center.X;
    dab.Z = m_Cursor.Center.Z;
    dab.Radius = s_Settings.GetRadius();
    return dab;
}

const std::vector<ECS::EntityHandle>& TerrainBrushTool::ZoneList(ECS::EntityHandle terrain, HandZoneKind kind) const
{
    ECS::World& world = m_Owner.GetWorld();
    const ZoneListKey key{&world, world.GetWorldId(), world.GetLifecycleResetGeneration(),
                          world.GetStructuralChangeVersion(), terrain, kind};
    if (!m_ZoneListValid || !(key == m_ZoneListKey))
    {
        m_ZoneList = TerrainHandZones(world).ZonesOf(terrain, kind);
        m_ZoneListKey = key;
        m_ZoneListValid = true;
    }
    return m_ZoneList;
}

TerrainStrokeTarget TerrainBrushTool::NextStrokeTarget() const
{
    if (StrokeSurface() == TerrainStrokeSurface::Planet)
        return {TerrainStrokeSurface::Planet, {}};

    ECS::World& world = m_Owner.GetWorld();
    const HandZoneDab dab = DabAtRing();
    const ECS::EntityHandle terrain = TargetTerrain();
    const std::vector<ECS::EntityHandle>& zoneList = ZoneList(terrain, dab.Kind);
    const ECS::EntityHandle pinned = s_Settings.GetPinnedZone(world.GetEntityHandleRun());
    return {TerrainStrokeSurface::HandZone,
            TerrainHandZones(world).StrokeTarget(terrain, zoneList, pinned, m_Owner.GetSelectedEntities(), dab,
                                                 s_Settings.IsNewZoneRequested())};
}

void TerrainBrushTool::ListTargetChoices(std::vector<ECS::EntityHandle>& out) const
{
    out.clear();
    if (m_Surface == TerrainStrokeSurface::Planet)
        return;
    const HandZoneDab dab = DabAtRing();
    const ECS::EntityHandle terrain = TargetTerrain();
    TerrainHandZones(m_Owner.GetWorld()).ListServing(terrain, ZoneList(terrain, dab.Kind), dab, out);
}

void TerrainBrushTool::KeepPinToTerrain()
{
    if (!s_Settings.HasPin())
        return;
    const TerrainHandZoneStroke* held = m_ZoneStroke ? &*m_ZoneStroke : nullptr;
    TerrainHandZoneStroke::KeepPinToTerrain(m_Owner.GetWorld(), held, TargetTerrain(), DabAtRing(), s_Settings);
}

bool TerrainBrushTool::IsSphericalPlanet(PlanetSphere& outPlanet) const
{
    ECS::World& world = m_Owner.GetWorld();
    // The SAME active-terrain resolver the renderer tunes from, so the brush never sculpts a sphere that the renderer
    // draws as a plane. A degenerate radius takes the sphere path; the solve rejects it and the dab does nothing.
    const ECS::EntityHandle entity = CBTTerrainECS::FindActiveTerrainEntity(world);
    if (!entity.IsValid())
        return false;
    const Components::Terrain& active = *world.GetComponent<Components::Terrain>(entity);
    if (active.Domain != Components::TerrainDomain::Spherical)
        return false;
    outPlanet.Radius = active.PlanetRadius;
    const auto* transform = world.GetComponent<Components::WorldTransform>(entity);
    outPlanet.Center = transform ? transform->GetPosition() : Mathematics::WorldPosition{};
    return true;
}

bool TerrainBrushTool::RaycastPlanet(const Mathematics::WorldRay& ray, const PlanetSphere& planet,
                                     Mathematics::WorldPosition& outHit, Mathematics::Vector3& outNormal) const
{
    // The brush reaches as far as the ray goes.
    constexpr float32 kUnlimitedReach = std::numeric_limits<float32>::max();
    float32 t = 0.0f;
    // On the drawn pages and layers, so the cursor stays on the surface; no page under the ray on the CPU: no hit.
    if (auto* rs = EngineCore::GetInstance().GetRenderServices())
        if (auto* feature = rs->GetFeature<CBTTerrainECS::CBTRenderFeature>())
        {
            Scene::DrawnPlanetHeight height{*feature};
            return Scene::SolvePlanetWorldHit(ray, planet.Center, planet.Radius, kUnlimitedReach, height, t, outHit,
                                              outNormal) &&
                   !height.Missed;
        }
    const auto referenceSphere = [](float32, float32, float32) { return 0.0f; };
    return Scene::SolvePlanetWorldHit(ray, planet.Center, planet.Radius, kUnlimitedReach, referenceSphere, t, outHit,
                                      outNormal);
}

bool TerrainBrushTool::RaycastSurface(const ScenePointerEvent& event, Mathematics::WorldPosition& outHit,
                                     Mathematics::Vector3& outNormal)
{
    PlanetSphere planet;
    if (IsSphericalPlanet(planet))
        return RaycastPlanet(event.Ray, planet, outHit, outNormal);
    return RaycastTerrain(event.Ray, outHit, outNormal);
}

bool TerrainBrushTool::ProbeSurfaceAt(const Mathematics::WorldPosition& worldTarget,
                                      Mathematics::WorldPosition& outHit, Mathematics::Vector3& outNormal)
{
    // Start the planar probe half way up the pick's reach, so it has as much headroom
    // above a raised terrain as it has range to reach one placed below the origin. The
    // pick clips the ray to each terrain's world AABB, so the altitude costs nothing.
    constexpr float kPlanarProbeAltitude = kMaxPickDistance * 0.5f;
    // Planet probes start this multiple of the radius out, so the origin is outside the
    // reference sphere whatever the relief does.
    constexpr float kPlanetProbeRadiusScale = 4.0f;

    PlanetSphere planet;
    if (IsSphericalPlanet(planet))
    {
        // The planet's solve takes the target from its center, subtracted in double and rounded once.
        const Mathematics::Vector3 target = worldTarget - planet.Center;
        const float len = target.Length();
        if (len < 1e-6f)
            return false; // the planet center names no surface direction
        const Mathematics::Vector3 dir = target * (1.0f / len);
        const Mathematics::WorldRay ray{planet.Center + dir * (planet.Radius * kPlanetProbeRadiusScale), dir * -1.0f};
        return RaycastPlanet(ray, planet, outHit, outNormal);
    }

    const Mathematics::WorldRay ray{Mathematics::WorldPosition{worldTarget.X, kPlanarProbeAltitude, worldTarget.Z},
                                    Mathematics::Vector3(0.0f, -1.0f, 0.0f)};
    return RaycastTerrain(ray, outHit, outNormal);
}

bool TerrainBrushTool::ApplyStrokePhase(TerrainStrokePhase phase,
                                        const Mathematics::WorldPosition& surfacePoint, float seconds)
{
    if (phase == TerrainStrokePhase::End)
    {
        // Close whichever model is open rather than re-asking the domain: a stroke must
        // survive a domain flip mid-gesture, and this is the order OnDeactivated uses.
        if (m_SphereStroking)
        {
            m_IsStroking = false;
            return EndSphereStroke();
        }
        if (m_IsStroking)
            return EndZoneStroke();
        return false;
    }

    PlanetSphere planet;
    if (IsSphericalPlanet(planet))
    {
        // The surface point's direction from the planet's center IS the dab direction the viewport pick
        // produces: taken from the exact point in double and rounded once.
        const Mathematics::Vector3F64 point = surfacePoint.ExactOffsetFrom(planet.Center);
        const float64 length = point.Length();
        if (length < 1e-6)
            return false;
        const Mathematics::Vector3 direction(point / length);
        if (phase == TerrainStrokePhase::Begin)
            BeginSphereStroke(); // undo boundary: one Begin..End = one entry
        ApplySphereDab(direction, planet.Radius, seconds);
        return true;
    }

    if (phase == TerrainStrokePhase::Begin)
    {
        BeginZoneStroke(surfacePoint, seconds);
        return m_IsStroking;
    }
    if (!m_ZoneStroke)
        return false;
    m_ZoneStroke->Dab(TargetTerrain(), surfacePoint, s_Settings, seconds);
    m_ActiveZone = m_ZoneStroke->GetActiveZone();
    m_ActivePayload = m_ZoneStroke->GetActivePayload();
    return true;
}

bool TerrainBrushTool::ResolvePlanetLayer(ECS::EntityHandle& outPlanet, uint32& outFaceSamples, float32& outTexel) const
{
    ECS::World& world = m_Owner.GetWorld();
    const ECS::EntityHandle entity = CBTTerrainECS::FindActiveTerrainEntity(world);
    if (!entity.IsValid())
        return false;
    const Components::Terrain& terrain = *world.GetComponent<Components::Terrain>(entity);
    outTexel = terrain.SamplesPerMeter > 0.0f ? 1.0f / terrain.SamplesPerMeter : 0.0f;
    outPlanet = entity;
    outFaceSamples = TerrainECS::PlanetFaceSamples(terrain.PlanetRadius, outTexel);
    return outFaceSamples > 0u;
}

void TerrainBrushTool::ApplySphereDab(const Mathematics::Vector3& hitDir, float planetRadius, float seconds)
{
    // The planet brush raises and lowers; it does not paint.
    if (s_Settings.GetMode() == TerrainBrushMode::Paint || !(planetRadius > 0.0f))
        return;
    auto* svc = TerrainService::TryGet();
    ECS::EntityHandle planet;
    uint32 faceSamples = 0;
    float32 texel = 0.0f;
    if (!svc || !ResolvePlanetLayer(planet, faceSamples, texel))
        return;
    const float32 height = s_Settings.SculptHeight(seconds);
    const float32 amplitude = s_Settings.GetMode() == TerrainBrushMode::Lower ? -height : height;
    svc->ApplyPlanetSculptDab(planet, faceSamples, TerrainECS::PlanetSculptDab(hitDir, s_Settings.GetRadius() / planetRadius, amplitude));
}

void TerrainBrushTool::BeginSphereStroke()
{
    if (m_UndoRedo)
        m_UndoRedo->CommitPendingEdit();

    auto* svc = TerrainService::TryGet();
    if (!svc)
        return;
    uint32 faceSamples = 0;
    float32 texel = 0.0f;
    m_SphereStrokePlanet = {};
    if (ResolvePlanetLayer(m_SphereStrokePlanet, faceSamples, texel))
    {
        if (const std::string refusal = svc->PlanetSculptRefusal(m_SphereStrokePlanet, faceSamples, texel);
            !refusal.empty())
            Logger::Log::Warning("The brush does not edit the planet: {}", refusal);
        svc->BeginPlanetSculptStroke(m_SphereStrokePlanet, faceSamples);
    }
    // Both flags rise together: the End phase closes the stroke by which model is open.
    m_SphereStroking = true;
    m_IsStroking = true;
}

bool TerrainBrushTool::EndSphereStroke()
{
    if (!m_SphereStroking)
        return false;
    m_SphereStroking = false;
    auto* svc = TerrainService::TryGet();
    if (!svc)
        return false;
    // The capture always ends here, so it never reaches into the next stroke. An empty capture
    // (the stroke missed the planet, had no strength or painted) records no undo entry.
    std::vector<PageStreaming::HeightPageLayerPage> before = svc->TakePlanetSculptStroke(m_SphereStrokePlanet);
    if (before.empty() || !m_UndoRedo)
        return false;
    std::vector<PageStreaming::HeightPageLayerPage> after = svc->CopyPlanetSculptPages(m_SphereStrokePlanet, before);
    m_UndoRedo->CommitAlreadyApplied(std::make_unique<Editor::PlanetSculptStrokeCommand>(
        svc, m_SphereStrokePlanet, std::move(before), std::move(after)),
        Editor::WorldStructureNotifier(m_ChangeNotifications, &m_Owner.GetWorld()));
    return true;
}

void TerrainBrushTool::OnPointerEvent(const ScenePointerEvent& event)
{
    // The pointer path's only exclusive job is turning a camera ray into a surface point
    // (and driving the cursor gizmo). The stroke itself — including the planet/planar
    // dispatch — runs in ApplyStrokePhase, which automation drives with the same points.
    Mathematics::WorldPosition hit{};
    Mathematics::Vector3 normal{0.0f, 1.0f, 0.0f};
    const bool hitSurface = RaycastSurface(event, hit, normal);

    if (hitSurface)
    {
        m_Cursor.Center = hit;
        m_Cursor.Normal = normal;
        m_Cursor.Radius = s_Settings.GetRadius();
        m_Cursor.Mode = s_Settings.GetMode();
        m_Cursor.Active = true;
    }
    else
    {
        m_Cursor.Active = false;
    }

    switch (event.phase)
    {
    case PointerPhase::Down:
        if (event.button == PointerButton::Left && hitSurface)
        {
            // The press opens the stroke; height then builds with the time the brush is held (OnFrame).
            ApplyStrokePhase(TerrainStrokePhase::Begin, hit, 0.0f);
            if (m_IsStroking)
                m_Hold.Press(hit);
        }
        break;
    case PointerPhase::Move:
        if (hitSurface)
            m_Hold.Move(hit);
        break;
    case PointerPhase::Up:
        m_Hold.Release();
        ApplyStrokePhase(TerrainStrokePhase::End, hit, 0.0f);
        break;
    }
}

bool TerrainBrushTool::OnKeyEvent(const SceneKeyEvent& event)
{
    // The brush keys take no modifier: a chord such as Ctrl+[ stays the view's and the editor's.
    if (!event.pressed || event.ctrl || event.alt || event.shift)
        return false;
    return s_Settings.ApplyKey(event.keyCode, m_Surface);
}

void TerrainBrushTool::GatherGizmos(GizmoCollector& collector)
{
    collector.AddGizmo(&m_Cursor);
}

void TerrainBrushTool::BeginZoneStroke(const Mathematics::WorldPosition& hit, float seconds)
{
    auto* service = TerrainService::TryGet();
    if (!service)
        return;
    ECS::World& world = m_Owner.GetWorld();
    m_ZoneStroke.emplace(world, *service, m_UndoRedo, m_ChangeNotifications);
    if (!m_ZoneStroke->Begin(TargetTerrain(), m_Owner.GetSelectedEntities(), hit, s_Settings, seconds))
    {
        m_ZoneStroke.reset();
        return;
    }
    m_ActiveZone = m_ZoneStroke->GetActiveZone();
    m_ActivePayload = m_ZoneStroke->GetActivePayload();
    m_IsStroking = true;
}

bool TerrainBrushTool::EndZoneStroke()
{
    m_IsStroking = false;
    if (!m_ZoneStroke)
        return false;
    m_ActiveZone = m_ZoneStroke->GetActiveZone();
    m_ActivePayload = m_ZoneStroke->GetActivePayload();
    const bool recorded = m_ZoneStroke->End(s_Settings);
    m_ZoneStroke.reset();
    return recorded;
}

} // namespace GameEngine::Editor::SceneTools
