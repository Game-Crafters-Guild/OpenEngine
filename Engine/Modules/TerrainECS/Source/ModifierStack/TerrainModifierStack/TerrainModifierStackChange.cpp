#include "ModifierStack/TerrainModifierStack/TerrainModifierStackChange.h"

#include "ModifierStack/TerrainModifierHeightPools.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "TerrainECS/TerrainService.h"

#include "Mathematics/Rect.h"
#include "Mathematics/WorldBounds.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <limits>
#include <vector>

namespace GameEngine::TerrainECS
{

namespace
{

constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();

// The longest chord of one box along a band, in meters: a box is wider than the band by it.
constexpr float32 kBandBoxStepMeters = 2.0f;

// The part of `box` inside `limits`. Inverted when they do not meet, which GroundDirt::Add skips.
Mathematics::WorldBounds CutTo(const Mathematics::WorldBounds& box, const Mathematics::WorldBounds& limits)
{
    return {Mathematics::WorldPosition::Max(box.Min, limits.Min), Mathematics::WorldPosition::Min(box.Max, limits.Max)};
}

// Adds ground to the lists of a change that it belongs to.
struct ChangeSink
{
    ModifierListChange& Change;
    bool MovesHeights = false;

    void Add(const Mathematics::WorldBounds& box)
    {
        Change.Ground.Add(box);
        if (MovesHeights)
            Change.Heights.Add(box);
    }

    // `rects` hold world X and, as Y, world Z.
    void AddRects(const std::vector<Mathematics::Rect>& rects, const Mathematics::WorldBounds& limits)
    {
        for (const Mathematics::Rect& rect : rects)
            Add(CutTo({{rect.X, 0.0, rect.Y}, {rect.Right(), 0.0, rect.Bottom()}}, limits));
    }
};

// Near the origin the bake reads a curve in the frame of anchor 0, the frame of the gathered stack. Farther out it
// reads another copy, for which the gathered copy cannot answer.
bool ReadsTheGatheredCurve(const ResolvedModifier& mod)
{
    return BoxInNearBand(mod.BoundsMinX, mod.BoundsMinZ, mod.BoundsMaxX, mod.BoundsMaxZ);
}

// Adds the ground of `mod` inside `limits`: along its curve for a band, else its bounds.
void AddGroundOf(const ResolvedModifier& mod, const Mathematics::WorldBounds& limits, ChangeSink sink)
{
    const Mathematics::WorldBounds bounds = CutTo(ExactModifierBox(mod), limits);
    if (bounds.Min.X > bounds.Max.X || bounds.Min.Z > bounds.Max.Z)
        return;
    std::vector<Mathematics::Rect> rects;
    if (ReadsTheGatheredCurve(mod) && AppendSplineBandBoxes(mod, kBandBoxStepMeters, rects))
        sink.AddRects(rects, bounds);
    else
        sink.Add(bounds);
}

void AddWhole(const ResolvedModifier& mod, ChangeSink sink)
{
    AddGroundOf(mod, ExactModifierBox(mod), sink);
}

// Adds the ground along the segments that a changed control point shapes, for a band of which nothing else changed.
// False, with nothing added, for another footprint or when the number of points changed. Also false for a band that
// reads the stations of its route: they divide the whole curve evenly, so one changed point moves them all.
bool AddChangedSegments(const ResolvedModifier& before, const ResolvedModifier& after, ChangeSink sink)
{
    if (!ReadsTheGatheredCurve(before) || !ReadsTheGatheredCurve(after) ||
        (after.Route && ReadsRouteStations(after)))
        return false;
    std::vector<Mathematics::Rect> beforeRects;
    std::vector<Mathematics::Rect> afterRects;
    if (!AppendChangedBandBoxes(before, after, kBandBoxStepMeters, beforeRects, afterRects))
        return false;
    sink.AddRects(beforeRects, ExactModifierBox(before));
    sink.AddRects(afterRects, ExactModifierBox(after));
    return true;
}

// Adds the texels of `after`'s zone that were written since `before` read them. Adds the whole zone after a whole
// replacement, and when it reads another payload or its payload is absent.
void AddZoneStroke(const ResolvedModifier& before, const ResolvedModifier& after, const TerrainService& service,
                   ChangeSink sink)
{
    TerrainService::ZonePayloadRepair repair;
    repair.Whole = true;
    if (before.PayloadGuid == after.PayloadGuid)
        repair = service.ZonePayloadRepairSince(after.PayloadGuid, before.DataVersion);
    if (repair.Whole || repair.Width < 2 || repair.Height < 2)
        sink.Add(ExactModifierBox(after));
    else if (!repair.Texels.IsEmpty())
        sink.Add(ZoneTexelsBox(after, repair.Texels, repair.Width, repair.Height));
}

struct EntryKey
{
    uint64 Entity = 0;
    ResolvedModifier::Type ModType{};
    std::size_t Index = 0;

