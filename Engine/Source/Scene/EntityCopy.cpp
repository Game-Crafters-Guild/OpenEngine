#include "Scene/EntityCopy.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "CopiedEntityRuntimeRefs.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneIO.h"
#include "Scripting/AbiMainThread.h"
#include "Types/Types.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <format>
#include <limits>
#include <string_view>
#include <utility>

namespace GameEngine::Scene
{

namespace
{

// True when `roots` names no entity twice and none that is below another one.
[[maybe_unused]] bool AreSeparateTrees(ECS::World& world, std::span<const ECS::EntityHandle> roots)
{
    const FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> all(roots.begin(), roots.end());
    if (all.size() != roots.size())
        return false;
    for (const ECS::EntityHandle root : roots)
    {
        const Components::Parent* link = world.GetComponent<Components::Parent>(root);
        for (std::size_t depth = 0; link && depth < Components::kMaxHierarchyDepth; ++depth)
        {
            if (all.contains(link->Entity))
                return false;
            link = world.GetComponent<Components::Parent>(link->Entity);
        }
    }
    return true;
}

// The entities to copy for `roots`, a parent before its children: the roots, then what is below them, disabled entities
// too.
std::vector<ECS::EntityHandle> CollectOriginals(ECS::World& world, std::span<const ECS::EntityHandle> roots)
{
    assert(AreSeparateTrees(world, roots) && "CopyEntitySubtrees takes each root once, and none below another one");
    // A generator makes its output for the copy again, so a copy of the output would be there twice.
    const auto isAuthored = [&world](ECS::EntityHandle child)
    { return !world.HasComponent<Components::RuntimeOnlyEntity>(child); };
    std::vector<ECS::EntityHandle> below;
    Components::DescendantsOf(world, roots, isAuthored, below);
    std::vector<ECS::EntityHandle> originals(roots.begin(), roots.end());
    originals.insert(originals.end(), below.begin(), below.end());
    return originals;
}

// One line of the scene data that no loaded module reads.
struct KeptLine
{
    std::string_view Component;
    std::string_view Field;
    std::string_view Text;
    std::span<const std::pair<std::string, ECS::EntityHandle>> NamedEntities;
};

// The lines that `entity` keeps for a module that is not loaded, or for the prefab that it lost, and that name an entity.
// A kept link into a subscene is none of them: a loaded component has its field, and the link follows the copy of the
// subscene.
std::vector<KeptLine> KeptLinesWithNames(const ECS::UnresolvedComponentStore& store, ECS::EntityHandle entity)
{
    std::vector<KeptLine> lines;
    if (const auto components = store.Map().find(entity); components != store.Map().end())
    {
        for (const ECS::PreservedComponent& kept : components->second)
        {
            for (const auto& [field, text] : kept.Props)
                lines.push_back({kept.Name, field, text, kept.NamedEntities});
        }
    }
    if (const std::vector<ECS::PreservedField>* fields = store.FieldsFor(entity))
    {
        for (const ECS::PreservedField& kept : *fields)
        {
            if (kept.AwaitsField)
                lines.push_back({kept.Component, kept.Field, kept.RawText, kept.NamedEntities});
        }
    }
    std::erase_if(lines, [](const KeptLine& line) { return line.NamedEntities.empty(); });
    return lines;
}

// Both have one place, and then the lower handle goes first in the Hierarchy. That is the one of the copy when the original
// is in a slot that was used before, and the copy of a camera would take the picture. Reads only these two entities.
void PlaceBehindOriginal(ECS::World& world, ECS::EntityHandle copy, ECS::EntityHandle original)
{
    if (!world.HasComponent<Components::HierarchyOrder>(copy) || !Components::PrecedesAmongSiblings(world, copy, original))
        return;
    auto* const place = world.GetComponentForWrite<Components::HierarchyOrder>(copy);
    if (place->order < std::numeric_limits<int32>::max())
        ++place->order;
}

// The copies of one CopyEntitySubtrees call.
class SubtreeCopies
{
  public:
    explicit SubtreeCopies(ECS::World& world) : m_World(world) {}

    // Copies `original` alone. False when it is not alive or the world has no room.
    bool Copy(ECS::EntityHandle original)
    {
        const ECS::EntityHandle copy = m_World.CloneEntityBytes(original);
        if (!copy.IsValid())
            return false;
        m_Originals.push_back(original);
        m_Copies.push_back(copy);
        m_CopyOf.emplace(original, copy);
        CopyPrefabOverrideRecords(m_World, original, copy);
        m_RuntimeRefs.RecordClone(original, copy);
        // A child of a copied entity goes under the copy. Its parent is copied before it.
        if (const auto* parent = m_World.GetComponent<Components::Parent>(copy))
        {
            if (const auto parentCopy = m_CopyOf.find(parent->Entity); parentCopy != m_CopyOf.end())
                m_World.AddComponentImmediate(copy, Components::Parent{parentCopy->second});
        }
        m_HasSceneIdentity = m_HasSceneIdentity || m_World.HasComponent<Components::SceneEntityTag>(copy);
        return true;
    }

