#include "UI/ToolbarDragDrop.h"
#include "Editor/EditorPaths.h"
#include "Editor/Settings/SettingsStore.h"
#include "Types/FlatMap.h"
#include "UI/Controls/Button.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor
{

namespace
{
    // Marks a button whose drag handlers are registered. Setup re-runs on every layout
    // pass, so the membership test is by precomputed id: HasClass(const std::string&)
    // would build a past-SSO temporary per button per pass just to hash it.
    constexpr const char* kInitializedClass = "toolbar-dragdrop-initialized";
    constexpr StringId kInitializedClassId = HashStringId(kInitializedClass);

    UIElement* FindContainerByClass(UIElement* el, StringId classId)
    {
        if (!el) return nullptr;
        if (el->HasClass(classId)) return el;
        for (const auto& child : el->GetChildren())
            if (auto* found = FindContainerByClass(child.get(), classId))
                return found;
        return nullptr;
    }

    struct DropTarget
    {
        int TargetIndex = 0;
        float IndicatorX = 0.0f;
        float IndicatorY = 0.0f;
        float IndicatorHeight = 0.0f;
    };

    bool IsHiddenForLayout(const UIElement& element)
    {
        if (element.GetResolvedStyle().Layout.DisplayMode == DisplayMode::None)
            return true;
        if (const auto display = element.Style().Get(Style::Display);
            display.has_value() && *display == DisplayMode::None)
            return true;
        return false;
    }

    // Resolves the drop slot and indicator box for a wrapped or single-row toolbar:
    // group visible siblings into visual rows by Y band, pick the containing or nearest
    // row by pointer Y, then pick the slot by pointer X within that row alone.
    DropTarget ResolveDropTarget(const UIElement& targetContainer, const UIElement* dragged,
                                 float pointerX, float pointerY, float fallbackHeight)
    {
        DropTarget result;
        result.TargetIndex = 0;
        result.IndicatorX = targetContainer.GetLayoutX();
        result.IndicatorY = targetContainer.GetLayoutY();
        result.IndicatorHeight = fallbackHeight;

        struct SiblingBox
        {
            int ChildIndex = 0;
            float Left = 0.0f;
            float Top = 0.0f;
            float Width = 0.0f;
            float Bottom = 0.0f;
        };

        const auto& targetChildren = targetContainer.GetChildren();
        std::vector<SiblingBox> siblings;
        siblings.reserve(targetChildren.size());
        for (size_t childIndex = 0; childIndex < targetChildren.size(); ++childIndex)
        {
            const UIElement* child = targetChildren[childIndex].get();
            if (!child || child == dragged || IsHiddenForLayout(*child))
                continue;
            const float top = child->GetLayoutY();
            const float height = std::max(0.0f, child->GetLayoutHeight());
            siblings.push_back(SiblingBox{
                static_cast<int>(childIndex),
                child->GetLayoutX(),
                top,
                child->GetLayoutWidth(),
                top + height,
            });
        }
        if (siblings.empty())
            return result;

        std::sort(siblings.begin(), siblings.end(),
                  [](const SiblingBox& first, const SiblingBox& second)
                  {
                      if (first.Top != second.Top)
                          return first.Top < second.Top;
                      if (first.Left != second.Left)
                          return first.Left < second.Left;
                      return first.ChildIndex < second.ChildIndex;
                  });

        struct VisualRow
        {
            float Top = 0.0f;
            float Bottom = 0.0f;
            std::vector<SiblingBox> Items;
        };

        constexpr float kRowOverlapTolerancePx = 0.5f;
        std::vector<VisualRow> rows;
        for (const SiblingBox& sibling : siblings)
        {
            bool joinsLastRow = false;
            if (!rows.empty())
            {
                const VisualRow& row = rows.back();
                const bool rowHasHeight = row.Bottom > row.Top;
                const bool siblingHasHeight = sibling.Bottom > sibling.Top;
                if (rowHasHeight && siblingHasHeight)
                {
                    const float overlap = std::min(row.Bottom, sibling.Bottom) - sibling.Top;
                    joinsLastRow = overlap > kRowOverlapTolerancePx;
                }
                else if (rowHasHeight)
                {
                    joinsLastRow = sibling.Top < row.Bottom - kRowOverlapTolerancePx;
                }
                else
                {
                    joinsLastRow = std::fabs(sibling.Top - row.Top) <= kRowOverlapTolerancePx;
                }
            }

            if (joinsLastRow)
            {
                VisualRow& row = rows.back();
                row.Top = std::min(row.Top, sibling.Top);
                row.Bottom = std::max(row.Bottom, sibling.Bottom);
                row.Items.push_back(sibling);
            }
            else
            {
                VisualRow row;
                row.Top = sibling.Top;
                row.Bottom = sibling.Bottom;
                row.Items.push_back(sibling);
                rows.push_back(std::move(row));
            }
        }

        size_t chosenRowIndex = 0;
        float bestBandDistance = std::numeric_limits<float>::infinity();
        float bestCenterDistance = std::numeric_limits<float>::infinity();
        for (size_t rowIndex = 0; rowIndex < rows.size(); ++rowIndex)
        {
            const VisualRow& row = rows[rowIndex];
            float bandDistance = 0.0f;
            if (pointerY < row.Top)
                bandDistance = row.Top - pointerY;
            else if (pointerY > row.Bottom)
                bandDistance = pointerY - row.Bottom;
            const float centerY = (row.Top + row.Bottom) * 0.5f;
            const float centerDistance = std::fabs(pointerY - centerY);
            if (bandDistance < bestBandDistance ||
                (bandDistance == bestBandDistance && centerDistance < bestCenterDistance))
            {
                bestBandDistance = bandDistance;
                bestCenterDistance = centerDistance;
                chosenRowIndex = rowIndex;
            }
        }

        VisualRow& chosenRow = rows[chosenRowIndex];
        std::sort(chosenRow.Items.begin(), chosenRow.Items.end(),
                  [](const SiblingBox& first, const SiblingBox& second)
                  {
                      if (first.Left != second.Left)
                          return first.Left < second.Left;
                      return first.ChildIndex < second.ChildIndex;
                  });

        size_t dropSlot = chosenRow.Items.size();
        for (size_t itemIndex = 0; itemIndex < chosenRow.Items.size(); ++itemIndex)
        {
            const float centerX = chosenRow.Items[itemIndex].Left + chosenRow.Items[itemIndex].Width * 0.5f;
            if (pointerX < centerX)
            {
                dropSlot = itemIndex;
                break;
            }
        }

        if (dropSlot < chosenRow.Items.size())
        {
            result.IndicatorX = chosenRow.Items[dropSlot].Left;
            result.TargetIndex = chosenRow.Items[dropSlot].ChildIndex;
        }
        else
        {
            const SiblingBox& last = chosenRow.Items.back();
            result.IndicatorX = last.Left + last.Width;
            result.TargetIndex = (chosenRowIndex + 1 < rows.size())
                ? (last.ChildIndex + 1)
                : static_cast<int>(targetChildren.size());
        }

        result.IndicatorY = chosenRow.Top;
        const float rowHeight = chosenRow.Bottom - chosenRow.Top;
        result.IndicatorHeight = (rowHeight > 0.0f) ? rowHeight : fallbackHeight;
        return result;
    }
} // namespace

ToolbarDragDrop::ToolbarDragDrop()
    : m_PreferencesRepaired(
          SubscribePreferencesRepaired([this] { LoadButtonOrder(m_OrderRoot.Get(), m_OrderContainers); }))
{
}
ToolbarDragDrop::~ToolbarDragDrop() = default;

void ToolbarDragDrop::Setup(UIElement* ghostRoot, const std::vector<ContainerConfig>& containers,
                            UIElement* searchRoot)
{
    if (!ghostRoot) return;
    if (!searchRoot) searchRoot = ghostRoot;

    // Re-resolve the container elements every pass — async UXML mounts them late — but
    // assign into the existing rows rather than clearing: std::string assignment reuses
    // its buffer, so a settled pass allocates nothing.
    m_Containers.resize(containers.size());
    for (size_t i = 0; i < containers.size(); ++i)
    {
        ResolvedContainer& rc = m_Containers[i];
        rc.ClassId = HashStringId(containers[i].cssClass);
        rc.SettingsKey = containers[i].settingsKey;
        UIElement* const element = FindContainerByClass(searchRoot, rc.ClassId);
        rc.Element = UIElement::MakeWeakRef(element);
        UIElement* zone = nullptr;
        if (!containers[i].dropZoneCssClass.empty())
            zone = FindContainerByClass(searchRoot, HashStringId(containers[i].dropZoneCssClass));
        rc.DropZone = UIElement::MakeWeakRef(zone ? zone : element);
    }

    // The handlers below read m_Containers through `this` instead of capturing the
    // caller's config by value; a copy per handler is what made a re-Setup allocate.
    auto setupButtonDrag = [this, ghostRoot](Button* btn)
    {
        if (!btn) return;
        if (btn->HasClass(kInitializedClassId)) return;
        btn->AddClass(kInitializedClass);

        btn->RegisterEventHandler(kEventMouseDown, [this, btn](UIEvent& e)
        {
            if (e.Button != 0) return;

            UIElement* container = btn->GetParent();
            if (!container) return;

            // Accept only buttons whose parent is one of our registered containers.
            bool inKnownContainer = false;
            for (const auto& rc : m_Containers)
                if (container->HasClass(rc.ClassId))
                    { inKnownContainer = true; break; }
            if (!inKnownContainer) return;

            m_DraggedToolbarButton   = btn;
            m_DraggedButtonContainer = UIElement::MakeWeakRef(container);
            m_TargetButtonContainer  = m_DraggedButtonContainer;
            m_DragStartX             = e.X;
            m_DragStartY             = e.Y;
            m_DragActive             = false;
            m_CurrentDropIndex       = -1;
            m_DragOrderChanged       = false;

            e.Capture(btn);
            e.Stop();
        });

        btn->RegisterEventHandler(kEventMouseMove, [this, btn, ghostRoot](UIEvent& e)
        {
            if (m_DraggedToolbarButton != btn || !m_DraggedButtonContainer.Get()) return;

            constexpr float kDragThreshold = 5.0f;
            if (!m_DragActive)
            {
                const float dx = e.X - m_DragStartX;
                const float dy = e.Y - m_DragStartY;
                if (std::sqrt(dx * dx + dy * dy) < kDragThreshold) return;

                m_DragActive = true;
                btn->AddClass("dragging");

                const float btnX = btn->GetLayoutX();
                const float btnY = btn->GetLayoutY();
                const float btnW = btn->GetLayoutWidth();
                const float btnH = btn->GetLayoutHeight();

                auto ghost = std::make_unique<Button>();
                ghost->SetId("toolbar-drag-ghost");
                for (const auto& cls : btn->GetClasses())
                    if (cls != "dragging") ghost->AddClass(cls);
                ghost->AddClass("drag-ghost");
                ghost->AddClass("toolbar-drag-ghost");
                ghost->Style()
                    .Set(Style::PositionLeft, StyleLength::Px(btnX))
                    .Set(Style::PositionTop,  StyleLength::Px(btnY))
                    .Set(Style::Width,        StyleLength::Px(btnW))
                    .Set(Style::Height,       StyleLength::Px(btnH));
                m_DragGhostElement = ghost.get();
                ghostRoot->AddChild(std::move(ghost));

                auto indicator = std::make_unique<UIElement>();
                indicator->SetId("toolbar-insertion-indicator");
                indicator->AddClass("toolbar-insertion-indicator");
                indicator->Style().Set(Style::Display, DisplayMode::None);
                m_InsertionIndicator = indicator.get();
                ghostRoot->AddChild(std::move(indicator));
            }

            if (!m_DragActive) return;

            const float btnW = btn->GetLayoutWidth();
            const float btnH = btn->GetLayoutHeight();

            if (m_DragGhostElement)
            {
                m_DragGhostElement->Style()
                    .Set(Style::PositionLeft, StyleLength::Px(e.X - btnW * 0.5f))
                    .Set(Style::PositionTop,  StyleLength::Px(e.Y - btnH * 0.5f))
                    .Set(Style::Width,        StyleLength::Px(btnW))
                    .Set(Style::Height,       StyleLength::Px(btnH));
            }

            // Hit-test each container's drop zone, which is the container itself
            // unless a wider one was configured.
            UIElement* targetContainer = nullptr;
            for (const auto& rc : m_Containers)
            {
                UIElement* c = rc.Element.Get();
                UIElement* zone = rc.DropZone.Get();
                if (!c || !zone) continue;
                constexpr float kHitPad = 3.0f;
                const float cx = zone->GetLayoutX();
                const float cy = zone->GetLayoutY();
                const float cw = zone->GetLayoutWidth();
                const float ch = zone->GetLayoutHeight();
                if (e.X >= cx - kHitPad && e.X < cx + cw + kHitPad &&
                    e.Y >= cy - kHitPad && e.Y < cy + ch + kHitPad)
                {
                    targetContainer = c;
                    break;
                }
            }

            if (!targetContainer)
            {
                if (m_InsertionIndicator)
                    m_InsertionIndicator->Style().Set(Style::Display, DisplayMode::None);
                m_TargetButtonContainer = {};
                m_CurrentDropIndex = -1;
                e.Stop();
                return;
            }

            m_TargetButtonContainer = UIElement::MakeWeakRef(targetContainer);

            const DropTarget drop = ResolveDropTarget(*targetContainer, btn, e.X, e.Y, btnH);

            if (m_InsertionIndicator)
            {
                m_InsertionIndicator->Style()
                    .Set(Style::PositionLeft, StyleLength::Px(drop.IndicatorX))
                    .Set(Style::PositionTop,  StyleLength::Px(drop.IndicatorY))
                    .Set(Style::Height,       StyleLength::Px(drop.IndicatorHeight))
                    .Set(Style::Display,      DisplayMode::Block);
            }
            m_CurrentDropIndex = drop.TargetIndex;
            e.Stop();
        });

        btn->RegisterEventHandler(kEventMouseUp, [this, btn](UIEvent& e)
        {
            if (m_DraggedToolbarButton != btn || e.Button != 0) return;

            const bool wasDragActive = m_DragActive;

            if (wasDragActive && m_CurrentDropIndex >= 0 && m_TargetButtonContainer.Get() && m_DraggedButtonContainer.Get())
            {
                const UIElement::WeakRef<Button> buttonRef = UIElement::MakeWeakRef(btn);
                const UIElement::WeakRef<> sourceRef = m_DraggedButtonContainer;
                const UIElement::WeakRef<> targetRef = m_TargetButtonContainer;
                const std::weak_ptr<bool> token = m_LifetimeToken;
                const int dropIndex = m_CurrentDropIndex;

                btn->PostAction([this, token, buttonRef, sourceRef, targetRef, dropIndex]()
                {
                    // The owning toolbar can be destroyed, and a .uxml hot reload can destroy
                    // the button or either container, between the mouse-up and this action.
                    // Any of those cancels the drop.
                    if (token.expired()) return;
                    Button* dragged = buttonRef.Get();
                    UIElement* sourceContainer = sourceRef.Get();
                    UIElement* targetContainer = targetRef.Get();
                    if (!dragged || !sourceContainer || !targetContainer) return;

                    // Find button's current index in source.
                    int currentIdx = -1;
                    const auto& src = sourceContainer->GetChildren();
                    for (size_t i = 0; i < src.size(); ++i)
                        if (src[i].get() == dragged) { currentIdx = static_cast<int>(i); break; }
                    if (currentIdx < 0) return;

                    if (sourceContainer != targetContainer)
                    {
                        // Cross-container move: only the moved button needs
                        // TakeChild/InsertChild; leave existing target children
                        // in place to avoid disrupting their resolved styles.
                        auto taken = sourceContainer->TakeChild(dragged);
                        if (!taken) return;

                        const int insertIdx = std::min(dropIndex, static_cast<int>(targetContainer->GetChildren().size()));
                        targetContainer->InsertChild(static_cast<size_t>(insertIdx), std::move(taken));

                        m_DragOrderChanged = true;
                    }
                    else
                    {
                        // Same-container reorder: shuffle the children vector
                        // directly instead of TakeChild/AddChild to avoid
                        // detaching elements from the UIManager (which can
                        // disrupt the CSS cascade and cause stale styles).
                        int finalPos = dropIndex;
                        if (dropIndex > currentIdx) finalPos--;
                        if (finalPos == currentIdx) return;

                        auto& children = targetContainer->GetMutableChildren();
                        auto moved = std::move(children[currentIdx]);
                        children.erase(children.begin() + currentIdx);
                        const int insertAt = std::clamp(finalPos, 0, static_cast<int>(children.size()));
                        children.insert(children.begin() + insertAt, std::move(moved));
                        targetContainer->MarkDirty(UIElement::ChildrenDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
                        UIManagerNotifyTreeStructureChanged(targetContainer->GetOwnerManager());

                        m_DragOrderChanged = true;
                    }

                    if (m_DragOrderChanged)
                    {
                        // Find the settings key of the container by its class.
                        auto saveIfKnown = [this](UIElement* container)
                        {
                            for (const auto& rc : m_Containers)
                                if (container && container->HasClass(rc.ClassId))
                                    { SaveButtonOrder(container, rc.SettingsKey); return; }
                        };
                        if (sourceContainer != targetContainer)
                            saveIfKnown(sourceContainer);
                        saveIfKnown(targetContainer);
                    }
                });
            }

            if (wasDragActive)
            {
                btn->RemoveClass("dragging");
                btn->RemoveClass("pressed");
                btn->RemoveClass("active");

                if (m_DragGhostElement)
                {
                    if (UIElement* p = m_DragGhostElement->GetParent()) p->RemoveChild(m_DragGhostElement);
                    m_DragGhostElement = nullptr;
                }
                if (m_InsertionIndicator)
                {
                    if (UIElement* p = m_InsertionIndicator->GetParent()) p->RemoveChild(m_InsertionIndicator);
                    m_InsertionIndicator = nullptr;
                }
            }

            m_DraggedToolbarButton   = nullptr;
            m_DraggedButtonContainer = {};
            m_TargetButtonContainer  = {};
            m_DragOrderChanged       = false;
            m_DragActive             = false;
            m_CurrentDropIndex       = -1;

            if (wasDragActive) e.Stop();
        });
    };

    for (const auto& rc : m_Containers)
    {
        UIElement* const element = rc.Element.Get();
        if (!element) continue;
        for (const auto& child : element->GetChildren())
            if (auto* btn = dynamic_cast<Button*>(child.get()))
                setupButtonDrag(btn);
    }
}

void ToolbarDragDrop::SaveButtonOrder(UIElement* container, const std::string& settingsKey)
{
    if (!container || settingsKey.empty()) return;

    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);

    nlohmann::json ids = nlohmann::json::array();
    for (const auto& child : container->GetChildren())
        if (!child->GetId().empty()) ids.push_back(child->GetId());

    prefs.SetJson(settingsKey, ids);
    (void)prefs.Save(&err);
}

void ToolbarDragDrop::LoadButtonOrder(UIElement* searchRoot, const std::vector<ContainerConfig>& containers)
{
    if (!searchRoot) return;
    m_OrderRoot = UIElement::MakeWeakRef(searchRoot);
    m_OrderContainers = containers;

    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);

    struct LoadedContainer
    {
        UIElement* Element = nullptr;
        std::string SettingsKey;
        std::vector<std::string> SavedOrder;
    };
    std::vector<LoadedContainer> loaded;
    loaded.reserve(containers.size());

    // Resolve and snapshot every container before applying any persisted
    // cross-container moves. This preserves the authored reset order even when
    // a saved button now belongs to a different toolbar group.
    for (const auto& cfg : containers)
    {
        UIElement* container = FindContainerByClass(searchRoot, HashStringId(cfg.cssClass));
        if (!container) continue;

        // Snapshot the UXML-defined order before any reordering, once per container
        // instance: a .uxml hot reload that replaces the container mounts the new
        // authored order, and Reset returns to that one. UXML
        // elements that ship without an id (e.g. <UIElement class="toolbar-gap" />
        // separators) get a stable positional identifier "__noid_<n>__" so
        // ResetButtonOrder can later rebuild the same identifiers from the
        // current children and round-trip them back to their original spot
        // instead of dropping them at the end of their container.
        DefaultOrder& snapshot = m_DefaultOrders.GetOrInsert(cfg.settingsKey);
        if (snapshot.ContainerInstanceId != container->GetInstanceId())
        {
            snapshot.ContainerInstanceId = container->GetInstanceId();
            snapshot.Ids.clear();
            snapshot.Ids.reserve(container->GetChildren().size());
            size_t noIdCounter = 0;
            for (const auto& child : container->GetChildren())
            {
                const std::string& realId = child->GetId();
                if (!realId.empty()) snapshot.Ids.push_back(realId);
                else snapshot.Ids.push_back("__noid_" + std::to_string(noIdCounter++) + "__");
            }
        }

        LoadedContainer state;
        state.Element = container;
        state.SettingsKey = cfg.settingsKey;
        const auto& json = prefs.Json();
        auto it = json.find(cfg.settingsKey);
        if (it != json.end() && it->is_array())
            for (const auto& item : *it)
                if (item.is_string()) state.SavedOrder.push_back(item.get<std::string>());
        loaded.push_back(std::move(state));
    }

    // Saved target lists encode cross-group ownership as well as order, so move
    // each button into its persisted group before reordering within each group.
    FlatMap<std::string, size_t> savedOwner;
    for (size_t containerIndex = 0; containerIndex < loaded.size(); ++containerIndex)
        for (const std::string& id : loaded[containerIndex].SavedOrder)
            savedOwner.InsertOrAssign(id, containerIndex);

    for (size_t targetIndex = 0; targetIndex < loaded.size(); ++targetIndex)
    {
        UIElement* target = loaded[targetIndex].Element;
        for (const std::string& id : loaded[targetIndex].SavedOrder)
        {
            const size_t* owner = savedOwner.Find(id);
            if (!owner || *owner != targetIndex)
                continue;

            bool alreadyInTarget = false;
            for (const auto& child : target->GetChildren())
                if (child->GetId() == id)
                    { alreadyInTarget = true; break; }
            if (alreadyInTarget)
                continue;

            for (LoadedContainer& sourceState : loaded)
            {
                UIElement* source = sourceState.Element;
                if (source == target)
                    continue;

                UIElement* childToMove = nullptr;
                for (const auto& child : source->GetChildren())
                    if (child->GetId() == id)
                        { childToMove = child.get(); break; }
                if (!childToMove)
                    continue;

                auto moved = source->TakeChild(childToMove);
                if (moved)
                    target->InsertChild(target->GetChildren().size(), std::move(moved));
                break;
            }
        }
    }

    // Apply each group's exact saved order after all children are back in their
    // persisted groups. Hidden buttons remain in this child order, so enabling
    // one later restores it at the position where the user moved it.
    for (LoadedContainer& state : loaded)
    {
        UIElement* container = state.Element;
        const std::vector<std::string>& savedOrder = state.SavedOrder;
        if (savedOrder.empty())
            continue;

        // Build id->index map for current children.
        auto& children = container->GetMutableChildren();
        FlatMap<std::string, size_t> indexById;
        indexById.Reserve(children.size());
        for (size_t i = 0; i < children.size(); ++i)
            if (!children[i]->GetId().empty()) indexById.InsertOrAssign(children[i]->GetId(), i);

        // Compute desired final order: saved ids first (filtered to present ids), then remainder.
        std::vector<size_t> newOrder;
        newOrder.reserve(children.size());
        std::vector<bool> used(children.size(), false);
        for (const auto& id : savedOrder)
        {
            const size_t* index = indexById.Find(id);
            if (!index) continue;
            newOrder.push_back(*index);
            used[*index] = true;
        }
        for (size_t i = 0; i < children.size(); ++i)
            if (!used[i]) newOrder.push_back(i);

        if (newOrder.size() != children.size()) continue;

        // Check if already in order to avoid unnecessary dirty.
        bool alreadySorted = true;
        for (size_t i = 0; i < newOrder.size(); ++i)
            if (newOrder[i] != i) { alreadySorted = false; break; }
        if (alreadySorted) continue;

        // Reorder in-place without detaching elements (preserves resolved CSS styles).
        std::vector<std::unique_ptr<UIElement>> sorted(children.size());
        for (size_t i = 0; i < newOrder.size(); ++i)
            sorted[i] = std::move(children[newOrder[i]]);
        children = std::move(sorted);
        container->MarkDirty(UIElement::ChildrenDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
        UIManagerNotifyTreeStructureChanged(container->GetOwnerManager());
    }
}

void ToolbarDragDrop::ResetButtonOrder(UIElement* searchRoot, const std::vector<ContainerConfig>& containers)
{
    if (!searchRoot) return;

    SettingsStore prefs = OpenEditorPreferences();
    std::string err;
    (void)prefs.Load(&err);

    bool changed = false;
    for (const auto& cfg : containers)
    {
        if (prefs.Contains(cfg.settingsKey))
        {
            prefs.Remove(cfg.settingsKey);
            changed = true;
        }

        const DefaultOrder* snapshot = m_DefaultOrders.Find(cfg.settingsKey);
        if (!snapshot) continue;

        UIElement* container = FindContainerByClass(searchRoot, HashStringId(cfg.cssClass));
        if (!container) continue;

        const std::vector<std::string>& defaultIds = snapshot->Ids;
        auto& children = container->GetMutableChildren();

        // Index by id, using the same "__noid_<n>__" key as the snapshot for un-id'd
        // elements so UXML toolbar-gap separators stay in their authored positions
        // instead of being appended to the end as unused children.
        FlatMap<std::string, size_t> indexById;
        indexById.Reserve(children.size());
        size_t noIdCounter = 0;
        for (size_t i = 0; i < children.size(); ++i)
        {
            const std::string& realId = children[i]->GetId();
            if (!realId.empty())
                indexById.InsertOrAssign(realId, i);
            else
                indexById.InsertOrAssign("__noid_" + std::to_string(noIdCounter++) + "__", i);
        }

        std::vector<size_t> newOrder;
        newOrder.reserve(children.size());
        std::vector<bool> used(children.size(), false);
        for (const auto& id : defaultIds)
        {
            const size_t* index = indexById.Find(id);
            if (!index) continue;
            newOrder.push_back(*index);
            used[*index] = true;
        }
        for (size_t i = 0; i < children.size(); ++i)
            if (!used[i]) newOrder.push_back(i);

        if (newOrder.size() != children.size()) continue;

        bool alreadySorted = true;
        for (size_t i = 0; i < newOrder.size(); ++i)
            if (newOrder[i] != i) { alreadySorted = false; break; }
        if (alreadySorted) continue;

        std::vector<std::unique_ptr<UIElement>> sorted(children.size());
        for (size_t i = 0; i < newOrder.size(); ++i)
            sorted[i] = std::move(children[newOrder[i]]);
        children = std::move(sorted);
        container->MarkDirty(UIElement::ChildrenDirty | UIElement::LayoutDirty | UIElement::VisualDirty);
        UIManagerNotifyTreeStructureChanged(container->GetOwnerManager());
    }

    if (changed)
        (void)prefs.Save(&err);
}

} // namespace GameEngine::Editor
