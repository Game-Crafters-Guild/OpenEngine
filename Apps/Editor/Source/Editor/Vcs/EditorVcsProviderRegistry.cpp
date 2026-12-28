#include "Editor/Vcs/EditorVcsProviderRegistry.h"

#include "Logger/Logger.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <algorithm>
#include <utility>

namespace GameEngine::Editor
{

EditorVcsProviderRegistry& EditorVcsProviderRegistry::Get()
{
    static EditorVcsProviderRegistry s_Instance;
    return s_Instance;
}

void EditorVcsProviderRegistry::RegisterProvider(EditorVcsProviderDescriptor descriptor)
{
    if (descriptor.TypeId.empty() || descriptor.DisplayName.empty() || !descriptor.Detect ||
        !descriptor.Integration || !descriptor.Initialize)
    {
        Logger::Log::Error(
            "EditorVcsProviderRegistry: rejecting provider registration '{}' — TypeId, "
            "DisplayName, Detect, Integration and Initialize are all required",
            descriptor.TypeId.empty() ? descriptor.DisplayName : descriptor.TypeId);
        return;
    }

    const ECS::ModuleRegistrationStamp stamp = ECS::GetActiveRegistrationModule();

    IVCSIntegration* replaced = nullptr;
    const auto sameId = [&](const Entry& existing) {
        return existing.Descriptor.TypeId == descriptor.TypeId;
    };
    const auto existing = std::find_if(m_Providers.begin(), m_Providers.end(), sameId);
    if (existing != m_Providers.end())
    {
        // Replace-forward: the previous module DLL stays mapped for the
        // process lifetime, so swapping the descriptor is safe. The observer
        // gets the old integration to disconnect it loudly.
        Logger::Log::Info("EditorVcsProviderRegistry: provider '{}' re-registered (module "
                          "reload); replacing forward",
                          descriptor.TypeId);
        replaced = &existing->Descriptor.Integration();
        existing->Descriptor = descriptor;
        existing->Module = stamp;
    }
    else
    {
        m_Providers.push_back(Entry{descriptor, stamp});
    }

    // Keep detection order stable and load-order independent.
    std::stable_sort(m_Providers.begin(), m_Providers.end(),
                     [](const Entry& a, const Entry& b) {
                         if (a.Descriptor.DetectionOrder != b.Descriptor.DetectionOrder)
                             return a.Descriptor.DetectionOrder < b.Descriptor.DetectionOrder;
                         return a.Descriptor.TypeId < b.Descriptor.TypeId;
                     });

    if (m_Observer)
        m_Observer(descriptor, replaced);
}

std::vector<EditorVcsProviderDescriptor> EditorVcsProviderRegistry::Snapshot() const
{
    std::vector<EditorVcsProviderDescriptor> out;
    out.reserve(m_Providers.size());
    for (const Entry& entry : m_Providers)
        out.push_back(entry.Descriptor);
    return out;
}

bool EditorVcsProviderRegistry::TryGet(std::string_view typeId,
                                       EditorVcsProviderDescriptor& outDescriptor) const
{
    const auto it = std::find_if(m_Providers.begin(), m_Providers.end(),
                                 [&](const Entry& entry) { return entry.Descriptor.TypeId == typeId; });
    if (it == m_Providers.end())
        return false;
    outDescriptor = it->Descriptor;
    return true;
}

std::string EditorVcsProviderRegistry::DetectWorkspace(const std::filesystem::path& projectRoot) const
{
    if (projectRoot.empty())
        return {};

    for (const Entry& entry : m_Providers)
    {
        if (entry.Descriptor.Detect(projectRoot))
            return entry.Descriptor.TypeId;
    }
    return {};
}

IVCSIntegration* EditorVcsProviderRegistry::ActiveIntegration() const
{
    for (const Entry& entry : m_Providers)
    {
        IVCSIntegration& integration = entry.Descriptor.Integration();
        if (integration.IsRepository())
            return &integration;
    }
    return nullptr;
}

std::string EditorVcsProviderRegistry::ActiveTypeId() const
{
    for (const Entry& entry : m_Providers)
    {
        if (entry.Descriptor.Integration().IsRepository())
            return entry.Descriptor.TypeId;
    }
    return {};
}

bool EditorVcsProviderRegistry::TryGetActiveProvider(EditorVcsProviderDescriptor& outDescriptor) const
{
    for (const Entry& entry : m_Providers)
    {
        if (entry.Descriptor.Integration().IsRepository())
        {
            outDescriptor = entry.Descriptor;
            return true;
        }
    }
    return false;
}

void EditorVcsProviderRegistry::SetRegistrationObserver(RegistrationObserver observer)
{
    m_Observer = std::move(observer);

    // Replay for providers that registered before the observer existed, so
    // attach order never decides whether a provider is seen.
    if (m_Observer)
        for (const Entry& entry : m_Providers)
            m_Observer(entry.Descriptor, nullptr);
}

void EditorVcsProviderRegistry::NotifyBadgeSettingsChanged() const
{
    if (m_BadgeSettingsChangedHandler)
        m_BadgeSettingsChangedHandler();
}

void EditorVcsProviderRegistry::SetBadgeSettingsChangedHandler(std::function<void()> handler)
{
    m_BadgeSettingsChangedHandler = std::move(handler);
}

void EditorVcsProviderRegistry::SetRemoteOperationRunner(VcsRemoteOperationRunner* runner)
{
    m_RemoteOperationRunner.store(runner, std::memory_order_release);
}

VcsRemoteOperationRunner* EditorVcsProviderRegistry::RemoteOperationRunner() const
{
    return m_RemoteOperationRunner.load(std::memory_order_acquire);
}

std::size_t EditorVcsProviderRegistry::PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation)
{
    if (moduleId.empty())
        return 0;
    return std::erase_if(m_Providers, [moduleId, generation](const Entry& entry)
                         { return entry.Module.Matches(moduleId, generation); });
}

void EditorVcsProviderRegistry::AppendModulePins(std::string_view moduleId,
                                                 std::vector<std::string>& outPins) const
{
    if (moduleId.empty())
        return;
    for (const Entry& entry : m_Providers)
    {
        if (entry.Module.ModuleId == moduleId)
            outPins.push_back("VCS provider '" + entry.Descriptor.TypeId + "'");
    }
}

} // namespace GameEngine::Editor
