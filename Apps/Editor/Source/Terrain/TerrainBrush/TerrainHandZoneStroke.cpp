#include "Terrain/TerrainBrush/TerrainHandZoneStroke.h"

#include "EditorChangeNotifications.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "Terrain/TerrainBrush/TerrainBrushTool.h"
#include "Terrain/TerrainRoleMaterials.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

using TerrainECS::TerrainZonePayload;
using TerrainECS::ZoneFootprint;
using TerrainECS::ZonePayloadFormat;

namespace
{

constexpr const char* kStrokeName = "Terrain Brush Stroke";
// The pinned zone's name in a notice when the zone has no Name.
constexpr const char* kPinnedFallbackName = "The pinned modifier";
// The out-of-reach notice's button, and what a click on it does.
constexpr const char* kUseAutoLabel = "Use Auto";
constexpr const char* kUseAutoTooltip = "End the pin. Strokes go where Auto picks.";
// A stroke held out of reach shows the notice again each time this share of the notice's duration passes in held
// time, so it stays up. A held frame counts at most TerrainBrushPointerHold::kMaxDabSeconds (0.25 s), so the next
// show comes after 20 frames or more, and below 2 frames a second the notice can lapse.
constexpr float kNoticeRefreshShare = 0.5f;
constexpr float kNoticeRefreshSeconds =
    kNoticeRefreshShare * std::chrono::duration<float>(kSceneViewActionNoticeDuration).count();

// A zone grows by at least this much past the dab, or by this share of its larger half-extent,
// so a stroke that walks outward regrows the payload a few times and not at every dab.
constexpr float kMinGrowHeadroom = 8.0f;
constexpr float kGrowHeadroomShare = 0.25f;

bool ZoneDebugEnabled()
{
    static const bool enabled = []
    {
        const char* v = std::getenv("GE_TERRAIN_ZONE_DEBUG");
        return v != nullptr && v[0] != '0';
    }();
    return enabled;
}

float GrowHeadroom(const ZoneFootprint& footprint)
{
    return std::max(kMinGrowHeadroom, kGrowHeadroomShare * std::max(footprint.ExtentX, footprint.ExtentZ));
}

HandZoneDab MakeDab(const Mathematics::WorldPosition& hit, const TerrainBrushSettings& settings)
{
    HandZoneDab dab;
    dab.Kind = settings.IsSculpt() ? HandZoneKind::Sculpt : HandZoneKind::Paint;
    dab.PaintLayer = settings.GetPaintLayer();
    dab.X = hit.X;
    dab.Z = hit.Z;
    dab.Radius = settings.GetRadius();
    return dab;
}

// The pinned zone when it serves `dab` on `terrain`, also where it cannot reach the dab. A pin of another handle run,
// of a zone that is gone, or of another terrain, kind or material ends.
ECS::EntityHandle KeepPin(ECS::World& world, ECS::EntityHandle terrain, const HandZoneDab& dab,
                          TerrainBrushSettings& settings)
{
    if (!settings.HasPin())
        return {};
    const ECS::EntityHandle pinned = settings.GetPinnedZone(world.GetEntityHandleRun());
    if (pinned.IsValid() && TerrainHandZones(world).Serves(terrain, pinned, dab))
        return pinned;
    settings.ClearPin();
    return {};
}

// The notice's "Use Auto": ends the brush tool's pin of `pinned` in `run`. It reads the settings at the click, which
// can come after the stroke ends. A pin the user changed since the notice stays.
void EndPin(ECS::EntityHandleRun run, ECS::EntityHandle pinned)
{
    TerrainBrushSettings& settings = TerrainBrushTool::GetSettings();
    if (settings.GetPinnedZone(run) == pinned)
        settings.ClearPin();
}

// Says that the pinned zone cannot take the dab here, with a button that ends the pin.
void ShowPinOutOfReach(ECS::World& world, ECS::EntityHandle pinned)
{
    const auto* name = world.GetComponent<Components::Name>(pinned);
    const std::string_view shown = name ? name->View() : std::string_view(kPinnedFallbackName);
    ShowSceneViewNoticeWithAction(std::string(shown) + " is out of reach here. The brush paints nothing here, and "
                                                       "the pin stays.",
                                  kUseAutoLabel, kUseAutoTooltip,
                                  [run = world.GetEntityHandleRun(), pinned] { EndPin(run, pinned); });
}

ZonePayloadFormat FormatOf(HandZoneKind kind)
{
    return kind == HandZoneKind::Paint ? ZonePayloadFormat::PaintMaskR8 : ZonePayloadFormat::SculptOffsetR32F;
}

// The world-to-texel map of a zone's payload: its center (in meters from the stroke's frame), its yaw and
// its half-extents with the transform's XZ scale, as the bake samples it.
struct ZoneMapping
{
    float PosX = 0.0f, PosZ = 0.0f;
    Mathematics::YawRotation Turn;
    float RectHalfX = 1.0f, RectHalfZ = 1.0f;
    uint32_t Width = 0, Height = 0;

