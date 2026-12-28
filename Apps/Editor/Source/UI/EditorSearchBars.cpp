#include "UI/EditorSearchBars.h"

#include "Editor/Settings/SettingsStore.h"
#include "Events/Event.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <vector>

namespace GameEngine {

namespace {

using ElementRef = UIElement::WeakRef<>;

// Weak: a reconcile or a rebuild can destroy a registered element before its owner unregisters it.
std::vector<ElementRef> s_Bars;
std::vector<ElementRef> s_FocusTargets;

bool IsRegistered(const std::vector<ElementRef>& refs, const UIElement* element)
{
    return std::any_of(refs.begin(), refs.end(), [element](const ElementRef& ref) { return ref.Get() == element; });
}

// Removes `element` and every destroyed element. A null `element` removes only the destroyed ones.
void Remove(std::vector<ElementRef>& refs, const UIElement* element)
{
    std::erase_if(refs, [element](const ElementRef& ref)
    {
        const UIElement* alive = ref.Get();
        return !alive || alive == element;
    });
}

} // namespace

bool EditorSearchBars::GetAtTop()
{
    if (!s_Loaded)
        LoadFromPreferences();
    return s_AtTop;
}

bool EditorSearchBars::GetAccentFocusOutline()
{
    if (!s_Loaded)
        LoadFromPreferences();
    return s_AccentFocusOutline;
}

void EditorSearchBars::SetAccentFocusOutline(bool enabled)
{
    s_AccentFocusOutline = enabled;
    s_Loaded = true;
    SaveToPreferences();
    ApplyFocusOutlineToAll();
}

void EditorSearchBars::ApplyFocusOutlineToAll()
{
    Remove(s_FocusTargets, nullptr);

    for (const ElementRef& ref : s_FocusTargets)
    {
        UIElement* target = ref.Get();
        ApplyFocusOutline(target);
        target->MarkDirtySubtree(UIElement::StyleDirty | UIElement::VisualDirty);
    }
}

void EditorSearchBars::SetAtTop(bool atTop)
{
    s_AtTop = atTop;
    s_Loaded = true;
    SaveToPreferences();
    ApplyPlacementToAll();
}

void EditorSearchBars::ApplyPlacementToAll()
{
    Remove(s_Bars, nullptr);

    std::vector<UIManager*> managersToRefresh;
    for (const ElementRef& ref : s_Bars)
    {
        UIElement* bar = ref.Get();
        ApplyPlacement(bar);

        UIElement* dirtyRoot = bar->GetParent() ? bar->GetParent() : bar;
        dirtyRoot->MarkDirtySubtree(
            UIElement::StyleDirty | UIElement::LayoutDirty | UIElement::VisualDirty);

        UIManager* manager = bar->GetOwnerManager();
        if (manager && std::find(managersToRefresh.begin(), managersToRefresh.end(), manager) ==
                           managersToRefresh.end())
            managersToRefresh.push_back(manager);
    }

    for (UIManager* manager : managersToRefresh)
        manager->RequestRelayout();
}

void EditorSearchBars::Register(UIElement* searchBar)
{
    if (!searchBar)
        return;

    if (!s_Loaded)
        LoadFromPreferences();

    ApplyPlacement(searchBar);
    RegisterFocusTarget(searchBar);

    Remove(s_Bars, nullptr);
    if (!IsRegistered(s_Bars, searchBar))
        s_Bars.push_back(UIElement::MakeWeakRef(searchBar));
}

void EditorSearchBars::RegisterFocusTarget(UIElement* searchBar)
{
    if (!searchBar)
        return;
    if (!s_Loaded)
        LoadFromPreferences();
    ApplyFocusOutline(searchBar);
    Remove(s_FocusTargets, nullptr);
    if (!IsRegistered(s_FocusTargets, searchBar))
        s_FocusTargets.push_back(UIElement::MakeWeakRef(searchBar));
}

void EditorSearchBars::UnregisterFocusTarget(UIElement* searchBar)
{
    Remove(s_FocusTargets, searchBar);
}

void EditorSearchBars::ApplyFocusOutline(UIElement* searchBar)
{
    if (!searchBar)
        return;
    if (s_AccentFocusOutline)
        searchBar->AddClass("search-accent-focus");
    else
        searchBar->RemoveClass("search-accent-focus");
}

void EditorSearchBars::ApplyPlacement(UIElement* searchBar)
{
    if (!searchBar)
        return;

    if (s_AtTop)
        searchBar->AddClass("search-bar-at-top");
    else
        searchBar->RemoveClass("search-bar-at-top");

    UIElement* parent = searchBar->GetParent();
    if (!parent)
        return;

    if (s_AtTop)
        parent->AddClass("search-bars-at-top");
    else
        parent->RemoveClass("search-bars-at-top");
}

void EditorSearchBars::Unregister(UIElement* searchBar)
{
    if (!searchBar)
        return;

    Remove(s_Bars, searchBar);
    UnregisterFocusTarget(searchBar);
}

void EditorSearchBars::LoadFromPreferences()
{
    static const EventSubscription s_PreferencesRepaired = Editor::SubscribePreferencesRepaired(
        []
        {
            LoadFromPreferences();
            ApplyFocusOutlineToAll();
            ApplyPlacementToAll();
        });

    auto prefs = Editor::OpenEditorPreferences();
    std::string err;
    prefs.Load(&err);

    // A key the profile never saved reads its default, not the value an earlier load left behind.
    s_AtTop = kDefaultAtTop;
    s_AccentFocusOutline = kDefaultAccentFocusOutline;
    prefs.TryGetBool("ui.searchBarsAtTop", s_AtTop);
    prefs.TryGetBool("ui.searchBarsAccentFocusOutline", s_AccentFocusOutline);
    s_Loaded = true;
}

void EditorSearchBars::SaveToPreferences()
{
    auto prefs = Editor::OpenEditorPreferences();
    std::string err;
    prefs.Load(&err); // Load existing to preserve other settings
    
    prefs.SetBool("ui.searchBarsAtTop", s_AtTop);
    prefs.SetBool("ui.searchBarsAccentFocusOutline", s_AccentFocusOutline);
    prefs.Save(&err);
}

} // namespace GameEngine