    friend bool operator<(const EntryKey& a, const EntryKey& b)
    {
        return a.Entity != b.Entity ? a.Entity < b.Entity : a.ModType < b.ModType;
    }
};

// For each entry of `after`, the entry of `before` of the same entity and type, or kNone. An entity gives a list at
// most one entry of a type.
std::vector<std::size_t> MatchEntries(std::span<const ResolvedModifier> before, std::span<const ResolvedModifier> after)
{
    std::vector<EntryKey> keys;
    keys.reserve(before.size());
    for (std::size_t i = 0; i < before.size(); ++i)
        keys.push_back(EntryKey{before[i].Entity.Bits(), before[i].ModType, i});
    std::sort(keys.begin(), keys.end());
    std::vector<std::size_t> matches(after.size(), kNone);
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        const EntryKey key{after[i].Entity.Bits(), after[i].ModType, 0};
        const auto found = std::lower_bound(keys.begin(), keys.end(), key);
        if (found != keys.end() && !(key < *found))
            matches[i] = found->Index;
    }
    return matches;
}

// The bake order of a list: each entry, and each height pool directly after its last member.
struct WriterOrder
{
    std::vector<HeightPoolSlot> Pools;
    std::vector<std::size_t> PlaceOfEntry;
    std::vector<std::size_t> PlaceOfPool;
    std::size_t Count = 0;

    explicit WriterOrder(std::span<const ResolvedModifier> modifiers)
        : Pools(FindHeightPools(modifiers))
    {
        PlaceOfEntry.reserve(modifiers.size());
        PlaceOfPool.reserve(Pools.size());
        for (std::size_t i = 0; i < modifiers.size(); ++i)
        {
            PlaceOfEntry.push_back(Count++);
            while (PlaceOfPool.size() < Pools.size() && Pools[PlaceOfPool.size()].LastMember == i)
                PlaceOfPool.push_back(Count++);
        }
    }

    // The place of the pool that is the same as `pool`, or kNone.
    std::size_t PlaceOf(const HeightPoolSlot& pool) const
    {
        for (std::size_t i = 0; i < Pools.size(); ++i)
            if (Pools[i].Kind == pool.Kind && Pools[i].Group == pool.Group)
                return PlaceOfPool[i];
        return kNone;
    }
};

// Marks the writers that keep their order: the longest run of `oldPlaces` that ascends. Of two writers that swapped
// places at least one is outside it.
std::vector<bool> WritersInTheOldOrder(std::span<const std::size_t> oldPlaces)
{
    // tails[n] is the writer that ends the run of n + 1 writers with the lowest old place; previous links the runs.
    std::vector<std::size_t> tails;
    std::vector<std::size_t> previous(oldPlaces.size(), kNone);
    for (std::size_t i = 0; i < oldPlaces.size(); ++i)
    {
        if (oldPlaces[i] == kNone)
            continue;
        const auto place =
            std::lower_bound(tails.begin(), tails.end(), oldPlaces[i],
                             [&oldPlaces](std::size_t tail, std::size_t old) { return oldPlaces[tail] < old; });
        if (place != tails.begin())
            previous[i] = *(place - 1);
        if (place == tails.end())
            tails.push_back(i);
        else
            *place = i;
    }
    std::vector<bool> kept(oldPlaces.size(), false);
    for (std::size_t i = tails.empty() ? kNone : tails.back(); i != kNone; i = previous[i])
        kept[i] = true;
    return kept;
}

// True when an effect of `mod` is a member of `pool`.
bool HasMemberIn(const ResolvedModifier& mod, const HeightPoolSlot& pool)
{
    return mod.ModType == ResolvedModifier::Type::Volume &&
           std::any_of(mod.Effects.begin(), mod.Effects.end(), [&pool](const ResolvedEffect& fx) { return pool.Holds(fx); });
}

// True when `mod` writes heights at its own place in the order, not only through a pool.
bool WritesHeightsInPlace(const ResolvedModifier& mod)
{
    if (mod.ModType != ResolvedModifier::Type::Volume)
        return mod.ModType == ResolvedModifier::Type::SculptZone;
    return std::any_of(mod.Effects.begin(), mod.Effects.end(), [](const ResolvedEffect& fx) {
        return !ResolvedEffect::IsSplat(fx.EffectKind) && fx.EffectKind != ResolvedEffect::Kind::GroundClaim && !IsPooled(fx);
    });
}

// The order of the writers of `after` against that of `before`.
struct OrderChange
{
    WriterOrder Before;
    WriterOrder After;
    std::vector<std::size_t> OldPlaces; // by the place in After: the place in Before, or kNone
    std::vector<bool> Kept;             // by the place in After