    void WorldToTexel(float wx, float wz, float& tx, float& tz) const
    {
        const Mathematics::Vector2 local = Turn.ToLocal(wx - PosX, wz - PosZ);
        const float u = RectHalfX > 0.0f ? 0.5f + 0.5f * local.x / RectHalfX : 0.5f;
        const float v = RectHalfZ > 0.0f ? 0.5f + 0.5f * local.y / RectHalfZ : 0.5f;
        tx = u * static_cast<float>(Width - 1);
        tz = v * static_cast<float>(Height - 1);
    }

    void TexelToWorld(uint32_t tx, uint32_t tz, float& wx, float& wz) const
    {
        const float u = Width > 1 ? static_cast<float>(tx) / static_cast<float>(Width - 1) : 0.5f;
        const float v = Height > 1 ? static_cast<float>(tz) / static_cast<float>(Height - 1) : 0.5f;
        const Mathematics::Vector2 offset =
            Turn.ToWorld((2.0f * u - 1.0f) * RectHalfX, (2.0f * v - 1.0f) * RectHalfZ);
        wx = PosX + offset.x;
        wz = PosZ + offset.y;
    }
};

ZoneMapping MappingFromFootprint(const ZoneFootprint& footprint, uint32_t width, uint32_t height)
{
    ZoneMapping mapping;
    mapping.PosX = footprint.CenterX;
    mapping.PosZ = footprint.CenterZ;
    mapping.RectHalfX = footprint.ExtentX;
    mapping.RectHalfZ = footprint.ExtentZ;
    mapping.Width = width;
    mapping.Height = height;
    return mapping;
}

ZoneMapping MappingFromRect(const HandZoneRect& rect, const Mathematics::WorldPosition& frame, uint32_t width,
                            uint32_t height)
{
    ZoneMapping mapping;
    mapping.PosX = static_cast<float>(rect.CenterX - frame.X);
    mapping.PosZ = static_cast<float>(rect.CenterZ - frame.Z);
    mapping.Turn = rect.Turn;
    mapping.RectHalfX = rect.HalfX;
    mapping.RectHalfZ = rect.HalfZ;
    mapping.Width = width;
    mapping.Height = height;
    return mapping;
}

// The zone's components and payload as they are now, for the stroke's undo command.
ZoneStrokeState CaptureZoneState(ECS::World& world, TerrainECS::TerrainService& service, ECS::EntityHandle zone,
                                 const GUID& payload)
{
    ZoneStrokeState state;
    state.IsPaint = world.GetComponent<Components::TerrainPaintZone>(zone) != nullptr;
    if (const auto* c = world.GetComponent<Components::TerrainSculptZone>(zone)) state.Sculpt = *c;
    if (const auto* c = world.GetComponent<Components::TerrainPaintZone>(zone)) state.Paint = *c;
    if (const auto* c = world.GetComponent<Components::Transform>(zone)) state.Transform = *c;
    if (const auto* c = world.GetComponent<Components::WorldTransform>(zone)) state.WorldTransform = *c;
    if (const auto* c = world.GetComponent<Components::Name>(zone)) state.Name = *c;
    if (const auto* c = world.GetComponent<Components::Parent>(zone)) state.Parent = *c;
    if (const auto* c = world.GetComponent<Components::HierarchyOrder>(zone)) state.Order = *c;
    if (const TerrainZonePayload* p = service.GetZonePayload(payload)) state.Payload = *p;
    return state;
}

// The name of the material the terrain shades `layer` with, for the name of a Hand Paint.
std::string PaintMaterialName(ECS::World& world, ECS::EntityHandle terrain, uint32_t layer)
{
    const auto* component = world.GetComponent<Components::Terrain>(terrain);
    if (!component)
        return {};
    return TerrainRoleMaterials::RoleLabel(*component, TerrainRoleMaterials::ResolveLibrary(*component), layer);
}

template <typename Zone>
void SetZoneExtent(ECS::World& world, ECS::EntityHandle zone, const ZoneFootprint& footprint)
{
    if (const Zone* current = world.GetComponent<Zone>(zone))
    {
        Zone updated = *current;
        updated.ExtentX = footprint.ExtentX;
        updated.ExtentZ = footprint.ExtentZ;
        world.AddComponentImmediate(zone, updated);
    }
}

} // namespace

