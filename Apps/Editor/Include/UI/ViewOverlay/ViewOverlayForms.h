#pragma once

#include <cstdint>

namespace GameEngine::Editor
{

/// The forms of an overlay element, widest first: where a form does not fit, no form before it fits. ViewOverlayHost
/// shows the element where it keeps the most parts (the layer's column, or the first free place; the column on a
/// tie). At a free place the host sets the element's width and places it by the extent of its children.
class ViewOverlayForms
{
  public:
    virtual ~ViewOverlayForms() = default;

    /// The number of forms; 0 while the element shows nothing.
    virtual int GetFormCount() const = 0;

    /// Shows `form`, in [0, GetFormCount()). Form 0 is the widest.
    virtual void ShowForm(int form) = 0;

    /// How many parts of what the element shows `form` keeps. It does not grow from one form to the next; forms that
    /// keep as many parts are equal for the choice of place.
    virtual int GetFormParts(int form) const = 0;

    /// True when `form` may show at a free place out of the column. A form whose controls belong at the top of the
    /// view stays in the column.
    virtual bool CanLeaveColumn(int form) const = 0;

    /// The width in pixels of the region the element is laid out in: the layer's column, or the free place. The host
    /// sets it before it judges a form there, so the element can size itself to the region.
    virtual void SetRegionWidth(float width) = 0;

    /// True when the form the element shows, as laid out now, fits a region `width` pixels wide. Changes nothing.
    virtual bool FitsWidth(float width) const = 0;

    /// Changes whenever a change of what the element shows can change its width or its parts, so the host tries the
    /// wider forms again.
    virtual uint64_t GetContentVersion() const = 0;
};

} // namespace GameEngine::Editor
