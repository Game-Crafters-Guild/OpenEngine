#include "ModifierStack/TerrainModifierStack/TerrainModifierStackFrames.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Mathematics/WorldPosition.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/AreaFlatten/AreaReferenceSurfaceCache.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainRoutePolyline.h"

#include <array>
#include <cmath>
#include <span>
#include <vector>

namespace GameEngine::TerrainECS
{

namespace
{

// The key of an anchor: its sectors on X and Z, each in 32 bits.
uint64 FrameKey(const Mathematics::WorldPosition& anchor)
{
    const auto sectorX = static_cast<int32>(std::lround(anchor.X / Mathematics::kWorldSectorSize));
    const auto sectorZ = static_cast<int32>(std::lround(anchor.Z / Mathematics::kWorldSectorSize));
    return (static_cast<uint64>(static_cast<uint32>(sectorX)) << 32u) | static_cast<uint32>(sectorZ);
}

bool IsWorldFrame(const Mathematics::WorldPosition& anchor)
{
    return anchor.X == 0.0 && anchor.Z == 0.0;
}

// The anchor of `mod`'s own frame: the FrameAnchor of its exact position on X and Z, Y 0.
Mathematics::WorldPosition OwnFrameAnchorOf(const ResolvedModifier& mod)
{
    const Mathematics::WorldPosition anchor = mod.ExactPosition.FrameAnchor();
    return Mathematics::WorldPosition{anchor.X, 0.0, anchor.Z};
}

// Moves `mod` into the frame of `anchor`: the position, the spline copy (made again from the entity's spline and
// transform), the route made from that copy, and the box. The area surface is set later from the whole list.
void MoveIntoFrame(ResolvedModifier& mod, const ECS::World& world, SplineECS::SplineService* splines,
                   const Mathematics::WorldPosition& anchor, ModifierStack& stack)
{
    SetFootprintFrame(mod, anchor);
    mod.AreaSurface = nullptr;
    if (mod.ResolvedSpline)
    {
        const auto* splineComp = world.GetComponent<Components::SplineComponent>(mod.Entity);
        const auto* xf = world.GetComponent<Components::WorldTransform>(mod.Entity);
        mod.ResolvedSpline = splines && splineComp && xf
                                 ? AppendWorldSpline(stack.TransformedSplines, *splines, *splineComp, *xf, anchor)
                                 : nullptr;
    }
    if (mod.Route)
    {
        mod.Route = nullptr;
        if (mod.ResolvedSpline)
        {
            RoutePolyline& route = stack.RoutePolylines.emplace_back();
            BuildRoutePolyline(*mod.ResolvedSpline, mod.StationSpacing, mod.Falloff, route);
            mod.Route = &route;
        }
    }
    ComputeModifierBounds(mod);
}

void MoveListIntoFrame(std::vector<ResolvedModifier>& list, const ECS::World& world, SplineECS::SplineService* splines,
                       const Mathematics::WorldPosition& anchor, ModifierStack& stack)
{
    for (ResolvedModifier& mod : list)
        MoveIntoFrame(mod, world, splines, anchor, stack);
}

} // namespace

TerrainModifierStackFrames::TerrainModifierStackFrames()
    : m_OwnFrameAreaSurfaces(std::make_unique<AreaReferenceSurfaceCache>())
{
}

TerrainModifierStackFrames::~TerrainModifierStackFrames() = default;

void TerrainModifierStackFrames::MakeOwnFrames(ModifierStack& gathered, const ECS::World& world,
                                               JobSystem::WorkStealingThreadPool* jobs)
{
    const std::array<std::vector<ResolvedModifier>*, 3> lists{&gathered.AppliedModifiers, &gathered.GrassModifiers,
                                                              &gathered.ColorZones};
    std::vector<ResolvedModifier>& copies = gathered.OwnFrameModifiers;
    copies.clear();
    std::size_t moved = 0;
    for (const std::vector<ResolvedModifier>* list : lists)
        for (const ResolvedModifier& mod : *list)
            moved += IsWorldFrame(OwnFrameAnchorOf(mod)) ? 0u : 1u;
    // The reserve keeps each copy where OwnFrame points.
    copies.reserve(moved);
    SplineECS::SplineService* splines = SplineECS::SplineService::TryGet();
    for (std::vector<ResolvedModifier>* list : lists)
        for (ResolvedModifier& mod : *list)
        {
            const Mathematics::WorldPosition anchor = OwnFrameAnchorOf(mod);
            if (IsWorldFrame(anchor))
            {
                mod.OwnFrame = &mod;
                continue;
            }
            ResolvedModifier& copy = copies.emplace_back(mod);
            MoveIntoFrame(copy, world, splines, anchor, gathered);
            mod.OwnFrame = &copy;
        }
    m_OwnFrameAreaSurfaces->ResolveOwnFrames(world, copies, copies.empty() ? std::span<const ResolvedModifier>{}
                                                                           : gathered.AppliedModifiers,
                                             jobs);
}

void TerrainModifierStackFrames::Reset(const std::shared_ptr<const ModifierStack>& gathered, uint64 contentStamp)
{
    m_Gathered = gathered;
    if (contentStamp == m_ContentStamp)
        return;
    m_ContentStamp = contentStamp;
    m_AreaSurfaces.EraseIf([this](uint64 key, const std::unique_ptr<AreaReferenceSurfaceCache>&) {
        return !m_Frames.Contains(key);
    });
    m_Frames.Clear();
}

void TerrainModifierStackFrames::Ensure(const ECS::World& world, const Mathematics::WorldPosition& anchor,
                                        JobSystem::WorkStealingThreadPool* jobs)
{
    if (IsWorldFrame(anchor) || !m_Gathered)
        return;
    const uint64 key = FrameKey(anchor);
    if (m_Frames.Contains(key))
        return;
    auto stack = std::make_shared<ModifierStack>();
    stack->AppliedModifiers = m_Gathered->AppliedModifiers;
    stack->GrassModifiers = m_Gathered->GrassModifiers;
    stack->ColorZones = m_Gathered->ColorZones;
    stack->ColorZonesStamp = m_Gathered->ColorZonesStamp;
    stack->Gathered = m_Gathered;
    SplineECS::SplineService* splines = SplineECS::SplineService::TryGet();
    MoveListIntoFrame(stack->AppliedModifiers, world, splines, anchor, *stack);
    MoveListIntoFrame(stack->GrassModifiers, world, splines, anchor, *stack);
    MoveListIntoFrame(stack->ColorZones, world, splines, anchor, *stack);
    std::unique_ptr<AreaReferenceSurfaceCache>& areas = m_AreaSurfaces.GetOrInsert(key);
    if (!areas)
        areas = std::make_unique<AreaReferenceSurfaceCache>();
    areas->Resolve(world, stack->AppliedModifiers, jobs);
    m_Frames.InsertOrAssign(key, std::move(stack));
}

const std::shared_ptr<const ModifierStack>& TerrainModifierStackFrames::Find(const Mathematics::WorldPosition& anchor) const
{
    static const std::shared_ptr<const ModifierStack> kEmpty = std::make_shared<const ModifierStack>();
    if (IsWorldFrame(anchor))
        return m_Gathered;
    if (const std::shared_ptr<const ModifierStack>* stack = m_Frames.Find(FrameKey(anchor)))
        return *stack;
    Logger::Log::Warning("TerrainModifierStackFrames: no modifier stack in the frame of anchor ({}, {}). The terrain "
                         "was made after the last modifier update, so this read takes no modifiers until the next "
                         "update.",
                         anchor.X, anchor.Z);
    return kEmpty;
}

} // namespace GameEngine::TerrainECS
