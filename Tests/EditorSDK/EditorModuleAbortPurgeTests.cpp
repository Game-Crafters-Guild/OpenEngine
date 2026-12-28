// Aborted-load purge across every EditorSDK registry: entries stamped with a refused module's
// exact {moduleId, generation} drop before the module image unmaps, while other generations,
// other modules and unstamped built-in entries stay intact.

#include "ECS/Entity.h"
#include "ECS/ModuleRegistration.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Registries/AssetOpenerRegistry.h"
#include "Editor/Registries/BuildExporterRegistry.h"
#include "Editor/Registries/DebugRequestGateRegistry.h"
#include "Editor/Registries/EditorMenuRegistry.h"
#include "Editor/Registries/EditorModuleRegistries.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "Editor/Registries/EditorPluginRegistry.h"
#include "Editor/Registries/MarkupActionRegistry.h"
#include "Editor/Settings/EditorSettingsRegistry.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "InspectorRegistry.h"
#include "Picking/EditorPickProviders.h"
#include "UI/UIElement.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace ed = GameEngine::Editor;
namespace ecs = GameEngine::ECS;

namespace
{

struct StampScope
{
    StampScope(std::string_view moduleId, std::uint64_t generation)
    {
        ecs::SetActiveRegistrationModule(moduleId, generation);
    }
    ~StampScope() { ecs::ClearActiveRegistrationModule(); }
};

struct PurgeTypedComponent
{
    int Value = 0;
};

class GuardedEditorPlugin final : public ed::IEditorPlugin
{
  public:
    explicit GuardedEditorPlugin(const char* pluginId)
        : m_Descriptor{pluginId, "Guarded Purge Plugin", "1.0.0", true}
    {
    }

    const GameEngine::Plugins::PluginDescriptor& GetDescriptor() const override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "GetDescriptor called on a purged plugin";
        return m_Descriptor;
    }

    void RegisterInspectors() override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "RegisterInspectors called on a purged plugin";
    }

    void BuildHierarchyContextMenu(GameEngine::ContextMenuBuilder&, const ed::HierarchyContextMenuContext&) override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "BuildHierarchyContextMenu called on a purged plugin";
    }

    bool HandleHierarchyCommand(uint32_t, const ed::HierarchyCommandContext&) override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "HandleHierarchyCommand called on a purged plugin";
        return false;
    }

    uint32_t HierarchyCommandForKey(int, int) const override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "HierarchyCommandForKey called on a purged plugin";
        return 0;
    }

    bool ContributesSelectionMask() const override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "ContributesSelectionMask called on a purged plugin";
        return true;
    }

    void CollectSelectionMaskParts(ecs::World&, ecs::EntityHandle, std::vector<ed::SelectionMaskPart>&) override
    {
        if (ForbidVirtualCalls)
            ADD_FAILURE() << "CollectSelectionMaskParts called on a purged plugin";
    }

    bool ForbidVirtualCalls = false;

  private:
    GameEngine::Plugins::PluginDescriptor m_Descriptor;
};

class DummyVcsIntegration final : public GameEngine::IVCSIntegration
{
  public:
    bool Initialize(const std::filesystem::path&, GameEngine::VCSStatusPollHost&, const std::filesystem::path&) override { return false; }
    void Shutdown() override {}
    bool IsAvailable() const override { return false; }
    bool IsRepository() const override { return false; }
    GameEngine::VCSFileStatus GetFileStatus(const std::filesystem::path&) override
    {
        return GameEngine::VCSFileStatus::Clean;
    }
    bool Add(const std::filesystem::path&) override { return false; }
    bool Remove(const std::filesystem::path&) override { return false; }
    bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return false; }
    bool Commit(const std::string&) override { return false; }
    GameEngine::VCSOperationResult Update(const std::atomic<bool>&) override
    {
        return {GameEngine::VCSOperationOutcome::Failed, {}};
    }
    bool Revert(const std::filesystem::path&) override { return false; }
    bool IsIgnored(const std::filesystem::path&) override { return false; }
    void RefreshStatus(const std::filesystem::path&) override {}
    std::filesystem::path GetRepositoryRoot() const override { return {}; }
    std::string GetCurrentBranch() const override { return {}; }
    std::vector<GameEngine::VCSLogEntry> GetLog(const std::filesystem::path&, int) override { return {}; }
    std::filesystem::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}
};