    OrderChange(std::span<const ResolvedModifier> before, std::span<const ResolvedModifier> after,
                std::span<const std::size_t> matches)
        : Before(before)
        , After(after)
        , OldPlaces(After.Count, kNone)
    {
        for (std::size_t i = 0; i < matches.size(); ++i)
            if (matches[i] != kNone)
                OldPlaces[After.PlaceOfEntry[i]] = Before.PlaceOfEntry[matches[i]];
        for (std::size_t pool = 0; pool < After.Pools.size(); ++pool)
            OldPlaces[After.PlaceOfPool[pool]] = Before.PlaceOf(After.Pools[pool]);
        Kept = WritersInTheOldOrder(OldPlaces);
    }

    bool Swapped(std::size_t a, std::size_t b) const
    {
        return OldPlaces[a] != kNone && OldPlaces[b] != kNone && (a < b) != (OldPlaces[a] < OldPlaces[b]);
    }
};

// Adds the ground that the pool `pool` of `after` shares with every writer it swapped places with. A pool applies after
// its last member, so a new or a removed last member moves it for all its members.
void AddPassedGround(std::span<const ResolvedModifier> after, const OrderChange& order, std::size_t pool, ChangeSink sink)
{
    const HeightPoolSlot& moved = order.After.Pools[pool];
    const std::size_t place = order.After.PlaceOfPool[pool];
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        bool passed = WritesHeightsInPlace(after[i]) && order.Swapped(place, order.After.PlaceOfEntry[i]);
        for (std::size_t other = 0; !passed && other < order.After.Pools.size(); ++other)
            passed = order.Swapped(place, order.After.PlaceOfPool[other]) && HasMemberIn(after[i], order.After.Pools[other]);
        if (!passed)
            continue;
        for (const ResolvedModifier& member : after)
            if (HasMemberIn(member, moved))
                AddGroundOf(member, CutTo(ExactModifierBox(member), ExactModifierBox(after[i])), sink);
    }
}

} // namespace

ModifierListChange CompareModifierLists(std::span<const ResolvedModifier> before,
                                        std::span<const ModifierHashes> beforeHashes,
                                        std::span<const ResolvedModifier> after,
                                        std::span<const ModifierHashes> afterHashes, const TerrainService& service)
{
    assert(before.size() == beforeHashes.size() && after.size() == afterHashes.size());
    ModifierListChange change;
    const std::vector<std::size_t> matches = MatchEntries(before, after);
    const OrderChange order(before, after, matches);
    std::vector<bool> matched(before.size(), false);
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        const ResolvedModifier& now = after[i];
        const bool movesHeights = !now.IsSplatOnlyModifier();
        if (matches[i] == kNone)
        {
            change.Geometry = true;
            AddWhole(now, {change, movesHeights});
            continue;
        }
        matched[matches[i]] = true;
        const ResolvedModifier& old = before[matches[i]];
        const ModifierHashes& oldHashes = beforeHashes[matches[i]];
        const bool keepsOrder = order.Kept[order.After.PlaceOfEntry[i]];
        if (keepsOrder && oldHashes.Geometry == afterHashes[i].Geometry)
        {
            if (old.DataVersion != now.DataVersion || old.PayloadGuid != now.PayloadGuid)
            {
                change.Payload = true;
                AddZoneStroke(old, now, service, {change, movesHeights});
            }
            continue;
        }
        change.Geometry = true;
        const ChangeSink sink{change, movesHeights || !old.IsSplatOnlyModifier()};
        const bool onlyTheCurve = oldHashes.ApartFromCurve == afterHashes[i].ApartFromCurve;
        if (keepsOrder && onlyTheCurve && AddChangedSegments(old, now, sink))
            continue;
        AddWhole(old, sink);
        AddWhole(now, sink);
    }
    for (std::size_t j = 0; j < before.size(); ++j)
        if (!matched[j])
        {
            change.Geometry = true;
            AddWhole(before[j], {change, !before[j].IsSplatOnlyModifier()});
        }
    for (std::size_t pool = 0; pool < order.After.Pools.size(); ++pool)
    {
        const std::size_t place = order.After.PlaceOfPool[pool];
        if (order.OldPlaces[place] != kNone && !order.Kept[place])
        {
            change.Geometry = true;
            AddPassedGround(after, order, pool, {change, true});
        }
    }
    return change;
}

} // namespace GameEngine::TerrainECS
