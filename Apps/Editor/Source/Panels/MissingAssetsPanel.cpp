#include "Panels/MissingAssetsPanel.h"

#include "Assets/AssetsShownByPath.h"
#include "EditorPanelIds.h"
#include "MissingAssetTracker.h"
#include "Logger/Logger.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/DockTab.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{

MissingAssetsPanel::MissingAssetsPanel()
    : DockPanel("Missing Assets")
{
    AddClass("missing-assets-panel");

    auto root = std::make_unique<UIElement>();
    root->AddClass("missing-assets-root");

    auto header = std::make_unique<UIElement>();
    header->AddClass("missing-assets-header");

    auto status = std::make_unique<Label>();
    status->AddClass("missing-assets-status");
    status->SetText("No missing assets detected.");
    m_StatusLabel = status.get();
    header->AddChild(std::move(status));

    auto refresh = std::make_unique<Button>();
    refresh->AddClass("small");
    refresh->AddClass("secondary");
    refresh->AddClass("missing-assets-refresh");
    refresh->SetText("Refresh");
    refresh->SetTooltip("Rescan the active scene for unresolved asset references");
    refresh->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OnRefreshClicked(); });
    // Icon as a real child rather than the button's background image: the
    // button is a flex row, so the icon takes its own track and cannot land
    // under the label. Index 0 — Button's constructor already made the label
    // child 0, and the icon belongs ahead of it.
    auto refreshIcon = std::make_unique<UIElement>();
    refreshIcon->AddClass("missing-assets-refresh-icon");
    refresh->InsertChild(0, std::move(refreshIcon));
    m_RefreshButton = refresh.get();
    header->AddChild(std::move(refresh));

    root->AddChild(std::move(header));

    auto scroll = std::make_unique<ScrollView>();
    scroll->AddClass("missing-assets-scroll");

    auto list = std::make_unique<UIElement>();
    list->AddClass("missing-assets-list");
    m_ListContainer = list.get();

    scroll->AddContent(std::move(list));
    root->AddChild(std::move(scroll));

    AddChild(std::move(root));
}

MissingAssetsPanel::~MissingAssetsPanel()
{
    DetachTracker();
}

void MissingAssetsPanel::DetachTracker()
{
    // Unsubscribing does not join a rescan callback already running, and the
    // action it posted outlives this panel in the dispatcher queue, so the flag
    // — not the unsubscribe — is what keeps a rebuild off a destroyed panel.
    if (m_SubscriptionAlive)
        m_SubscriptionAlive->store(false, std::memory_order_release);
    m_SubscriptionAlive.reset();
    m_TrackerSubscription.Reset();
}

void MissingAssetsPanel::SetTracker(MissingAssetTracker* tracker)
{
    if (m_Tracker == tracker)
        return;
    DetachTracker();
    m_Tracker = tracker;
    if (m_Tracker)
    {
        m_SubscriptionAlive = std::make_shared<std::atomic_bool>(true);
        // Defer rebuild via PostAction so we don't mutate the UI tree from a
        // listener that may itself fire during a UI-tree walk.
        m_TrackerSubscription = m_Tracker->AddListener([this, alive = m_SubscriptionAlive]()
        {
            if (!alive->load(std::memory_order_acquire))
                return;
            this->PostAction([this, alive]()
            {
                if (!alive->load(std::memory_order_acquire))
                    return;
                this->RebuildList();
            });
        });
    }
    RebuildList();
}

void MissingAssetsPanel::OnRefreshClicked()
{
    if (!m_Tracker)
    {
        Logger::Log::Info("MissingAssetsPanel: no tracker bound; refresh skipped.");
        return;
    }
    m_Tracker->RescanActive();
}

std::string MissingAssetsPanel::StatusText(std::size_t missing, std::size_t shownByPath)
{
    const std::string count = std::to_string(missing) + " missing asset reference(s)";
    if (shownByPath == 0)
        return missing == 0 ? "No missing assets detected." : count + ":";
    return (missing == 0 ? "No missing assets" : count) + ", " + std::to_string(shownByPath) + " found by path only:";
}

