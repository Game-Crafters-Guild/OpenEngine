#include "Editor/Entities/EditorComponentTraits.h"

#include "ECS/Component/ComponentRegistry.h"
#include "Logger/Logger.h"

#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
// Human-readable component name for diagnostics; the numeric id is the
// fallback for types whose registration is already gone.
std::string ComponentDisplayName(ECS::ComponentTypeId typeId)
{
    if (const auto* info = ECS::ComponentRegistry::GetComponentInfo(typeId))
        return info->Name;
    return "id " + std::to_string(typeId);
}

// A registered component type that `hosts` claims and that another component's
// traits (not `hostTypeId`'s own, which a re-registration replaces) already
// host, with that other host; false when the claims are disjoint.
bool FindSectionClaimedByAnotherHost(const EditorComponentTraitsRegistry::Entries& registered,
                                     ECS::ComponentTypeId hostTypeId,
                                     const std::function<bool(ECS::ComponentTypeId)>& hosts,
                                     ECS::ComponentTypeId& outHostedTypeId,
                                     ECS::ComponentTypeId& outOtherHostTypeId)
{
    std::vector<std::pair<ECS::ComponentTypeId, EditorComponentTraits>> otherHosts;
    for (const auto& [typeId, traits] : registered)
    {
        if (typeId != hostTypeId && traits.HostsInspectorSection)
            otherHosts.emplace_back(typeId, traits);
    }
    if (otherHosts.empty())
        return false;
    for (const std::string& name : ECS::ComponentRegistry::GetAllComponentNames())
    {
        const ECS::ComponentTypeId typeId = ECS::ComponentRegistry::GetComponentTypeId(name);
        if (!hosts(typeId))
            continue;
        for (const auto& [otherHostTypeId, otherTraits] : otherHosts)
        {
            if (otherTraits.HostsInspectorSection(typeId))
            {
                outHostedTypeId = typeId;
                outOtherHostTypeId = otherHostTypeId;
                return true;
            }
        }
    }
    return false;
}
} // namespace

EditorComponentTraitsRegistry& EditorComponentTraitsRegistry::Get()
{
    static EditorComponentTraitsRegistry s_Instance;
    return s_Instance;
}

void EditorComponentTraitsRegistry::Register(ECS::ComponentTypeId typeId, EditorComponentTraits traits)
{
    // The claims are code of a module, so they run without a lock. The insert needs the entries that they were checked
    // against: when another registration came between, the check runs again.
    for (;;)
    {
        const std::shared_ptr<const Entries> checked = Snapshot();
        ECS::ComponentTypeId hostedTypeId{};
        ECS::ComponentTypeId otherHostTypeId{};
        if (traits.HostsInspectorSection &&
            FindSectionClaimedByAnotherHost(*checked, typeId, traits.HostsInspectorSection, hostedTypeId,
                                            otherHostTypeId))
        {
            Logger::Log::Error("EditorComponentTraits: '{}' and '{}' both host the inspector section of '{}'. "
                               "A section has one host, so the traits of '{}' are not registered; make the "
                               "two HostsInspectorSection claims disjoint.",
                               ComponentDisplayName(otherHostTypeId), ComponentDisplayName(typeId),
                               ComponentDisplayName(hostedTypeId), ComponentDisplayName(typeId));
            return;
        }

        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Snapshot != checked)
            continue;
        m_Traits.InsertOrAssign(typeId, Entry{std::move(traits), ECS::GetActiveRegistrationModule()});
        RebuildSnapshotLocked();
        return;
    }
}

void EditorComponentTraitsRegistry::RebuildSnapshotLocked()
{
    auto entries = std::make_shared<Entries>();
    entries->reserve(m_Traits.Size());
    for (const auto& [typeId, entry] : m_Traits)
        entries->emplace_back(typeId, entry.Traits);
    m_Snapshot = std::move(entries);
}

bool EditorComponentTraitsRegistry::TryGet(ECS::ComponentTypeId typeId, EditorComponentTraits& outTraits) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const Entry* entry = m_Traits.Find(typeId);
    if (!entry)
        return false;
    outTraits = entry->Traits;
    return true;
}

std::string EditorComponentTraitsRegistry::UntitledNameOf(const std::vector<ECS::ComponentTypeId>& types) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const ECS::ComponentTypeId type : types)
    {
        const Entry* entry = m_Traits.Find(type);
        if (entry && !entry->Traits.UntitledName.empty())
            return entry->Traits.UntitledName;
    }
    return {};
}

bool EditorComponentTraitsRegistry::HidesInInspector(ECS::ComponentTypeId typeId) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const Entry* entry = m_Traits.Find(typeId);
    return entry && entry->Traits.HideInInspector;
}

bool EditorComponentTraitsRegistry::TryGetSectionHost(ECS::ComponentTypeId hostedTypeId,
                                                      ECS::ComponentTypeId& outHostTypeId,
                                                      EditorComponentTraits& outHostTraits) const
{
    // The predicates run outside the lock: they are owner code, free to consult
    // registries of their own.
    std::vector<std::pair<ECS::ComponentTypeId, EditorComponentTraits>> hosts;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        for (const auto& [typeId, entry] : m_Traits)
        {
            if (entry.Traits.HostsInspectorSection)
                hosts.emplace_back(typeId, entry.Traits);
        }
    }
    for (auto& [typeId, traits] : hosts)
    {
        if (traits.HostsInspectorSection(hostedTypeId))
        {
            outHostTypeId = typeId;
            outHostTraits = std::move(traits);
            return true;
        }
    }
    return false;
}

std::shared_ptr<const EditorComponentTraitsRegistry::Entries> EditorComponentTraitsRegistry::Snapshot() const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    return m_Snapshot;
}

std::size_t EditorComponentTraitsRegistry::PurgeModuleRegistrations(std::string_view moduleId,
                                                                    std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    std::lock_guard<std::mutex> lock(m_Mutex);
    const std::size_t purged = m_Traits.EraseIf([moduleId, generation](ECS::ComponentTypeId, const Entry& entry)
                                                { return entry.Module.Matches(moduleId, generation); });
    if (purged > 0)
        RebuildSnapshotLocked();
    return purged;
}

void EditorComponentTraitsRegistry::AppendModulePins(std::string_view moduleId,
                                                     std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    std::lock_guard<std::mutex> lock(m_Mutex);
    for (const auto& [typeId, entry] : m_Traits)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("component traits '" + ComponentDisplayName(typeId) + "'");
    }
}

} // namespace GameEngine::Editor