TerrainHandZoneStroke::TerrainHandZoneStroke(ECS::World& world, TerrainECS::TerrainService& service,
                                             UndoRedoService* undo, EditorChangeNotifications* notifications)
    : m_World(world), m_Service(service), m_UndoRedo(undo), m_Notifications(notifications)
{
}

bool TerrainHandZoneStroke::Begin(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> selection,
                                  const Mathematics::WorldPosition& hit, TerrainBrushSettings& settings, float seconds)
{
    if (!terrain.IsValid() || !m_World.IsValid(terrain))
        return false;
    if (m_UndoRedo)
        m_UndoRedo->CommitPendingEdit();
    m_Terrain = terrain;
    const HandZoneDab dab = MakeDab(hit, settings);
    TerrainHandZones zones(m_World);
    const ECS::EntityHandle pinned = KeepPin(m_World, terrain, dab, settings);
    if (pinned.IsValid() && !settings.IsNewZoneRequested())
    {
        // The pinned zone takes the stroke at its first dab in reach: Dab writes nothing out of its reach.
        m_Pinned = pinned;
    }
    else
    {
        const ECS::EntityHandle target = zones.StrokeTarget(terrain, zones.ZonesOf(terrain, dab.Kind), pinned,
                                                            selection, dab, settings.IsNewZoneRequested());
        if (target.IsValid())
        {
            UseZone(target, dab);
        }
        else
        {
            CreateZone(dab, hit.Y);
            settings.ClearNewZoneRequest();
        }
    }
    m_Open = true;
    Dab(terrain, hit, settings, seconds);
    return true;
}

void TerrainHandZoneStroke::KeepPinToTerrain(ECS::World& world, const TerrainHandZoneStroke* held,
                                             ECS::EntityHandle pointed, const HandZoneDab& ring,
                                             TerrainBrushSettings& settings)
{
    KeepPin(world, held ? held->m_Terrain : pointed, ring, settings);
}

