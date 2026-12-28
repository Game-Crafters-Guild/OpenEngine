#include "Scene/SceneComponentNames.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ModuleRegistration.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <tuple>
#include <utility>

namespace GameEngine::Scene
{
namespace
{
// Who has a short name that several living components claim: the first in this order.
enum class NameClaim : std::uint8_t
{
    Engine,
    Game,          // also a package
    HeldStructure, // only a part of other components (ComponentFieldRegistry::IsComponentHeldByOthers)
};

struct Claimant
{
    ECS::ComponentTypeId Type = 0;
    NameClaim Claim = NameClaim::Engine;
    bool IsReplaced = false; // the last load of its module does not have it; it stays registered until the program ends
    ECS::FieldTableLoads Loads;
};

// The number of the last load of each module that has a component in `types`, by module id.
FlatMap<std::string_view, std::uint64_t> LastLoads(const std::vector<ECS::ComponentTypeId>& types)
{
    FlatMap<std::string_view, std::uint64_t> loads;
    for (const ECS::ComponentTypeId type : types)
    {
        const ECS::FieldTableLoads own = ECS::ComponentFieldRegistry::GetLoads(type);
        if (own.Loads.empty())
            continue;
        std::uint64_t& last = loads.GetOrInsert(own.ModuleId);
        last = std::max(last, own.Loads.back());
    }
    return loads;
}

// The named types. This order decides which one of two equal full names stays: a living component before one that a
// reload replaced, then C++ before C#, and then by name.
std::vector<Claimant> SortedClaimants()
{
    const std::vector<ECS::ComponentTypeId> types = ECS::ComponentFieldRegistry::GetNamedTypes();
    const FlatMap<std::string_view, std::uint64_t> lastLoads = LastLoads(types);
    std::vector<Claimant> claimants;
    claimants.reserve(types.size());
    for (const ECS::ComponentTypeId type : types)
    {
        Claimant& claimant = claimants.emplace_back();
        claimant.Type = type;
        claimant.Loads = ECS::ComponentFieldRegistry::GetLoads(type);
        if (!claimant.Loads.Loads.empty())
        {
            claimant.Claim = NameClaim::Game;
            claimant.IsReplaced = claimant.Loads.Loads.back() < *lastLoads.Find(claimant.Loads.ModuleId);
        }
        if (ECS::ComponentFieldRegistry::IsComponentHeldByOthers(type))
            claimant.Claim = NameClaim::HeldStructure;
    }
    std::ranges::sort(claimants, {}, [](const Claimant& claimant)
                      { return std::tuple(claimant.IsReplaced, claimant.Loads.ModuleId == ECS::kManagedModuleId,
                                          ECS::ComponentFieldRegistry::GetCanonicalName(claimant.Type)); });
    return claimants;
}

// Whether `other` was registered beside the replaced component `replaced` when its module had it for the last time. The
// loads of two modules have no common order, so a component of another module counts as one that was there.
bool WasBeside(const Claimant& replaced, const Claimant& other)
{
    return other.Loads.ModuleId != replaced.Loads.ModuleId ||
           std::ranges::find(other.Loads.Loads, replaced.Loads.Loads.back()) != other.Loads.Loads.end();
}

// Whether a file still gives `replaced` the short name of `group`. An entity can hold the component until the program
// ends. It keeps the name that it had: with a short name, its values go to the component that took its place.
bool KeepsShortName(const Claimant& replaced, const std::vector<Claimant>& group)
{
    return std::ranges::none_of(group, [&replaced](const Claimant& other)
                                { return other.Type != replaced.Type && other.Claim <= replaced.Claim &&
                                         WasBeside(replaced, other); });
}

// The components of `group` that its short name can mean. A replaced component is one of them only when no living one
// is there, and then only as the last one of its module.
std::vector<ECS::ComponentTypeId> MeantBy(const std::vector<Claimant>& group)
{
    std::vector<ECS::ComponentTypeId> meant;
    const auto living = [](const Claimant& claimant) { return !claimant.IsReplaced; };
    if (std::ranges::any_of(group, living))
    {
        NameClaim first = NameClaim::HeldStructure;
        for (const Claimant& claimant : group)
            if (living(claimant))
                first = std::min(first, claimant.Claim);
        for (const Claimant& claimant : group)
            if (living(claimant) && claimant.Claim == first)
                meant.push_back(claimant.Type);
        return meant;
    }
    for (const Claimant& claimant : group)
        if (std::ranges::none_of(group, [&claimant](const Claimant& other)
                                 { return other.Loads.ModuleId == claimant.Loads.ModuleId &&
                                          other.Loads.Loads.back() > claimant.Loads.Loads.back(); }))
            meant.push_back(claimant.Type);
    return meant;
}

// Logs once in a process that no scene saves `type`, because `kept` has the same full name.
void ReportEqualFullName(ECS::ComponentTypeId type, ECS::ComponentTypeId kept)
{
    static FlatSet<ECS::ComponentTypeId> s_Reported;
    if (!s_Reported.Insert(type))
        return;
    Logger::Log::Error("No scene saves the component '{}', because the component '{}' has the same full name in a "
                       "scene file. Rename one of them, or move it to another namespace",
                       ECS::ComponentFieldRegistry::GetCanonicalName(type),
                       ECS::ComponentFieldRegistry::GetCanonicalName(kept));
}
} // namespace

std::string FullNameInFile(std::string_view canonicalName)
{
    std::string name = ReplaceAll(std::string(canonicalName), ".", "::");
    return name.find("::") == std::string::npos ? "::" + name : name;
}

SceneComponentNames::SceneComponentNames(const FormatTypes& formats)
{
    FlatSet<ECS::ComponentTypeId> typesWithFormat;
    for (const auto& [name, type] : formats)
        typesWithFormat.Insert(type);

    FastHashMap<std::string, std::vector<Claimant>> groups; // by the short name in lower case
    // Each replaced component whose full name a living one has: a game can write a component of C++ again in C#.
    std::vector<std::pair<ECS::ComponentTypeId, ECS::ComponentTypeId>> successors;
    for (const Claimant& claimant : SortedClaimants())
    {
        const std::string_view canonicalName = ECS::ComponentFieldRegistry::GetCanonicalName(claimant.Type);
        std::string fullName = FullNameInFile(canonicalName);
        const auto [sameName, isFirst] = m_ByFullName.try_emplace(ToLowerAscii(fullName), claimant.Type);
        const bool isInNoFile = typesWithFormat.Contains(claimant.Type) ||
                                ECS::ComponentFieldRegistry::IsComponentDoNotSerialize(claimant.Type);
        if (!isFirst)
        {
            if (claimant.IsReplaced && !isInNoFile)
                successors.emplace_back(claimant.Type, sameName->second);
            else if (!isInNoFile)
                ReportEqualFullName(claimant.Type, sameName->second);
            continue;
        }
        m_ByType.emplace(claimant.Type, Names{std::move(fullName), {}});
        if (!isInNoFile)
            groups[ToLowerAscii(UnqualifiedName(canonicalName))].push_back(claimant);
    }

    for (const auto& [shortName, group] : groups)
    {
        std::vector<ECS::ComponentTypeId> meant = MeantBy(group);
        std::ranges::sort(meant, {}, [this](ECS::ComponentTypeId type) { return FullNameOf(type); });
        const bool isTaken = formats.contains(shortName);
        for (const Claimant& claimant : group)
        {
            Names& names = m_ByType[claimant.Type];
            const bool hasShortName = claimant.IsReplaced ? KeepsShortName(claimant, group)
                                                          : meant.size() == 1 && claimant.Type == meant.front();
            names.InFile = hasShortName && !isTaken ? std::string(UnqualifiedName(names.Full)) : names.Full;
        }
        if (!isTaken)
            m_ByShortName.emplace(shortName, std::move(meant));
    }
    for (const auto& [replaced, successor] : successors)
        m_ByType[replaced] = Names{m_ByType[successor]};
}

std::string_view SceneComponentNames::FileNameOf(ECS::ComponentTypeId type) const
{
    const auto it = m_ByType.find(type);
    return it == m_ByType.end() ? std::string_view() : std::string_view(it->second.InFile);
}

std::string_view SceneComponentNames::FullNameOf(ECS::ComponentTypeId type) const
{
    const auto it = m_ByType.find(type);
    return it == m_ByType.end() ? std::string_view() : std::string_view(it->second.Full);
}

ECS::ComponentTypeId SceneComponentNames::Find(std::string_view name) const
{
    if (name.find_first_of(":.") != std::string_view::npos)
    {
        const auto it = m_ByFullName.find(ReplaceAll(std::string(name), ".", "::"));
        return it == m_ByFullName.end() ? 0 : it->second;
    }
    const auto it = m_ByShortName.find(std::string(name));
    return it == m_ByShortName.end() || it->second.size() != 1 ? 0 : it->second.front();
}

std::span<const ECS::ComponentTypeId> SceneComponentNames::FindUnclear(std::string_view name) const
{
    const auto it = m_ByShortName.find(std::string(name));
    if (it == m_ByShortName.end() || it->second.size() < 2)
        return {};
    return it->second;
}

std::vector<std::string> SceneComponentNames::NamesOf(bool (*isWanted)(ECS::ComponentTypeId)) const
{
    std::vector<std::string> names;
    for (const auto& [name, type] : m_ByFullName)
        if (isWanted(type))
            names.push_back(name);
    for (const auto& [name, types] : m_ByShortName)
        if (std::ranges::all_of(types, isWanted))
            names.push_back(name);
    return names;
}

} // namespace GameEngine::Scene
