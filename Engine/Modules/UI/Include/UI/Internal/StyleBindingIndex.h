#pragma once

#include "AssetCore/GUID.h"
#include "Types/Types.h"
#include "UI/UIElement.h"

#include <span>
#include <vector>

namespace GameEngine
{
struct UIHotReloadTestAccess;
}

namespace GameEngine::UI
{

/// UI-thread-only index of the UIStyle assets that attached sheets to a UI, read from both sides:
/// the bindings of one target, and the targets of one asset. An element stays while it lives, also
/// detached; a destroyed one leaves at the next RemoveDestroyed.
class StyleBindingIndex
{
  public:
    struct Binding
    {
        GUID Style;
        // The sheets that the asset gave the target last. They find its slots in the target's flat
        // sheet list, and they live until the target has its next ones.
        std::vector<StylesheetHandle> Cascade;
    };

    struct Target
    {
        UIElement::WeakRef<> Element;  // empty for the whole tree
        std::vector<Binding> Bindings; // in the order of attachment
    };

    /// The id of the whole tree. An element's id is its instance id, and those start at 1.
    static constexpr uint64 kWholeTree = 0;
    static uint64 IdOf(const UIElement* element) { return element ? element->GetInstanceId() : kWholeTree; }

    /// Bind `style`, which gave the sheets `cascade`, to `element`, or to the whole tree when it is
    /// null. False, with no change, when the binding exists already.
    bool Add(UIElement* element, const GUID& style, std::vector<StylesheetHandle> cascade);
    void Remove(const UIElement* element, const GUID& style);
    /// Drop every element that is destroyed. Reads the whole index: one call for a frame, never
    /// one for an element.
    void RemoveDestroyed();

    /// Null when nothing is bound to it. The pointer is valid until the next change of the index.
    Target* Find(uint64 targetId);
    /// The ids of the targets that `style` is bound to directly, in the order of attachment.
    std::span<const uint64> TargetsOf(const GUID& style) const;

#if GE_DEBUG_INSTRUMENTATION
    /// Bindings that the calls of this index read so far.
    uint64 DebugReadBindings() const { return m_ReadBindings; }
#endif

  private:
    void CountReads([[maybe_unused]] size_t bindings)
    {
#if GE_DEBUG_INSTRUMENTATION
        m_ReadBindings += bindings;
#endif
    }

    FastHashMap<uint64, Target> m_Targets;
    FastHashMap<GUID, std::vector<uint64>> m_TargetsOfStyle;
#if GE_DEBUG_INSTRUMENTATION
    uint64 m_ReadBindings = 0;
#endif

    friend struct GameEngine::UIHotReloadTestAccess;
};

} // namespace GameEngine::UI