void TerrainHandZoneStroke::Dab(ECS::EntityHandle terrain, const Mathematics::WorldPosition& hit,
                                const TerrainBrushSettings& settings, float seconds)
{
    if (!m_Open)
        return;
    const HandZoneDab dab = MakeDab(hit, settings);
    TerrainHandZones zones(m_World);
    const bool pinned = IsPinnedBy(settings);
    const bool outOfReach = pinned && (terrain != m_Terrain || !zones.CanTake(m_Terrain, m_Pinned, dab));
    if (outOfReach)
    {
        // A pinned stroke writes the pinned zone or nothing.
        ShowNoticeOutOfReach(seconds);
        return;
    }
    m_LastDabOutOfReach = false;
    if (pinned)
    {
        if (m_Zone != m_Pinned)
        {
            LeaveZone();
            UseZone(m_Pinned, dab);
        }
    }
    else if (!zones.CanTake(m_Terrain, m_Zone, dab))
    {
        // The zone cannot hold the dab inside its bound, or the mode or the material changed: the dab
        // goes into the next zone, and the stroke's zones share one undo entry.
        LeaveZone();
        const ECS::EntityHandle next =
            zones.StrokeTarget(m_Terrain, zones.ZonesOf(m_Terrain, dab.Kind), {}, {}, dab, false);
        if (next.IsValid())
            UseZone(next, dab);
        else
            CreateZone(dab, hit.Y);
    }
    GrowToHold(dab);
    WriteTexels(hit, settings, seconds);
}

bool TerrainHandZoneStroke::End(const TerrainBrushSettings& settings)
{
    if (!m_Open)
        return false;
    m_Open = false;
    // The notice's button takes a click only after the release: the notice gets its full time from here. Its text is
    // true only while the stroke is out of reach and the pin holds.
    if (m_LastDabOutOfReach && IsPinnedBy(settings))
        ShowPinOutOfReach(m_World, m_Pinned);
    const bool recorded = m_UndoRedo && m_World.IsValid(m_Zone) && m_Service.GetZonePayload(m_Payload);
    CloseZone();
    if (m_CompoundOpen)
    {
        m_UndoRedo->EndCompound();
        m_CompoundOpen = false;
    }
    return recorded;
}

bool TerrainHandZoneStroke::IsPinnedBy(const TerrainBrushSettings& settings) const
{
    return m_Pinned.IsValid() && m_World.IsValid(m_Pinned) &&
           settings.GetPinnedZone(m_World.GetEntityHandleRun()) == m_Pinned;
}

void TerrainHandZoneStroke::ShowNoticeOutOfReach(float seconds)
{
    if (m_LastDabOutOfReach)
    {
        m_SecondsSinceNotice += seconds;
        if (m_SecondsSinceNotice < kNoticeRefreshSeconds)
            return;
    }
    m_LastDabOutOfReach = true;
    m_SecondsSinceNotice = 0.0f;
    ShowPinOutOfReach(m_World, m_Pinned);
}

void TerrainHandZoneStroke::UseZone(ECS::EntityHandle zone, const HandZoneDab& dab)
{
    TerrainHandZones zones(m_World);
    m_Zone = zone;
    m_CreatedZone = false;
    float extentX = 0.0f;
    float extentZ = 0.0f;
    GUID payload;
    if (const auto* paint = m_World.GetComponent<Components::TerrainPaintZone>(zone))
    {
        extentX = paint->ExtentX;
        extentZ = paint->ExtentZ;
        payload = paint->PayloadRef.ToGuid();
    }
    else if (const auto* sculpt = m_World.GetComponent<Components::TerrainSculptZone>(zone))
    {
        extentX = sculpt->ExtentX;
        extentZ = sculpt->ExtentZ;
        payload = sculpt->PayloadRef.ToGuid();
    }
    const TerrainECS::ZoneAuthoringSettings bound = TerrainHandZones::Bound(dab.Radius);
    const uint32_t dimX = TerrainECS::PayloadDimForExtent(extentX, bound);
    const uint32_t dimZ = TerrainECS::PayloadDimForExtent(extentZ, bound);
    if (payload.IsNull())
    {
        payload = GUID::Generate();
        if (const auto* paint = m_World.GetComponent<Components::TerrainPaintZone>(zone))
        {
            Components::TerrainPaintZone updated = *paint;
            updated.PayloadRef.Set(payload);
            m_World.AddComponentImmediate(zone, updated);
        }
        else if (const auto* sculpt = m_World.GetComponent<Components::TerrainSculptZone>(zone))
        {
            Components::TerrainSculptZone updated = *sculpt;
            updated.PayloadRef.Set(payload);
            m_World.AddComponentImmediate(zone, updated);
        }
        m_Service.EnsureZonePayload(payload, FormatOf(dab.Kind), dimX, dimZ);
    }
    else if (!m_Service.GetZonePayload(payload))
    {
        m_Service.ResolveZonePayload(payload);
        if (!m_Service.GetZonePayload(payload))
            m_Service.EnsureZonePayload(payload, FormatOf(dab.Kind), dimX, dimZ);
    }
    m_Payload = payload;
    m_Frame = TerrainHandZones::FrameOf(dab);
    m_Growable = zones.AxisAlignedFootprint(zone, m_Frame, m_Footprint);
    m_Before = CaptureZoneState(m_World, m_Service, m_Zone, m_Payload);
}