bool ContainsPlugin(const std::vector<ed::IEditorPlugin*>& plugins, const ed::IEditorPlugin* target)
{
    return std::find(plugins.begin(), plugins.end(), target) != plugins.end();
}

} // namespace

TEST(EditorModuleAbortPurge, PluginPurgeDropsExactGenerationWithoutVirtualDispatch)
{
    auto& registry = ed::EditorPluginRegistry::Get();
    static GuardedEditorPlugin survivingOtherGen("test.purge.otherGen");
    static GuardedEditorPlugin survivingOtherModule("test.purge.otherModule");
    static GuardedEditorPlugin survivingBuiltIn("test.purge.builtIn");

    {
        auto doomed = std::make_unique<GuardedEditorPlugin>("test.purge.doomed");
        {
            StampScope stamp("PurgePluginPack", 1);
            registry.RegisterPlugin(*doomed);
        }
        {
            StampScope stamp("PurgePluginPack", 2);
            registry.RegisterPlugin(survivingOtherGen);
        }
        {
            StampScope stamp("OtherPluginPack", 1);
            registry.RegisterPlugin(survivingOtherModule);
        }
        registry.RegisterPlugin(survivingBuiltIn);

        // Prime cached enabled state and selection-mask contributor list before purging.
        ASSERT_TRUE(ContainsPlugin(registry.GetEnabledPlugins(), doomed.get()));
        ecs::World world(nullptr);
        std::vector<ed::SelectionMaskPart> parts;
        registry.CollectSelectionMaskParts(world, ecs::EntityHandle{}, parts);

        // Empty module id and mismatched generation purge nothing.
        EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("", 0), 0u);
        EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgePluginPack", 99), 0u);

        // Purging must not invoke any virtual method on the aborted plugin.
        doomed->ForbidVirtualCalls = true;
        EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgePluginPack", 1), 1u);
        EXPECT_FALSE(ContainsPlugin(registry.GetPlugins(), doomed.get()));
        // Destroy the plugin immediately to model the unmapped image.
        doomed.reset();

        // Subsequent reads and registrations must not touch the dropped plugin.
        const std::vector<ed::IEditorPlugin*> enabled = registry.GetEnabledPlugins();
        EXPECT_TRUE(ContainsPlugin(enabled, &survivingOtherGen));
        EXPECT_TRUE(ContainsPlugin(enabled, &survivingOtherModule));
        EXPECT_TRUE(ContainsPlugin(enabled, &survivingBuiltIn));
        EXPECT_EQ(registry.HierarchyCommandForKey(0, 0), 0u);
        registry.CollectSelectionMaskParts(world, ecs::EntityHandle{}, parts);

        static GuardedEditorPlugin afterPurge("test.purge.after");
        registry.RegisterPlugin(afterPurge);
        EXPECT_TRUE(ContainsPlugin(registry.GetPlugins(), &afterPurge));
    }
}