    // Until this, the copies name what the originals own at run time, so it also goes before the end of a copy. It needs
    // all copies: a part of a skinned model names the model, which can be below a later root.
    void RepairRuntimeRefs()
    {
        for (const ECS::EntityHandle copy : m_Copies)
            m_RuntimeRefs.Repair(m_World, copy);
    }

    // What needs all copies: a component that names an entity of the tree names its copy, and an instance of a prefab
    // gets a scene identity.
    void Finish()
    {
        WarnOfKeptNames();
        m_World.RedirectEntityReferences(m_Originals, m_Copies);
        if (m_HasSceneIdentity)
            GiveCopySceneIdentities(m_World, m_Copies);
    }

    const std::vector<ECS::EntityHandle>& GetCopies() const { return m_Copies; }

  private:
    // A kept line that names a copied entity keeps its text: the text can be a reference, and it can be a word of the
    // game that is equal to an id. One warning for all lines that a save of the scene writes with the old id, with the
    // cause of the first one.
    void WarnOfKeptNames() const
    {
        const ECS::UnresolvedComponentStore* store = m_World.TryGetUnresolvedComponents();
        if (!store)
            return;
        std::string first;
        bool isOfLostPrefab = false;
        std::size_t count = 0;
        for (const ECS::EntityHandle original : m_Originals)
        {
            for (const KeptLine& line : KeptLinesWithNames(*store, original))
            {
                if (!NamesACopiedEntity(line) || ++count > 1)
                    continue;
                const auto* name = m_World.GetComponent<Components::Name>(original);
                isOfLostPrefab = line.Component == kLostPrefabLines;
                first = std::format("the copy of '{}' keeps the line {}{} = {}", name ? name->View() : "an object",
                                    isOfLostPrefab ? "" : std::format("{}.", line.Component), line.Field, line.Text);
            }
        }
        if (count == 0)
            return;
        Logger::Log::Warning("Scene: {}{}, because {}. If it is a reference, it still names the first object after a "
                             "save, not the copy. {}, then copy again.",
                             first, count > 1 ? std::format(" and {} more like it", count - 1) : std::string(),
                             isOfLostPrefab ? "its prefab did not load" : "no loaded module reads it",
                             isOfLostPrefab ? "Repair the prefab and open the scene again" : "Build the game module");
    }

    // Only an id of the scene itself. A line that came with a prefab or a subscene names a part of that file, and the
    // copy is one more instance of the file.
    bool NamesACopiedEntity(const KeptLine& line) const
    {
        return std::ranges::any_of(
            line.NamedEntities,
            [&](const auto& named)
            {
                if (!m_CopyOf.contains(named.second) || !ECS::HasNamedId(line.Text, named.first))
                    return false;
                const auto* tag = m_World.GetComponent<Components::SceneEntityTag>(named.second);
                return tag && tag->View() == named.first;
            });
    }

    ECS::World& m_World;
    // Both in the order of the calls.
    std::vector<ECS::EntityHandle> m_Originals;
    std::vector<ECS::EntityHandle> m_Copies;
    FastHashMap<ECS::EntityHandle, ECS::EntityHandle, ECS::EntityHandleHash> m_CopyOf;
    // One for all roots: entities that share a runtime, also below two roots, share the new one.
    CopiedEntityRuntimeRefs m_RuntimeRefs;
    bool m_HasSceneIdentity = false;
};

} // namespace

std::vector<ECS::EntityHandle> CopyEntitySubtrees(ECS::World& world, std::span<const ECS::EntityHandle> roots,
                                                  std::span<const std::string> rootNames)
{
    assert((rootNames.empty() || rootNames.size() == roots.size()) &&
           "CopyEntitySubtrees takes a name for each root or none");
    assert(ScriptingAbi::OnEngineMainThreadFor(EngineCore::GetInstance()) &&
           "Scene::CopyEntitySubtrees runs on the main thread only, outside any job");
    SubtreeCopies copies(world);
    const bool isComplete = std::ranges::all_of(CollectOriginals(world, roots), [&copies](ECS::EntityHandle original)
                                                { return copies.Copy(original); });
    copies.RepairRuntimeRefs();
    if (!isComplete)
    {
        world.DestroyEntitiesImmediate(copies.GetCopies());
        return {};
    }
    // The first copies are those of the roots.
    std::vector<ECS::EntityHandle> rootCopies(copies.GetCopies().begin(), copies.GetCopies().begin() + roots.size());
    for (std::size_t index = 0; index < roots.size(); ++index)
        PlaceBehindOriginal(world, rootCopies[index], roots[index]);
    for (std::size_t index = 0; index < rootNames.size(); ++index)
    {
        if (!rootNames[index].empty())
            world.AddComponentImmediate(rootCopies[index], Components::MakeName(rootNames[index]));
    }
    copies.Finish();
    return rootCopies;
}

} // namespace GameEngine::Scene