void TerrainHandZoneStroke::CreateZone(const HandZoneDab& dab, float64 surfaceY)
{
    const TerrainECS::ZoneAuthoringSettings bound = TerrainHandZones::Bound(dab.Radius);
    m_Frame = TerrainHandZones::FrameOf(dab);
    m_Footprint = TerrainECS::FitZoneToDab(static_cast<float>(dab.X - m_Frame.X), static_cast<float>(dab.Z - m_Frame.Z),
                                           dab.Radius, bound);
    const uint32_t dimX = TerrainECS::PayloadDimForExtent(m_Footprint.ExtentX, bound);
    const uint32_t dimZ = TerrainECS::PayloadDimForExtent(m_Footprint.ExtentZ, bound);
    m_Payload = GUID::Generate();
    m_Service.EnsureZonePayload(m_Payload, FormatOf(dab.Kind), dimX, dimZ);
    const std::string material =
        dab.Kind == HandZoneKind::Paint ? PaintMaterialName(m_World, m_Terrain, dab.PaintLayer) : std::string();
    m_Zone = TerrainHandZones(m_World).Create(m_Terrain, dab.Kind, m_Footprint, m_Frame, surfaceY, m_Payload,
                                              dab.PaintLayer, material);
    m_CreatedZone = true;
    m_Growable = true;
    // The undo of the stroke that made a zone removes the zone, so it needs no earlier state.
    m_Before = ZoneStrokeState{};
    if (ZoneDebugEnabled())
        Logger::Log::Info("Zone.Create {} {} center=({:.1f},{:.1f}) extent=({:.1f},{:.1f}) dim={}x{}",
                          dab.Kind == HandZoneKind::Paint ? "paint" : "sculpt", m_Payload.ToString(),
                          m_Frame.X + m_Footprint.CenterX, m_Frame.Z + m_Footprint.CenterZ, m_Footprint.ExtentX,
                          m_Footprint.ExtentZ, dimX, dimZ);
}

void TerrainHandZoneStroke::LeaveZone()
{
    if (!m_Zone.IsValid())
        return;
    if (m_UndoRedo && !m_CompoundOpen)
    {
        m_UndoRedo->BeginCompound(kStrokeName);
        m_CompoundOpen = true;
    }
    CloseZone();
    m_Zone = {};
}