TEST(EditorModuleAbortPurge, PanelRegistryPurgesEntriesAndScrubsPendingDelivery)
{
    auto& registry = ed::EditorPanelRegistry::Get();
    std::vector<std::string> deliveredPanels;
    std::vector<std::string> deliveredSheets;
    std::vector<std::string> deliveredOverlays;
    ed::EditorPanelRegistry::Consumers consumers;
    consumers.Panel = [&deliveredPanels](const ed::EditorPanelDescriptor& descriptor)
    { deliveredPanels.push_back(descriptor.PanelId); };
    consumers.StyleSheet = [&deliveredSheets](const ed::EditorStyleSheetContribution& contribution)
    { deliveredSheets.push_back(contribution.AssetSourceAlias + ":" + contribution.StyleAssetPath); };
    consumers.Overlay = [&deliveredOverlays](const ed::EditorOverlayDescriptor& descriptor)
    { deliveredOverlays.push_back(descriptor.OverlayId); };
    registry.SetConsumers(std::move(consumers));
    deliveredPanels.clear();
    deliveredSheets.clear();
    deliveredOverlays.clear();

    {
        StampScope stamp("PurgePanelPack", 3);
        ed::EditorPanelDescriptor panel;
        panel.PanelId = "PurgeTestPanel";
        panel.Factory = []() { return std::unique_ptr<GameEngine::UIElement>{}; };
        registry.RegisterPanel(std::move(panel));
        registry.RegisterEditorStyleSheet({"purge-panel-pack", "Editor/UI/PurgePanel.css"});
        registry.RegisterOverlay({"purgeTest.overlay", []() { return std::unique_ptr<GameEngine::UIElement>{}; }});
        registry.RegisterPanelType({"PurgeTestPanelType", []() { return std::unique_ptr<GameEngine::UIElement>{}; }});
    }

    EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgePanelPack", 3), 4u);
    registry.DeliverPendingRegistrations();
    registry.SetConsumers({});

    ed::EditorPanelDescriptor found;
    EXPECT_FALSE(registry.TryGetPanel("PurgeTestPanel", found));
    EXPECT_EQ(registry.CreatePanelOfType("PurgeTestPanelType"), nullptr);
    EXPECT_TRUE(deliveredPanels.empty());
    EXPECT_TRUE(deliveredSheets.empty());
    EXPECT_TRUE(deliveredOverlays.empty());
}

TEST(EditorModuleAbortPurge, MenuRegistryPurgesWithoutShiftingCommandIds)
{
    auto& registry = ed::EditorMenuRegistry::Get();
    (void)registry.ConsumeDirty();

    GameEngine::ScopedSubscription abortedHandle;
    uint32_t toolbarCommandId = 0;
    uint32_t folderCommandId = 0;
    uint32_t assetCommandId = 0;
    constexpr uint32_t kFixedCommandId = 0xF0FE8567u;
    const std::vector<std::filesystem::path> files = {"Assets/A.png"};
    {
        StampScope stamp("PurgeMenuPack", 4);
        abortedHandle = registry.RegisterMenuItem({.Path = "Tools/Purge Menu Item", .Action = [] {}});
        registry.RegisterDirectoryMenuItem(
            {.Path = "Purge Folder Item",
             .Action = [](const std::filesystem::path&) { return ed::EditorMenuItemOutcome::NoFile(); }});
        registry.RegisterAssetMenuItem(
            {.Path = "Purge Asset Item",
             .AppliesTo = [](std::span<const std::filesystem::path>) { return true; },
             .Action = [](std::span<const std::filesystem::path>, ed::UndoRedoService*)
             { return ed::EditorMenuItemOutcome::NoFile(); }});
        registry.RegisterCommand({kFixedCommandId, [](std::string*) { return true; }});
    }

    for (const ed::EditorMenuItemSnapshot& item : registry.Snapshot())
    {
        if (item.Path == "Tools/Purge Menu Item")
            toolbarCommandId = item.CommandId;
    }
    for (const ed::EditorDirectoryMenuItemSnapshot& item : registry.DirectoryMenuSnapshot())
    {
        if (item.Path == "Purge Folder Item")
            folderCommandId = item.CommandId;
    }
    for (const ed::EditorAssetMenuItemSnapshot& item : registry.AssetMenuSnapshot(files))
    {
        if (item.Path == "Purge Asset Item")
            assetCommandId = item.CommandId;
    }
    ASSERT_NE(toolbarCommandId, 0u);
    ASSERT_NE(folderCommandId, 0u);
    ASSERT_NE(assetCommandId, 0u);
    (void)registry.ConsumeDirty();

    EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgeMenuPack", 4), 4u);
    EXPECT_TRUE(registry.ConsumeDirty());
    EXPECT_FALSE(registry.TryInvoke(toolbarCommandId));
    EXPECT_FALSE(registry.TryInvokeDirectoryItem(folderCommandId, "Assets", {}, {}));
    EXPECT_FALSE(registry.TryInvokeAssetItem(assetCommandId, files, nullptr, {}, {}));
    EXPECT_EQ(registry.InvokeCommand(kFixedCommandId, nullptr), ed::EditorCommandResult::NotFound);

    // Destroying the aborted module's subscription handle is a safe no-op.
    abortedHandle.Reset();

    // Re-registering under the same Path reuses the reserved command id.
    const GameEngine::ScopedSubscription freshHandle =
        registry.RegisterMenuItem({.Path = "Tools/Purge Menu Item", .Action = [] {}});
    uint32_t reusedCommandId = 0;
    for (const ed::EditorMenuItemSnapshot& item : registry.Snapshot())
    {
        if (item.Path == "Tools/Purge Menu Item")
            reusedCommandId = item.CommandId;
    }
    EXPECT_EQ(reusedCommandId, toolbarCommandId);
}

