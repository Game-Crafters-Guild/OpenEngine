#include "Editor/Registries/StatusBarItemRegistry.h"

#include "Logger/Logger.h"
#include "UI/ActivateOnRelease.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <cassert>
#include <memory>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr const char* kContainerId = "StatusBarItems";
constexpr const char* kLabelIdPrefix = "StatusBarItem.";
constexpr const char* kLabelClass = "bottom-toolbar-status";
constexpr const char* kItemClass = "bottom-toolbar-status-item";
constexpr const char* kActionClass = "bottom-toolbar-status-item-action";
constexpr const char* kHiddenClass = "hidden";

std::string LabelIdOf(const std::string& itemId)
{
    return kLabelIdPrefix + itemId;
}

Label* FindOrCreateLabel(UIElement& container, const StatusBarItem& item, StringId labelId)
{
    if (auto* label = dynamic_cast<Label*>(container.FindById(labelId)))
        return label;
    auto owned = std::make_unique<Label>();
    owned->SetId(LabelIdOf(item.Id));
    owned->AddClass(kLabelClass);
    owned->AddClass(kItemClass);
    owned->AddClass(kHiddenClass);
    if (item.OnClick)
    {
        owned->AddClass(kActionClass);
        EditorUI::ActivateOnRelease(*owned, item.OnClick);
    }
    Label* const label = owned.get();
    container.AddChild(std::move(owned));
    return label;
}
} // namespace

void StatusBarItemRegistry::Register(StatusBarItem item)
{
    // Two items under one id would share one label, and one item's text would never show.
    const bool duplicate = std::any_of(m_Items.begin(), m_Items.end(),
                                       [&item](const PolledItem& existing) { return existing.Item.Id == item.Id; });
    if (duplicate)
    {
        Logger::Log::Error("Status bar item '{}' is already registered; give each item its own id.", item.Id);
        assert(!duplicate && "a status bar item id is registered once");
        return;
    }
    const StringId labelId = HashStringId(LabelIdOf(item.Id));
    m_Items.push_back(PolledItem{std::move(item), labelId, {}});
}

void StatusBarItemRegistry::Update(std::chrono::duration<double> elapsed, UIElement* root)
{
    m_SinceLastPoll += elapsed;
    if (m_SinceLastPoll < kPollInterval)
        return;
    m_SinceLastPoll = std::chrono::duration<double>::zero();

    UIElement* const container = root ? root->FindById(HashStringId(kContainerId)) : nullptr;
    if (!container)
        return;
    for (PolledItem& polled : m_Items)
    {
        polled.Item.Display(polled.Display);
        const StatusBarItemDisplay& display = polled.Display;
        Label* const label = FindOrCreateLabel(*container, polled.Item, polled.LabelId);
        // Both setters copy only a value that differs from the label's.
        label->SetText(display.Text);
        if (label->GetTooltip() != display.Tooltip)
            label->SetTooltip(display.Tooltip);
        if (display.Text.empty())
            label->AddClass(kHiddenClass);
        else
            label->RemoveClass(kHiddenClass);
    }
}

} // namespace GameEngine::Editor
