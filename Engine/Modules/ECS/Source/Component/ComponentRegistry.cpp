#include "ECS/Component/ComponentRegistry.h"
#include "ECS/BlobComponent.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECS.h"
#include "ECS/Entity.h"  // For World class definition
#include "ECS/World.h"   // For Archetype class definition
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <atomic>
#include <mutex>
#include <utility>

namespace GameEngine {
namespace ECS {

// ---------------------------------------------------------------------------
// Cross-module redirect pointers.
// When non-null, map accessors return the external (host) module's maps
// instead of the module-local statics, ensuring a single shared registry
// across EXE and DLL that both statically link Engine.lib.
// ---------------------------------------------------------------------------
namespace {

using ComponentsMap   = std::unordered_map<ComponentTypeId, ComponentRegistry::ComponentInfo>;
using NamesMap        = std::unordered_map<std::string, ComponentTypeId>;
using HandlersMap     = std::unordered_map<ComponentTypeId, std::unique_ptr<IComponentHandler>>;

// A registration that a purge dropped.
struct PurgedComponent
{
    ComponentRegistry::ComponentInfo Info;
    bool DoNotSerialize = false; // no file holds the type by its name, so its loss stops no save
};

// Holds the component maps and the mutex of `Map` together so GetComponentsPtr redirects them across modules.
struct ComponentsStorage
{
    ComponentsMap Map;
    std::unordered_map<ComponentTypeId, PurgedComponent> Purged; // main thread only, as every use of a purge
    std::mutex Mutex;
};

static std::atomic<ComponentsStorage*> g_externalComponents{nullptr};
static std::atomic<NamesMap*>          g_externalNames{nullptr};
static std::atomic<HandlersMap*>       g_externalHandlers{nullptr};

ComponentsStorage& GetComponentsStorage()
{
    auto* ext = g_externalComponents.load(std::memory_order_acquire);
    if (ext)
        return *ext;
    static ComponentsStorage s_Components;
    return s_Components;
}

// Only this handler's dispatch belongs to the engine rather than a native
// module. GetHandler handles absent registrations; dynamic_cast also accepts
// null, so both ownership refresh and resize use the same nullable lookup.
BlobComponentHandler* FindEngineOwnedBlobHandler(ComponentTypeId typeId)
{
    return dynamic_cast<BlobComponentHandler*>(ComponentRegistry::GetHandler(typeId));
}


} // namespace

// ---------------------------------------------------------------------------
// Map accessors with redirect support
//
// AutoComponentRegistrar<T> runs during static initialization (its `registered`
// initializer fires from initterm in every module that instantiates it), so the
// registry storage MUST be construct-on-first-use: keep the maps as function-
// local statics behind these accessors — never file-scope or class-scope
// statics, whose unordered dynamic init races the registrars.
// ---------------------------------------------------------------------------
std::unordered_map<ComponentTypeId, ComponentRegistry::ComponentInfo>& ComponentRegistry::GetComponents()
{
    return GetComponentsStorage().Map;
}

std::mutex& ComponentRegistry::GetComponentsMutex()
{
    return GetComponentsStorage().Mutex;
}

std::unordered_map<std::string, ComponentTypeId>& ComponentRegistry::GetNameToTypeId()
{
    auto* ext = g_externalNames.load(std::memory_order_acquire);
    if (ext) return *ext;
    static NamesMap s_NameToTypeId;
    return s_NameToTypeId;
}

std::unordered_map<ComponentTypeId, std::unique_ptr<IComponentHandler>>& ComponentRegistry::GetHandlers()
{
    auto* ext = g_externalHandlers.load(std::memory_order_acquire);
    if (ext) return *ext;
    static HandlersMap s_Handlers;
    return s_Handlers;
}

// ---------------------------------------------------------------------------
// Public cross-module state sharing API
// ---------------------------------------------------------------------------
void* ComponentRegistry::GetComponentsPtr()   { return &GetComponentsStorage(); }
void* ComponentRegistry::GetNameToTypeIdPtr()  { return &GetNameToTypeId(); }
void* ComponentRegistry::GetHandlersPtr()      { return &GetHandlers(); }

void ComponentRegistry::SetExternalRegistryState(void* components, void* nameToTypeId, void* handlers)
{
    g_externalComponents.store(static_cast<ComponentsStorage*>(components), std::memory_order_release);
    g_externalNames.store(static_cast<NamesMap*>(nameToTypeId), std::memory_order_release);
    g_externalHandlers.store(static_cast<HandlersMap*>(handlers), std::memory_order_release);
}

ComponentTypeId ComponentRegistry::RegisterComponentDisabledTag(ComponentTypeId componentType)
{
    const ComponentInfo* info = GetComponentInfo(componentType);
    if (!info || HasAnyFlag(info->Flags, ComponentFlags::NotToggleable) ||
        componentType == ECS::GetComponentTypeId<Disabled>() ||
        componentType == ECS::GetComponentTypeId<DisabledInHierarchy>() ||
        std::string_view(info->Name).starts_with(kComponentDisabledNamePrefix))
        return 0;

    const ComponentTypeId disabledTag = ComponentDisabledTypeId(info->Name);
    if (GetHandler(disabledTag) != nullptr)
        return disabledTag;

    std::string tagName;
    tagName.reserve(kComponentDisabledNamePrefix.size() + info->Name.size() + kComponentDisabledNameSuffix.size());
    tagName.append(kComponentDisabledNamePrefix).append(info->Name).append(kComponentDisabledNameSuffix);
    // The size of every empty tag struct, so this blob and a later typed
    // ComponentDisabled<T> agree on the column.
    return RegisterBlobComponent(tagName, sizeof(Disabled));
}

bool ComponentRegistry::IsEnableStateTag(ComponentTypeId typeId)
{
    if (typeId == ECS::GetComponentTypeId<Disabled>() || typeId == ECS::GetComponentTypeId<DisabledInHierarchy>())
        return true;
    const ComponentInfo* info = GetComponentInfo(typeId);
    return info && std::string_view(info->Name).starts_with(kComponentDisabledNamePrefix);
}

bool ComponentRegistry::SwitchesThroughDisabledTag(ComponentTypeId typeId)
{
    const ComponentInfo* info = GetComponentInfo(typeId);
    if (!info || IsEnableStateTag(typeId))
        return false;
    return !HasAnyFlag(info->Flags, ComponentFlags::NotToggleable | ComponentFlags::KeepsOwnEnabledField);
}

ComponentTypeId ComponentRegistry::FindByName(std::string_view name)
{
    if (name.empty())
        return 0;
    std::lock_guard<std::mutex> lock(GetComponentsMutex());
    for (const auto& [typeId, info] : GetComponents())
    {
        const std::string_view canonical = info.Name;
        if (EqualsIgnoreCase(canonical, name))
            return typeId;
        if (!EndsWithIgnoreCase(canonical, name))
            continue;
        const std::string_view scope = canonical.substr(0, canonical.size() - name.size());
        if (scope.ends_with("::") || scope.ends_with('.'))
            return typeId;
    }
    return 0;
}

ComponentTypeId ComponentRegistry::RegisterBlobComponent(const std::string& name, std::size_t sizeBytes)
{
    if (name.empty() || sizeBytes == 0)
        return 0;

    // Check if already registered by name.
    if (auto it = GetNameToTypeId().find(name); it != GetNameToTypeId().end())
    {
        auto existingId = it->second;
        auto infoIt = GetComponents().find(existingId);
        if (infoIt != GetComponents().end())
        {
            // The typed handler of a type that came back after a purge is of code outside the module. A blob takes its
            // place, because only a blob gets another size when the layout migrates.
            if (!infoIt->second.Module.IsSet() && ActiveLoadReplaces(infoIt->second))
            {
                infoIt->second.Size = sizeBytes;
                GetHandlers()[existingId] = std::make_unique<BlobComponentHandler>(existingId, name, sizeBytes);
            }
            if (infoIt->second.Size != sizeBytes)
            {
                // Two definitions of the same component name with different layouts:
                // the caller's reads/writes would corrupt chunk memory. Refuse the
                // registration and make the mismatch impossible to miss.
                Logger::Log::Error("[ECS] Blob component '{}' registration REJECTED: name already "
                                   "registered with size {} but caller declared size {}. Two components "
                                   "share a fully-qualified name with different layouts — rename one "
                                   "(namespaces disambiguate) or align the struct layouts.",
                                   name, infoIt->second.Size, sizeBytes);
                return 0;
            }
            // Blob handlers hold no reflection table from the registering module.
            // A C++ handler may still view the old module's table; its typed
            // registrar must replace that view before clearing the pin.
            const bool hasEngineOwnedDispatch = FindEngineOwnedBlobHandler(existingId) != nullptr;
            if (ActiveLoadReplaces(infoIt->second) && hasEngineOwnedDispatch)
                infoIt->second.Module = GetActiveRegistrationModule();
        }
        return existingId;
    }

    // Derive a stable type id from the runtime name via the same FNV-1a hash used
    // for compile-time component identity. Identical on every DLL / platform.
    ComponentTypeId typeId = Hashing::Fnv1a64(name);
    if (typeId == 0)
        return 0;

    // Prevent collisions with already-registered ids (a hash collision with a
    // different name, or a blob name colliding with a native component's hash).
    if (auto existing = GetComponents().find(typeId); existing != GetComponents().end())
    {
        Logger::Log::Error("[ECS] Blob component '{}' registration REJECTED: type id {} is already "
                           "registered as '{}' — type id collision; rename the component.",
                           name, typeId, existing->second.Name);
        return 0;
    }

    ComponentInfo info;
    info.Name = name;
    info.Size = sizeBytes;
    info.TypeId = typeId;
    info.Module = GetActiveRegistrationModule();

    {
        std::lock_guard<std::mutex> lock(GetComponentsMutex());
        GetComponents().emplace(typeId, std::move(info));
    }
    GetNameToTypeId()[name] = typeId;
    GetHandlers()[typeId] = std::make_unique<BlobComponentHandler>(typeId, name, sizeBytes);

    Logger::Log::Info("[ECS] Registered blob component '{}' (ID: {}, Size: {} bytes)", name, typeId, sizeBytes);
    return typeId;
}

bool ComponentRegistry::UnregisterComponentForTests(ComponentTypeId typeId)
{
    auto& comps = GetComponents();
    auto infoIt = comps.find(typeId);
    if (infoIt == comps.end())
        return false;
    GetNameToTypeId().erase(infoIt->second.Name);
    GetHandlers().erase(typeId);
    {
        std::lock_guard<std::mutex> lock(GetComponentsMutex());
        comps.erase(infoIt);
    }
    return true;
}

std::size_t ComponentRegistry::PurgeModuleComponents(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    auto& comps = GetComponents();
    std::size_t purged = 0;
    for (auto it = comps.begin(); it != comps.end();)
    {
        if (it->second.Module.Matches(moduleId, generation))
        {
            Logger::Log::Info("[ECS] Component '{}' purged: its module '{}' (generation {}) is not loaded now",
                              it->second.Name, it->second.Module.ModuleId, generation);
            GetNameToTypeId().erase(it->second.Name);
            GetHandlers().erase(it->first);
            {
                std::lock_guard<std::mutex> lock(GetComponentsMutex());
                // A module can be the first that names the enable-state tag of an engine component. A file holds the
                // state as the "enabled" line of that component.
                const bool doNotSerialize =
                    IsEnableStateTag(it->first) || ComponentFieldRegistry::IsComponentDoNotSerialize(it->first);
                GetComponentsStorage().Purged.insert_or_assign(it->first,
                                                               PurgedComponent{std::move(it->second), doNotSerialize});
                it = comps.erase(it);
            }
            ++purged;
        }
        else
        {
            ++it;
        }
    }
    return purged;
}

const ComponentRegistry::ComponentInfo* ComponentRegistry::GetPurgedComponentInfo(ComponentTypeId typeId)
{
    const auto& purged = GetComponentsStorage().Purged;
    const auto it = purged.find(typeId);
    if (it == purged.end() || it->second.DoNotSerialize)
        return nullptr;
    // Code outside the module that only names the type registers it with no owner and no fields, so no save writes it.
    const ComponentInfo* registered = GetComponentInfo(typeId);
    const bool isSaved = registered && (registered->Module.IsSet() ||
                                        !ComponentFieldRegistry::GetCanonicalName(typeId).empty());
    return isSaved ? nullptr : &it->second.Info;
}

bool ComponentRegistry::ActiveLoadReplaces(const ComponentInfo& existing)
{
    const ModuleRegistrationStamp& active = GetActiveRegistrationModule();
    if (existing.Module.IsSet())
        return active.Supersedes(existing.Module);
    const auto& purged = GetComponentsStorage().Purged;
    const auto it = purged.find(existing.TypeId);
    return it != purged.end() && active.Supersedes(it->second.Info.Module);
}

void ComponentRegistry::Clear()
{
    {
        std::lock_guard<std::mutex> lock(GetComponentsMutex());
        GetComponents().clear();
    }
    GetComponentsStorage().Purged.clear();
    GetNameToTypeId().clear();
    GetHandlers().clear();
    Logger::Log::Debug("[ECS] Component registry cleared");
}

std::size_t ComponentRegistry::CountSupersededModuleComponents(std::string_view moduleId,
                                                               std::uint64_t currentGeneration)
{
    if (moduleId.empty())
        return 0;
    std::size_t stale = 0;
    for (const auto& [typeId, info] : GetComponents())
    {
        if (info.Module.ModuleId == moduleId && info.Module.Generation < currentGeneration)
        {
            Logger::Log::Warning("[ECS] Component '{}' still owned by superseded generation {} of module "
                                 "'{}' (current {}): the newest load no longer registers it",
                                 info.Name, info.Module.Generation, moduleId, currentGeneration);
            ++stale;
        }
    }
    return stale;
}

bool ComponentRegistry::IsOwnedByReloadableModule(ComponentTypeId typeId)
{
    const auto it = GetComponents().find(typeId);
    return it != GetComponents().end() && it->second.Module.IsSet();
}

void ComponentRegistry::RecordModuleComponentDefaults(ComponentTypeId typeId, const void* defaultBytes,
                                                      std::size_t size)
{
    ComponentFactory::RegisterDefaultBytes(typeId, defaultBytes, size, /*addable=*/false);
}

bool ComponentRegistry::UpdateComponentLayout(ComponentTypeId typeId, std::span<const std::uint8_t> newDefaults)
{
    auto& comps = GetComponents();
    auto infoIt = comps.find(typeId);
    if (infoIt == comps.end())
        return false;

    ComponentInfo& info = infoIt->second;
    info.Size = newDefaults.size();
    if (!info.RequirementDefault.empty())
        info.RequirementDefault.assign(newDefaults.begin(), newDefaults.end());

    if (auto* blob = FindEngineOwnedBlobHandler(typeId))
        blob->SetSize(newDefaults.size());
    return true;
}

} // namespace ECS
} // namespace GameEngine