TEST(EditorModuleAbortPurge, DebugGateRegistryPurgesHeldAndActiveGates)
{
    auto& registry = ed::DebugRequestGateRegistry::Get();
    const ed::DebugRequestGateContext context{"ping"};

    // Gate registered while a RequestScope is open lands in the held queue and must drop before scope close.
    {
        ed::DebugRequestGateRegistry::RequestScope scope(registry, context);
        StampScope stamp("PurgeGatePack", 1);
        ed::DebugRequestGate heldGate;
        heldGate.GateId = "purge.held";
        heldGate.Before = [](const ed::DebugRequestGateContext&) { return ed::DebugRequestVerdict{}; };
        heldGate.ClaimedMethods = {"purge_held_method"};
        registry.Register(std::move(heldGate));
        EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgeGatePack", 1), 1u);
    }
    EXPECT_FALSE(registry.IsClaimed("purge_held_method"));

    // Gate registered outside a RequestScope lands in active gates and drops on purge.
    {
        StampScope stamp("PurgeGatePack", 2);
        ed::DebugRequestGate activeGate;
        activeGate.GateId = "purge.active";
        activeGate.Before = [](const ed::DebugRequestGateContext&) { return ed::DebugRequestVerdict{}; };
        activeGate.ClaimedMethods = {"purge_active_method"};
        registry.Register(std::move(activeGate));
    }
    ASSERT_TRUE(registry.IsClaimed("purge_active_method"));
    EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgeGatePack", 2), 1u);
    EXPECT_FALSE(registry.IsClaimed("purge_active_method"));
}

TEST(EditorModuleAbortPurge, InspectorRegistryPurgesEveryStampedSurface)
{
    auto& registry = GameEngine::InspectorRegistry::Get();
    constexpr ecs::ComponentTypeId kByIdType = 0xE566;
    const auto noopInspector = [](const GameEngine::InspectorContext&) {};

    const std::size_t bannersBefore = registry.GetEntityBanners(GameEngine::EntityBannerPlacement::BeforeComponents).size();
    const std::size_t rowsBefore = registry.GetAssetSelectionRows().size();

    {
        StampScope stamp("PurgeInspectorPack", 5);
        registry.RegisterComponentInspector<PurgeTypedComponent>(noopInspector);
        registry.RegisterComponentInspectorByTypeId(kByIdType, noopInspector);
        registry.RegisterAssetInspector(GameEngine::AssetType::NavigationGrid, noopInspector);
        registry.RegisterEntityBanner("purge.banner", GameEngine::EntityBannerPlacement::BeforeComponents,
                                      noopInspector);
        registry.RegisterAssetSelectionRow("purge.row", noopInspector);
        registry.SetComponentOverridesAnswerer([](ecs::World&, ecs::EntityHandle, ecs::ComponentTypeId)
                                               { return GameEngine::ComponentOverrides{.Overridden = true}; });
        registry.SetOverrideMenuAnswerer([](const GameEngine::OverrideMenuTarget&)
                                         { return std::vector<GameEngine::OverrideMenuEntry>{{"Revert", "", [] {}}}; });
        registry.RegisterAssetLoadingSuffix(GameEngine::AssetType::NavigationGrid,
                                            [](const GameEngine::GUID&) { return std::string("loading"); });
    }

    ASSERT_NE(registry.TryGetComponentInspector<PurgeTypedComponent>(), nullptr);
    ASSERT_NE(registry.TryGetComponentInspector(kByIdType), nullptr);
    ASSERT_NE(registry.TryGetAssetInspector(GameEngine::AssetType::NavigationGrid), nullptr);

    EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgeInspectorPack", 5), 8u);
    EXPECT_EQ(registry.TryGetComponentInspector<PurgeTypedComponent>(), nullptr);
    EXPECT_EQ(registry.TryGetComponentInspector(ecs::GetComponentTypeId<PurgeTypedComponent>()), nullptr);
    EXPECT_EQ(registry.TryGetComponentInspector(kByIdType), nullptr);
    EXPECT_EQ(registry.TryGetAssetInspector(GameEngine::AssetType::NavigationGrid), nullptr);
    EXPECT_FALSE(registry.IsComponentInspectorOwnedBy(kByIdType, "PurgeInspectorPack"));
    EXPECT_FALSE(registry.IsAssetInspectorOwnedBy(GameEngine::AssetType::NavigationGrid, "PurgeInspectorPack"));
    EXPECT_EQ(registry.GetEntityBanners(GameEngine::EntityBannerPlacement::BeforeComponents).size(), bannersBefore);
    EXPECT_EQ(registry.GetAssetSelectionRows().size(), rowsBefore);
    ecs::World world(nullptr);
    EXPECT_FALSE(registry.QueryComponentOverrides(world, ecs::EntityHandle{}, kByIdType).Overridden);
    EXPECT_TRUE(registry.QueryOverrideMenu({}).empty());
    EXPECT_TRUE(registry.AssetLoadingSuffix(GameEngine::AssetType::NavigationGrid, GameEngine::GUID{}).empty());
}

