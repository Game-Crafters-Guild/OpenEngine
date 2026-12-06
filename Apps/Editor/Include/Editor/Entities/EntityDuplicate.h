#pragma once

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Editor/Entities/CopiedEntityRuntimeRefs.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Scene/PrefabAuthoring.h"
#include "Types/Types.h"

#include <cctype>
#include <cstdint>
#include <cstring>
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

inline Components::Name MakeDuplicateNameComponent(const std::string& text)
{
    Components::Name n{};
    std::memset(n.value, 0, sizeof(n.value));
    std::strncpy(n.value, text.c_str(), sizeof(n.value) - 1);
    return n;
}

/// The first name "<stem> (N)", N from 1, that is not in usedNames; it adds that name to usedNames. The stem stays
/// whole, also when it ends in a number in brackets. When all N up to 99999 are in use, it returns the stem and
/// adds nothing.
inline std::string MakeNumberedName(const std::string& stem, std::unordered_set<std::string>& usedNames)
{
    for (int suffix = 1; suffix < 100000; ++suffix)
    {
        std::string candidate = stem + " (" + std::to_string(suffix) + ")";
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

    // RuntimeOnlyEntity children are generator output (spline placement pieces,
    // fence posts and spans), not part of the user's entity. Cloning them would
    // hand the duplicate a stale copy that its own generator then duplicates
    // again; the clone regenerates its own from the recipe it carries.
    FastHashMap<ECS::EntityIndex, std::vector<ECS::EntityHandle>> childMap;
    childMap.reserve(128);
    // Duplication copies the scene as authored, disabled branches included.
    world.Query<ECS::Read<Components::Parent>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle e, const Components::Parent& p)
        {
            if (e.IsValid() && world.IsValid(e) && p.Entity.IsValid() && world.IsValid(p.Entity) &&
                !world.HasComponent<Components::RuntimeOnlyEntity>(e))
                childMap[p.Entity.Index].push_back(e);
        });

    std::unordered_set<std::string> usedNames;
    world.Query<ECS::Read<Components::Name>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle, const Components::Name& n)
        {
            usedNames.insert(std::string(n.View()));
        });

    result.NewRoots.reserve(topRoots.size());

    // One repair channel for the whole duplication: entities that shared a
    // runtime-owned resource keep sharing one, even across separately selected
    // roots that belong to the same model instance.
    CopiedEntityRuntimeRefs runtimeRefs;

    for (ECS::EntityHandle root : topRoots)
    {
        struct CloneEntry
        {
            ECS::EntityHandle original;
            ECS::EntityHandle newParent;
        };

        std::vector<CloneEntry> queue;
        queue.push_back({root, {}});
        ECS::EntityHandle clonedRoot{};

        size_t idx = 0;
        while (idx < queue.size())
        {
            auto [orig, newParent] = queue[idx++];

            ECS::Entity entity(&world, orig);
            ECS::Entity cloned = entity.Clone();
            ECS::EntityHandle clonedH = cloned.GetHandle();
            if (!clonedH.IsValid())
                continue;

            if (idx == 1)
                clonedRoot = clonedH;

            runtimeRefs.RecordClone(orig, clonedH);
            runtimeRefs.Repair(world, clonedH);

            if (newParent.IsValid())
            {
                Components::Parent parentComp{};
                parentComp.Entity = newParent;
                world.AddComponentImmediate(clonedH, parentComp);
            }

            auto it = childMap.find(orig.Index);
            if (it != childMap.end())
            {
                for (ECS::EntityHandle child : it->second)
                    queue.push_back({child, clonedH});
            }
        }

        if (clonedRoot.IsValid())
        {
            const auto* originalName = world.GetComponent<Components::Name>(root);
            const std::string baseName = originalName ? std::string(originalName->View()) : std::string{};
            const std::string copyName = MakeNumberedName(DuplicateNameStem(baseName), usedNames);
            world.AddComponentImmediate(clonedRoot, MakeDuplicateNameComponent(copyName));
            result.NewRoots.push_back(clonedRoot);
        }
    }
    runtimeRefs.RepairPayloadReferences(world);
    // Clone() copies the scene identities too. A prefab instance in a copy gets new ones and stays an
    // instance with its overrides; every other copy has none until a save gives it a unique one.
    Scene::GiveCopySceneIdentities(world, result.NewRoots);

    return result;
}
}
