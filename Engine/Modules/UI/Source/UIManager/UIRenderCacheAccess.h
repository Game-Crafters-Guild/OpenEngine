#pragma once

#include "UI/UIElement.h"

namespace GameEngine
{

// The render path's access to UIElement's render cache: the element's slots in UIManager's
// persistent buffers, the primitive walk's frame stamps and the queue and focus bits. Only
// UIManager writes it; a slot index that disagrees with its buffers frees another element's slots.
struct UIRenderCacheAccess
{
    using RenderCache = UIElement::RenderCache;

    static RenderCache& Cache(UIElement& element) { return element.m_RenderCache; }
    static const RenderCache& Cache(const UIElement& element) { return element.m_RenderCache; }
};

} // namespace GameEngine