TEST(EditorModuleAbortPurge, FanOutPurgesAndDescribesPinsAcrossAllRegistries)
{
    constexpr ecs::ComponentTypeId kFanOutType = 0xE568;
    static DummyVcsIntegration dummyVcs;
    auto doomedPlugin = std::make_unique<GuardedEditorPlugin>("test.fanout.plugin");
    GameEngine::ScopedSubscription menuHandle;

    {
        StampScope stamp("PurgeFanOutPack", 11);
        ed::EditorPluginRegistry::Get().RegisterPlugin(*doomedPlugin);

        ed::EditorPanelDescriptor panel;
        panel.PanelId = "FanOutPanel";
        panel.Factory = []() { return std::unique_ptr<GameEngine::UIElement>{}; };
        ed::EditorPanelRegistry::Get().RegisterPanel(std::move(panel));

        ed::EditorComponentTraits traits;
        traits.DisplayName = "FanOutTraits";
        ed::EditorComponentTraitsRegistry::Get().Register(kFanOutType, std::move(traits));

        ed::Picking::EditorPickProvider pickProvider;
        pickProvider.Resolve = [](ecs::World&, ecs::EntityHandle, ed::Picking::SyntheticMeshPick&) { return false; };
        ed::Picking::EditorPickProviderRegistry::Get().Register(kFanOutType, std::move(pickProvider));

        ed::EditorVcsProviderDescriptor vcsProvider;
        vcsProvider.TypeId = "fanout-vcs";
        vcsProvider.DisplayName = "FanOut VCS";
        vcsProvider.Detect = [](const std::filesystem::path&) { return false; };
        vcsProvider.Integration = []() -> GameEngine::IVCSIntegration& { return dummyVcs; };
        vcsProvider.Initialize = [](const std::filesystem::path&, GameEngine::VCSStatusPollHost&, std::function<void()>) { return false; };
        ed::EditorVcsProviderRegistry::Get().RegisterProvider(std::move(vcsProvider));

        GameEngine::InspectorRegistry::Get().RegisterComponentInspectorByTypeId(
            kFanOutType, [](const GameEngine::InspectorContext&) {});

        ed::DebugRequestGate gate;
        gate.GateId = "fanout.gate";
        gate.Before = [](const ed::DebugRequestGateContext&) { return ed::DebugRequestVerdict{}; };
        gate.ClaimedMethods = {"fanout_method"};
        ed::DebugRequestGateRegistry::Get().Register(std::move(gate));

        ed::MarkupAction action;
        action.Id = "fanout.action";
        action.Label = "FanOut Action";
        action.Action = [](const ecs::World&, ecs::EntityHandle) {};
        ed::MarkupActionRegistry::Get().Register(std::move(action));

        menuHandle = ed::EditorMenuRegistry::Get().RegisterMenuItem({.Path = "Tools/FanOut Item", .Action = [] {}});

        ed::SettingsCategoryDescriptor settingsCategory;
        settingsCategory.CategoryId = "fanoutSettings";
        settingsCategory.Title = "FanOut";
        ed::EditorSettingsRegistry::Get().RegisterCategory(std::move(settingsCategory));

        ed::BuildExporterDescriptor exporter;
        exporter.ExporterId = "fanout.exporter";
        exporter.DisplayName = "FanOut Export";
        exporter.HandlesPlatform = [](std::string_view name) { return name == "fanout.platform"; };
        exporter.Run = [](const GameEngine::BuildSettings&, GameEngine::BuildPipeline&,
                          const ed::BuildExporterDescriptor::ProgressCallback&) { return false; };
        ed::BuildExporterRegistry::Get().Register(std::move(exporter));

        ed::AssetOpenerDescriptor opener;
        opener.OpenerId = "fanout.opener";
        opener.HandlesExtension = [](std::string_view extension) { return extension == ".fanouttest"; };
        opener.Open = [](const std::filesystem::path&) { return true; };
        ed::AssetOpenerRegistry::Get().Register(std::move(opener));
    }

    const std::string pinsBefore = ed::EditorModuleRegistries::DescribeModulePins("PurgeFanOutPack");
    EXPECT_NE(pinsBefore.find("editor plugin 'test.fanout.plugin'"), std::string::npos);
    EXPECT_NE(pinsBefore.find("dockable panel 'FanOutPanel'"), std::string::npos);
    EXPECT_NE(pinsBefore.find("menu item 'Tools/FanOut Item'"), std::string::npos);
    EXPECT_NE(pinsBefore.find("Settings category 'fanoutSettings'"), std::string::npos);
    EXPECT_NE(pinsBefore.find("build exporter 'fanout.exporter'"), std::string::npos);
    EXPECT_NE(pinsBefore.find("asset opener 'fanout.opener'"), std::string::npos);

    doomedPlugin->ForbidVirtualCalls = true;
    EXPECT_EQ(ed::EditorModuleRegistries::PurgeModuleRegistrations("PurgeFanOutPack", 11), 12u);
    doomedPlugin.reset();

    const std::string pinsAfter = ed::EditorModuleRegistries::DescribeModulePins("PurgeFanOutPack");
    EXPECT_NE(pinsAfter.find("no stamped editor-registry entries"), std::string::npos) << pinsAfter;

    const auto traitsSnapshot = ed::EditorComponentTraitsRegistry::Get().Snapshot();
    EXPECT_FALSE(std::any_of(traitsSnapshot->begin(), traitsSnapshot->end(),
                             [kFanOutType](const auto& entry) { return entry.first == kFanOutType; }));
    ed::SettingsCategoryDescriptor foundSettings;
    EXPECT_FALSE(ed::EditorSettingsRegistry::Get().TryGet("fanoutSettings", foundSettings));
    ed::EditorVcsProviderDescriptor foundVcs;
    EXPECT_FALSE(ed::EditorVcsProviderRegistry::Get().TryGet("fanout-vcs", foundVcs));
    EXPECT_FALSE(ed::DebugRequestGateRegistry::Get().IsClaimed("fanout_method"));
    const auto actions = ed::MarkupActionRegistry::Get().GetActions();
    EXPECT_FALSE(std::any_of(actions.begin(), actions.end(),
                             [](const ed::MarkupAction* entry) { return entry && entry->Id == "fanout.action"; }));
    ed::BuildExporterDescriptor foundExporter;
    EXPECT_FALSE(ed::BuildExporterRegistry::Get().TryFindForPlatform("fanout.platform", foundExporter));
    EXPECT_FALSE(ed::AssetOpenerRegistry::Get().Open("sample.fanouttest"));
}
