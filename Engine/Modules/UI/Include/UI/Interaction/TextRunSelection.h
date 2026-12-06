#pragma once

#include "UI/TextCursor.h"
#include "UI/UIElement.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class Label;
struct UIEvent;
} // namespace GameEngine

namespace GameEngine::UI
{

/// One selection over labels that read as one text (a Markdown document, a status line): drag,
/// Ctrl/Cmd+A, C, X and Escape act on it, a click with no drag still reaches its label, and a new
/// selection clears the others of its window. Each label paints its share under its glyphs. UI thread only.
class TextRunSelection
{
public:
    /// One label of the run, and the text that joins it to the label before it in the copied text
    /// (a space between the parts of a status line, a blank line between two paragraphs).
    struct Run
    {
        Label* Text = nullptr;
        std::string_view Separator;
    };

    /// Subscribes to `host`'s pointer, key and focus events. The selection must outlive them: the
    /// host owns it, or owns the object that owns it.
    explicit TextRunSelection(UIElement& host);
    ~TextRunSelection();

    TextRunSelection(const TextRunSelection&) = delete;
    TextRunSelection& operator=(const TextRunSelection&) = delete;

    /// Replaces the labels of the run, in reading order. Call it every time the host's labels
    /// change: the run keeps raw pointers. A selection inside the start that the new text shares
    /// with the old one stays (a reply that streams in grows at its end); any other collapses.
    void SetRuns(std::span<const Run> runs);

    /// Call from the OnPostLayout of the host or of an element that holds it: the band between two
    /// texts on one row is placed from their layout, so it follows a reflow and new labels before
    /// they draw. Does nothing while no text is selected.
    void OnHostLayout();

private:
    void OnMouseDown(UIEvent& event);
    void OnMouseMove(UIEvent& event);
    void OnMouseUp(UIEvent& event);
    void OnMouseCancel(UIEvent& event);
    void OnKeyDown(UIEvent& event);
    void OnFocusChanged(bool focused);

    /// The byte of the joined text nearest to the point (`x`, `y`), in the host's layout space: the
    /// text's start for a point above all of it, and its end for a point below all of it.
    std::optional<int> HitTest(float x, float y) const;
    /// Gives every label its share of the selection, and redraws the labels whose share changed.
    void PaintSelection();
    void CopySelection(UIEvent& event) const;
    /// Takes the focus for the host, so the selection's keys reach it.
    void FocusHost();
    /// Collapses every other selection of the host's window when this one holds text.
    void ClearOtherSelections();

    UIElement& m_Host;
    std::vector<UIElement::EventHandlerToken> m_Handlers;
    /// The joined text of the run, and where each label's text starts in it.
    std::string m_Text;
    std::vector<Label*> m_Labels;
    std::vector<size_t> m_Starts;
    TextCursor m_Cursor;
    bool m_Focused = false;
    /// A left press on the run is down; m_Dragging once it moved far enough to be a drag.
    bool m_Pressed = false;
    bool m_Dragging = false;
    float m_PressWindowX = 0.0f;
    float m_PressWindowY = 0.0f;
    /// A line's caret map, reused by every hit test.
    mutable std::vector<float> m_CaretX;
};

} // namespace GameEngine::UI