void TerrainHandZoneStroke::CloseZone()
{
    ZoneStrokeState before = std::move(m_Before);
    m_Before = ZoneStrokeState{};
    if (!m_UndoRedo || !m_World.IsValid(m_Zone) || !m_Service.GetZonePayload(m_Payload))
    {
        if (!m_UndoRedo)
            Logger::Log::Warning("TerrainHandZoneStroke: no undo service, so the stroke on {} is not undoable",
                                 m_Payload.ToString());
        return;
    }
    ZoneStrokeState after = CaptureZoneState(m_World, m_Service, m_Zone, m_Payload);
    // The command reverts the entity, its components and the payload, and announces its own structure change.
    m_UndoRedo->CommitAlreadyApplied(std::make_unique<TerrainZoneStrokeCommand>(&m_World, m_Notifications, &m_Service,
                                                                                m_Zone, m_Payload, m_CreatedZone,
                                                                                std::move(before), std::move(after)),
                                     WorldStructureNotifier(m_Notifications, &m_World));
}

void TerrainHandZoneStroke::GrowToHold(const HandZoneDab& dab)
{
    if (!m_Growable)
        return;
    // The dab's center in the footprint's frame.
    const float dabX = static_cast<float>(dab.X - m_Frame.X);
    const float dabZ = static_cast<float>(dab.Z - m_Frame.Z);
    const bool inside = std::abs(dabX - m_Footprint.CenterX) + dab.Radius <= m_Footprint.ExtentX &&
                        std::abs(dabZ - m_Footprint.CenterZ) + dab.Radius <= m_Footprint.ExtentZ;
    if (inside)
        return;
    const TerrainZonePayload* payload = m_Service.GetZonePayload(m_Payload);
    if (!payload)
        return;
    // Grow with headroom when the bound allows it, else just to the dab: CanTake said the dab fits.
    const TerrainECS::ZoneAuthoringSettings bound = TerrainHandZones::Bound(dab.Radius);
    ZoneFootprint grown = m_Footprint;
    if (!TerrainECS::GrowZoneToDab(grown, dabX, dabZ, dab.Radius + GrowHeadroom(m_Footprint), bound))
    {
        grown = m_Footprint;
        if (!TerrainECS::GrowZoneToDab(grown, dabX, dabZ, dab.Radius, bound))
            return;
    }
    const uint32_t width = TerrainECS::PayloadDimForExtent(grown.ExtentX, bound);
    const uint32_t height = TerrainECS::PayloadDimForExtent(grown.ExtentZ, bound);
    m_Service.SetZonePayload(m_Payload, TerrainECS::RegrowPayload(*payload, m_Footprint, grown, width, height));
    SetZoneExtent<Components::TerrainSculptZone>(m_World, m_Zone, grown);
    SetZoneExtent<Components::TerrainPaintZone>(m_World, m_Zone, grown);
    TerrainHandZones(m_World).MoveCenter(m_Zone, m_Frame.X + grown.CenterX, m_Frame.Z + grown.CenterZ);
    if (ZoneDebugEnabled())
        Logger::Log::Info("Zone.Grow {} extent ({:.1f},{:.1f})->({:.1f},{:.1f}) dim={}x{}", m_Payload.ToString(),
                          m_Footprint.ExtentX, m_Footprint.ExtentZ, grown.ExtentX, grown.ExtentZ, width, height);
    m_Footprint = grown;
}