void MissingAssetsPanel::AddShownByPath(const std::vector<AssetShownByPath>& shown)
{
    if (shown.empty())
        return;
    const auto addLabel = [](UIElement& parent, const char* styleClass, std::string text)
    {
        auto label = std::make_unique<Label>();
        label->AddClass(styleClass);
        label->SetText(std::move(text));
        parent.AddChild(std::move(label));
    };
    auto section = std::make_unique<UIElement>();
    section->AddClass("missing-assets-section");
    addLabel(*section, "missing-assets-row-title", "Found by path only");
    addLabel(*section, "missing-assets-hint",
             "These assets are used because their files are at the saved path. The project does not know the assets "
             "that were saved there, so each of these can be the right one or another one.");
    m_ListContainer->AddChild(std::move(section));
    for (const AssetShownByPath& asset : shown)
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("missing-assets-row");
        std::string title = asset.UserName;
        if (asset.Places > 1)
            title += "  •  " + std::to_string(asset.Places) + " places";
        addLabel(*row, "missing-assets-row-title", std::move(title));
        addLabel(*row, "missing-assets-row-path", "uses: " + asset.ShownFile);
        addLabel(*row, "missing-assets-hint", asset.Advice);
        row->SetTooltip("uses: " + asset.ShownFile + "\nsaved guid: " + asset.Guid.ToString());
        m_ListContainer->AddChild(std::move(row));
    }
}

void MissingAssetsPanel::RebuildList()
{
    if (!m_ListContainer)
        return;
    // Drain children one-by-one — UIElement has no clear-all helper.
    m_ListContainer->RemoveAllChildren();

    if (!m_Tracker)
    {
        if (m_StatusLabel)
            m_StatusLabel->SetText("Tracker not bound.");
        return;
    }

    const auto entries = m_Tracker->GetMissing();
    const std::vector<AssetShownByPath> shownByPath = m_Tracker->GetShownByPath();
    if (m_StatusLabel)
        m_StatusLabel->SetText(StatusText(entries.size(), shownByPath.size()));

    // Push count badge into the dock tab. The tab is a child of the docking
    // root, looked up by id "tab:<panelId>" — there's no automatic title→tab
    // sync today, so we mutate the tab's Label directly. Falls back silently
    // if the tab hasn't materialized yet (panel not docked / not opened).
    const std::string baseTitle = "Missing Assets";
    const std::size_t rowCount = entries.size() + shownByPath.size();
    const std::string tabText = rowCount == 0 ? baseTitle : baseTitle + " (" + std::to_string(rowCount) + ")";
    SetTitle(tabText);
    if (auto* mgr = GetOwnerManager())
    {
        if (auto* root = mgr->GetRootElement())
        {
            if (auto* tab = dynamic_cast<DockTab*>(root->FindById(HashStringId(std::string("tab:") + EditorPanelIds::MissingAssets))))
                tab->SetText(tabText);
        }
    }

    for (const auto& e : entries)
    {
        auto row = std::make_unique<UIElement>();
        row->AddClass("missing-assets-row");

        // Header: entity name + component.property
        std::string header = e.EntityName;
        header += "  •  ";
        header += e.ComponentName;
        if (!e.PropertyName.empty())
            header += "." + e.PropertyName;
        auto headerLabel = std::make_unique<Label>();
        headerLabel->AddClass("missing-assets-row-title");
        headerLabel->SetText(header);
        row->AddChild(std::move(headerLabel));

        // A reference that was authored in another project can have no path.
        const std::string pathText =
            e.Path().empty() ? "path: unknown (the project has no record of it)" : "path: " + e.Path();
        auto pathLabel = std::make_unique<Label>();
        pathLabel->AddClass("missing-assets-row-path");
        pathLabel->SetText(pathText);
        pathLabel->SetTooltip(pathText);
        row->AddChild(std::move(pathLabel));

        auto guidLabel = std::make_unique<Label>();
        guidLabel->AddClass("missing-assets-row-guid");
        guidLabel->SetText("guid: " + e.Guid.ToString());
        row->AddChild(std::move(guidLabel));

        m_ListContainer->AddChild(std::move(row));
    }
    AddShownByPath(shownByPath);
}

} // namespace GameEngine
