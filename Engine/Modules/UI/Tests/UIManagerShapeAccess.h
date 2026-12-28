#pragma once

// Test-only reads of UIManager's joined-shape state. Friended by UIManager (see the
// `friend struct UIManagerShapeAccess` declaration there).

#include "../Source/ShapeJoin/ShapeGroupPainter.h"
#include "../Source/ShapeJoin/ShapeParts.h"

#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine
{

struct UIManagerShapeAccess
{
    // A slot of the shape part store; null past its end.
    static const UI::ShapePartRecord* ShapePart(const UIManager& ui, uint32_t slot)
    {
        const std::vector<UI::ShapePartRecord>& records = ui.m_ShapeGroupPainter->Records();
        return slot < records.size() ? &records[slot] : nullptr;
    }

    // Queues `element` for a repaint as every repaint route does, and returns how many elements
    // the repaint queue gained.
    static size_t QueueRepaint(UIManager& ui, UIElement& element)
    {
        const size_t before = ui.m_PrimitiveDataDirty.size();
        ui.PushPrimitiveDataDirty(&element);
        return ui.m_PrimitiveDataDirty.size() - before;
    }

    // The joined Rects that the frame draws: entries of the draw order with the shape-parts bit.
    static size_t DrawnJoinedRects(const UIManager& ui)
    {
        size_t count = 0;
        for (const uint32_t slot : ui.m_DrawOrder)
        {
            if (slot < ui.m_PersistentPrimitives.size() &&
                (ui.m_PersistentPrimitives[slot].ModeAndFlags & UI::kPrimShapePartsBit) != 0u)
                ++count;
        }
        return count;
    }

    // The version of the shape part store: it goes up by one for each group that the painter joins.
    static uint64_t JoinedShapesWritten(const UIManager& ui) { return ui.m_ShapeGroupPainter->Version(); }
};

} // namespace GameEngine