void TerrainHandZoneStroke::WriteTexels(const Mathematics::WorldPosition& hit, const TerrainBrushSettings& settings,
                                        float seconds)
{
    const TerrainZonePayload* payload = m_Service.GetZonePayload(m_Payload);
    if (!payload)
        return;
    const float radius = settings.GetRadius();
    // The texel mapping and the dab's center are in the stroke's frame, the offsets taken in double.
    ZoneMapping map;
    if (m_Growable)
    {
        map = MappingFromFootprint(m_Footprint, payload->Width(), payload->Height());
    }
    else
    {
        HandZoneRect rect;
        if (!TerrainHandZones(m_World).ReadRect(m_Zone, rect))
            return;
        map = MappingFromRect(rect, m_Frame, payload->Width(), payload->Height());
    }
    const Mathematics::Vector3 center = hit - m_Frame;

    // The dab's texel range: all four corners of the dab's world box through the (maybe turned) zone
    // mapping. Two opposite corners under-cover a turned zone, worst at 45 degrees.
    float minTexelX = std::numeric_limits<float>::max();
    float minTexelZ = std::numeric_limits<float>::max();
    float maxTexelX = -std::numeric_limits<float>::max();
    float maxTexelZ = -std::numeric_limits<float>::max();
    for (const float cornerX : {center.x - radius, center.x + radius})
    {
        for (const float cornerZ : {center.z - radius, center.z + radius})
        {
            float tx = 0.0f;
            float tz = 0.0f;
            map.WorldToTexel(cornerX, cornerZ, tx, tz);
            minTexelX = std::min(minTexelX, tx);
            minTexelZ = std::min(minTexelZ, tz);
            maxTexelX = std::max(maxTexelX, tx);
            maxTexelZ = std::max(maxTexelZ, tz);
        }
    }
    const auto lastX = static_cast<int32_t>(payload->Width()) - 1;
    const auto lastZ = static_cast<int32_t>(payload->Height()) - 1;
    const int32_t minTx = std::clamp(static_cast<int32_t>(std::floor(minTexelX)), 0, lastX);
    const int32_t maxTx = std::clamp(static_cast<int32_t>(std::ceil(maxTexelX)), 0, lastX);
    const int32_t minTz = std::clamp(static_cast<int32_t>(std::floor(minTexelZ)), 0, lastZ);
    const int32_t maxTz = std::clamp(static_cast<int32_t>(std::ceil(maxTexelZ)), 0, lastZ);
    if (minTx > maxTx || minTz > maxTz)
        return;

    const bool paint = settings.GetMode() == TerrainBrushMode::Paint;
    const float sign = settings.GetMode() == TerrainBrushMode::Lower ? -1.0f : 1.0f;
    const float invRadius = radius > 0.0f ? 1.0f / radius : 0.0f;
    // A sculpt dab adds height for the time the brush rested here; paint raises the mask
    // toward the opacity and never past it, so a held brush keeps the chosen opacity.
    const float dabHeight = settings.SculptHeight(seconds);
    const float paintOpacity = settings.GetPaintOpacity();
    std::optional<TerrainECS::ZoneTexelWriter> writer = m_Service.EditZoneTexels(m_Payload);
    if (!writer)
        return;
    for (int32_t tz = minTz; tz <= maxTz; ++tz)
    {
        for (int32_t tx = minTx; tx <= maxTx; ++tx)
        {
            float wx = 0.0f;
            float wz = 0.0f;
            map.TexelToWorld(static_cast<uint32_t>(tx), static_cast<uint32_t>(tz), wx, wz);
            const float dx = wx - center.x;
            const float dz = wz - center.z;
            const float dist = std::sqrt(dx * dx + dz * dz);
            if (dist > radius)
                continue;
            const float falloff = Math::SmoothStep(0.0f, 1.0f, 1.0f - dist * invRadius);
            const auto x = static_cast<uint32_t>(tx);
            const auto z = static_cast<uint32_t>(tz);
            if (paint)
            {
                uint8_t& mask = writer->Mask(x, z);
                const float weight = std::max(static_cast<float>(mask), 255.0f * paintOpacity * falloff);
                mask = static_cast<uint8_t>(std::clamp(weight, 0.0f, 255.0f));
            }
            else
            {
                writer->Offset(x, z) += sign * dabHeight * falloff;
            }
        }
    }

    m_Service.NotifyZonePayloadEdited(m_Payload, minTx, minTz, maxTx + 1, maxTz + 1);
    if (ZoneDebugEnabled())
        Logger::Log::Info("Zone.Dab {} texels[{},{}..{},{}] world=({:.1f},{:.1f}) r={:.1f}", m_Payload.ToString(),
                          minTx, minTz, maxTx, maxTz, hit.X, hit.Z, radius);
}

} // namespace GameEngine::Editor::SceneTools
