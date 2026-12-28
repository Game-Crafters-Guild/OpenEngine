#pragma once

#include "UI/Interaction/Types.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GameEngine::UI::Interaction
{
struct ISelectionModel
{
    virtual ~ISelectionModel() = default;

    // Primary selection anchor used for Shift-range gestures.
    virtual ItemId GetAnchor() const = 0;
    virtual void SetAnchor(ItemId id) = 0;

    // Whether the selection can hold the item. False for 0.
    virtual bool IsSelectable(ItemId id) const = 0;
    virtual bool IsSelected(ItemId id) const = 0;
    // Whether a view draws the item as selected. An anchor that cannot be selected is drawn so while nothing is
    // selected, because the keyboard stands on it.
    virtual bool IsHighlighted(ItemId id) const = 0;
    virtual std::vector<ItemId> GetSelection() const = 0; // stable order not guaranteed

    virtual void Clear() = 0;
    virtual void SetSingle(ItemId id) = 0;
    virtual void Toggle(ItemId id) = 0;

    // Range operations are computed by the view/adapter using current visible order;
    // the selection model is only asked to apply a set.
    virtual void SetSelection(const std::vector<ItemId>& ids, ItemId anchor) = 0;

    // Notifications (simple; can evolve to a signal type later).
    virtual void SetOnChanged(std::function<void()> cb) = 0;
};

class SelectionModel final : public ISelectionModel
{
  public:
    // An item for which `isSelectable` returns false is never part of the selection, however a view or a command
    // picks it. It can be the anchor. Without the function each item is selectable.
    explicit SelectionModel(std::function<bool(ItemId)> isSelectable = {}) : m_IsSelectable(std::move(isSelectable)) {}

    ItemId GetAnchor() const override { return m_Anchor; }
    void SetAnchor(ItemId id) override
    {
        if (m_Anchor == id)
            return;
        m_Anchor = id;
        NotifyChanged();
    }

    bool IsSelectable(ItemId id) const override { return id != 0 && (!m_IsSelectable || m_IsSelectable(id)); }
    bool IsSelected(ItemId id) const override { return m_SelectedSet.find(id) != m_SelectedSet.end(); }
    bool IsHighlighted(ItemId id) const override
    {
        return IsSelected(id) || (id != 0 && id == m_Anchor && m_SelectedSet.empty() && !IsSelectable(id));
    }

    std::vector<ItemId> GetSelection() const override
    {
        std::vector<ItemId> out;
        out.reserve(m_SelectedSet.size());
        for (ItemId id : m_SelectedSet)
            out.push_back(id);
        return out;
    }

    void Clear() override
    {
        if (m_SelectedSet.empty() && m_Anchor == 0)
            return;
        m_SelectedSet.clear();
        m_Anchor = 0;
        NotifyChanged();
    }

    void SetSingle(ItemId id) override
    {
        m_SelectedSet.clear();
        if (IsSelectable(id))
            m_SelectedSet.insert(id);
        m_Anchor = id;
        NotifyChanged();
    }

    void Toggle(ItemId id) override
    {
        if (!IsSelectable(id))
            return;
        auto it = m_SelectedSet.find(id);
        if (it == m_SelectedSet.end())
        {
            m_SelectedSet.insert(id);
            m_Anchor = id;
        }
        else
        {
            m_SelectedSet.erase(it);
            if (m_Anchor == id)
                m_Anchor = 0;
        }
        NotifyChanged();
    }

    void SetSelection(const std::vector<ItemId>& ids, ItemId anchor) override
    {
        m_SelectedSet.clear();
        for (ItemId id : ids)
        {
            if (IsSelectable(id))
                m_SelectedSet.insert(id);
        }
        m_Anchor = anchor;
        NotifyChanged();
    }

    void SetOnChanged(std::function<void()> cb) override { m_OnChanged = std::move(cb); }

  private:
    void NotifyChanged()
    {
        if (m_OnChanged)
            m_OnChanged();
    }

    std::unordered_set<ItemId> m_SelectedSet;
    ItemId m_Anchor = 0;
    std::function<bool(ItemId)> m_IsSelectable;
    std::function<void()> m_OnChanged;
};

/// The index in `items`, a view's data provider, at which a Shift range to the index `to` starts: that of the anchor,
/// else of the item `current`, else `to`. A search by id, because a new order or folder gives an index to another item.
/// An anchor that cannot be selected counts only while the view has a `current` item: the ".." row has one id in each
/// folder.
template <typename Items>
int FindRangeStart(const Items& items, const ISelectionModel& selection, ItemId current, int to)
{
    const ItemId anchor = selection.GetAnchor();
    int start = to;
    for (int index = 0, count = items.GetItemCount(); index < count; ++index)
    {
        const ItemId id = items.GetItemId(index);
        if (id == 0)
            continue;
        if (id == anchor && (current != 0 || selection.IsSelectable(id)))
            return index;
        if (id == current)
            start = index;
    }
    return start;
}

/// The item that Enter opens in a view of `items`, the view's data provider: `current` when the view draws it as
/// selected, else the anchor, else the first selected item. 0 when the view draws no item as selected.
template <typename Items>
ItemId FindItemToOpen(const Items& items, const ISelectionModel& selection, ItemId current)
{
    if (selection.IsHighlighted(current))
        return current;
    ItemId first = 0;
    for (int index = 0, count = items.GetItemCount(); index < count; ++index)
    {
        const ItemId id = items.GetItemId(index);
        if (!selection.IsHighlighted(id))
            continue;
        if (id == selection.GetAnchor())
            return id;
        if (first == 0)
            first = id;
    }
    return first;
}
} // namespace GameEngine::UI::Interaction

