#pragma once

#include "Components/Name.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Scene/EntityCopy.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <cctype>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
struct EntityDuplicateResult
{
    std::vector<ECS::EntityHandle> NewRoots;
};

/// The first name "<stem> (N)", N from 1, that is not in usedNames; it adds that name to usedNames. The stem stays
/// whole, also when it ends in a number in brackets, but it is cut when a Name cannot hold it with the number. When all
/// N up to 99999 are in use, it returns the stem and adds nothing.
inline std::string MakeNumberedName(const std::string& stem, std::unordered_set<std::string>& usedNames)
{
    for (int suffix = 1; suffix < 100000; ++suffix)
    {
        const std::string number = " (" + std::to_string(suffix) + ")";
        std::string candidate(Utf8Prefix(stem, sizeof(Components::Name::value) - 1 - number.size()));
        candidate += number;
        if (usedNames.find(candidate) == usedNames.end())
        {
            usedNames.insert(candidate);
            return candidate;
        }
    }
    return stem;
}

/// The name without its copy number: "Spline (2)" gives "Spline". A copy of an entity is numbered from this stem.
inline std::string DuplicateNameStem(const std::string& name)
{
    std::string base = name;
    if (base.size() >= 4 && base.back() == ')')
    {
        const size_t open = base.rfind(" (");
        if (open != std::string::npos && open + 2 < base.size() - 1)
        {
            bool allDigits = true;
            for (size_t index = open + 2; index < base.size() - 1; ++index)
            {
                if (!std::isdigit(static_cast<unsigned char>(base[index])))
                {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits)
                base = base.substr(0, open);
        }
    }

    return base;
}

inline EntityDuplicateResult DuplicateEntitySubtreeRoots(ECS::World& world,
                                                         const std::vector<ECS::EntityHandle>& selected)
{
    EntityDuplicateResult result{};
    if (selected.empty())
        return result;

    std::vector<ECS::EntityHandle> roots;
    roots.reserve(selected.size());
    for (ECS::EntityHandle h : selected)
    {
        if (!h.IsValid() || !world.IsValid(h))
            continue;
        roots.push_back(h);
    }
    if (roots.empty())
        return result;

    const std::vector<ECS::EntityHandle> topRoots = EntitySubtreeRoots(world, roots);

    std::unordered_set<std::string> usedNames;
    world.Query<ECS::Read<Components::Name>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle, const Components::Name& n)
        {
            usedNames.insert(std::string(n.View()));
        });

    std::vector<std::string> copyNames;
    copyNames.reserve(topRoots.size());
    for (const ECS::EntityHandle root : topRoots)
    {
        // The copy of an object without a name, such as a subscene, has none either.
        const auto* name = world.GetComponent<Components::Name>(root);
        copyNames.push_back(!name || name->View().empty()
                                ? std::string()
                                : MakeNumberedName(DuplicateNameStem(std::string(name->View())), usedNames));
    }
    result.NewRoots = Scene::CopyEntitySubtrees(world, topRoots, copyNames);
    return result;
}
}
