#include "UI/Interaction/TextRunSelection.h"

#include "../TextShapeCache.h"

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Rect.h"
#include "Rendering/Text/FontAtlas.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Label.h"
#include "UI/Internal/TextSelectionAccess.h"
#include "UI/TextSelection.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIPlatform.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::UI
{
namespace
{

// UIEvent::Button for the left mouse button.
constexpr int kLeftButton = 0;

// How far, in logical px, a press moves before it is a drag: a shorter move stays a click, so a
// link under the pointer still opens.
constexpr float kDragThresholdPx = 3.0f;

// How far, in logical px, a drawn line may lie from its label's box edge and still meet it: layout
// and a drawn line can differ by rounding.
constexpr float kBoxEdgeTolerancePx = 0.5f;

// How far the point (x, y) lies outside the box, on each axis; 0 inside it.
struct BoxDistance
{
    float Y = 0.0f;
    float X = 0.0f;

    // The line the pointer is in comes first, then the nearest along it, as a browser picks.
    bool operator<(const BoxDistance& other) const { return Y < other.Y || (Y == other.Y && X < other.X); }
};

BoxDistance DistanceToBox(float x, float y, float left, float top, float width, float height)
{
    return {std::max({top - y, y - (top + height), 0.0f}), std::max({left - x, x - (left + width), 0.0f})};
}

// Every selection alive, so a new one can clear the others of its window. UI thread only.
std::vector<TextRunSelection*>& LiveSelections()
{
    static std::vector<TextRunSelection*> s_Selections;
    return s_Selections;
}

// The cached lines a label was last drawn with; null when it was not drawn since its text changed.
const ITextMeasurable::TextShapeCache* DrawnShape(const Label& label)
{
    const ITextMeasurable::TextShapeCache& cache = label.GetOrCreateTextShapeCache();
    if (cache.Lines.empty() || cache.TextLength != label.GetText().size())
        return nullptr;
    return &cache;
}

// The label's content box, in logical window px.
Mathematics::Rect ContentBoxOf(const Label& label)
{
    const Box4& padding = label.GetLayoutPadding();
    const Box4& border = label.GetResolvedStyle().Layout.BorderWidth;
    return {label.GetLayoutX() + padding.Left + border.Left, label.GetLayoutY() + padding.Top + border.Top,
            label.GetLayoutWidth() - padding.Left - padding.Right - border.Left - border.Right,
            label.GetLayoutHeight() - padding.Top - padding.Bottom - border.Top - border.Bottom};
}

// The line box of drawn line `index`, placed by the rule emission draws with (TextShapeCache.h).
// The cache is in device px; the box is in logical px.
Mathematics::Rect DrawnLineBoxOf(const Label& label, const ITextMeasurable::TextShapeCache& shape, size_t index,
                                 float scale)
{
    const ResolvedStyle& style = label.GetResolvedStyle();
    const Mathematics::Rect content = ContentBoxOf(label);
    const float lineBox = DrawnLineBoxPx(shape, style.Visual, scale);
    DrawnRunAnchor anchor;
    anchor.LeftAnchored = shape.LastRunEllipsized.load(std::memory_order_relaxed);
    const TextAlign align = EffectiveTextAlign(style.Visual, shape.IsRightToLeft);
    return {content.X + DrawnLineLeftPx(shape, index, align, content.Width * scale, anchor) / scale,
            content.Y + DrawnLineTopPx(shape, index, content.Height * scale, lineBox) / scale,
            shape.Lines[index].Width / scale, lineBox / scale};
}

// The line box of the label's first line: from its last draw, or from its content box when it has
// not drawn its present text yet (a word of a Markdown text is one line).
Mathematics::Rect FirstLineBoxOf(const Label& label, float scale)
{
    const ITextMeasurable::TextShapeCache* shape = DrawnShape(label);
    return shape ? DrawnLineBoxOf(label, *shape, 0, scale) : ContentBoxOf(label);
}

// The line box of the label's last line, by the same rule.
Mathematics::Rect LastLineBoxOf(const Label& label, float scale)
{
    const ITextMeasurable::TextShapeCache* shape = DrawnShape(label);
    return shape ? DrawnLineBoxOf(label, *shape, shape->Lines.size() - 1, scale) : ContentBoxOf(label);
}

// Whether the label's first line starts at its content box's left edge (a word, a chip), so its
// fill may cover its left padding and border. A line placed inside a wider box does not.
bool FirstLineStartsTheBox(const Label& label, float scale)
{
    return FirstLineBoxOf(label, scale).X <= ContentBoxOf(label).X + kBoxEdgeTolerancePx;
}

// Whether the label's last line ends at its content box's right edge, by the same rule.
bool LastLineEndsTheBox(const Label& label, float scale)
{
    return LastLineBoxOf(label, scale).Right() >= ContentBoxOf(label).Right() - kBoxEdgeTolerancePx;
}

// Whether the label draws no text: a label of whitespace alone (the space after an inline-code chip).
bool DrawsNothing(const Label& label)
{
    return TrimWhitespaceView(std::string_view(label.GetText())).empty();
}

// Whether `next` starts on the row of `label`'s last line: to its right, with the middle of its first
// line inside that line. Read from layout, so it holds before either label draws.
bool StartsOnTheRowOf(const Label& label, const Label& next, float scale)
{
    const Mathematics::Rect last = LastLineBoxOf(label, scale);
    const Mathematics::Rect first = FirstLineBoxOf(next, scale);
    const float firstMiddle = first.Y + first.Height * 0.5f;
    return next.GetLayoutX() >= last.X && firstMiddle >= last.Y && firstMiddle <= last.Bottom();
}

// How far past `label`'s right edge, in logical px, its fill runs to meet the fill of `next`: to the
// left edge of `next`'s border box, when `next` starts on the row of `label`'s last line.
std::optional<float> ReachToNext(const Label& label, const Label& next, float scale)
{
    if (!StartsOnTheRowOf(label, next, scale))
        return std::nullopt;
    return next.GetLayoutX() - (label.GetLayoutX() + label.GetLayoutWidth());
}

// The nearest element around `element`, up to and including the host, that wraps its children into
// rows (a paragraph's flow); null when there is none.
const UIElement* WrappingFlowOf(const UIElement& element, const UIElement& host)
{
    for (const UIElement* parent = element.GetParent(); parent; parent = parent->GetParent())
    {
        if (parent->GetResolvedStyle().Layout.FlexWrap)
            return parent;
        if (parent == &host)
            break;
    }
    return nullptr;
}

// The top and bottom of one row of the run, in logical px: the border boxes of the lines on it.
struct RowSpan
{
    float Top = std::numeric_limits<float>::max();
    float Bottom = std::numeric_limits<float>::lowest();
    // The row and the row above it are rows of one wrapping flow, so their fills meet.
    bool MeetsRowAbove = false;
};

// The rows that a label's first and last line sit on, as indices into the run's rows.
struct LabelRows
{
    size_t First = 0;
    size_t Last = 0;
};

// Widens `row` so that it holds a line from `top` to `bottom`.
void AddToRow(RowSpan& row, float top, float bottom)
{
    row.Top = std::min(row.Top, top);
    row.Bottom = std::max(row.Bottom, bottom);
}

// Puts the labels' lines in rows: a label's first line joins the row of the label before it when it
// starts on that row, and the last line of a label of several lines starts a row. A row of a wrapping
// flow reaches down to the next row of that flow, so the rows of one paragraph meet.
void FitRows(const UIElement& host, std::span<Label* const> labels, float scale, std::vector<RowSpan>& rows,
             std::vector<LabelRows>& labelRows)
{
    rows.clear();
    labelRows.clear();
    for (size_t index = 0; index < labels.size(); ++index)
    {
        const Label& label = *labels[index];
        if (index == 0 || !StartsOnTheRowOf(*labels[index - 1], label, scale))
        {
            const UIElement* flow = WrappingFlowOf(label, host);
            rows.push_back({.MeetsRowAbove = index > 0 && flow && WrappingFlowOf(*labels[index - 1], host) == flow});
        }
        LabelRows placed{rows.size() - 1, rows.size() - 1};
        const float top = label.GetLayoutY();
        const float bottom = label.GetLayoutY() + label.GetLayoutHeight();
        const ITextMeasurable::TextShapeCache* shape = DrawnShape(label);
        if (shape && shape->Lines.size() > 1)
        {
            AddToRow(rows.back(), top, FirstLineBoxOf(label, scale).Bottom());
            rows.emplace_back();
            AddToRow(rows.back(), LastLineBoxOf(label, scale).Y, bottom);
            placed.Last = rows.size() - 1;
        }
        else
        {
            AddToRow(rows.back(), top, bottom);
        }
        labelRows.push_back(placed);
    }
    for (size_t row = 1; row < rows.size(); ++row)
    {
        if (!rows[row].MeetsRowAbove)
            continue;
        // Two rows of one flow meet on one edge, so a box that runs past its row is not filled twice.
        rows[row - 1].Bottom = std::max(rows[row - 1].Bottom, rows[row].Top);
        rows[row].Top = rows[row - 1].Bottom;
    }
}

} // namespace

TextRunSelection::TextRunSelection(UIElement& host) : m_Host(host)
{
    m_Host.SetFocusable(true);
    m_Host.SetTabIndex(-1);
    m_Handlers = {
        m_Host.RegisterEventHandler(kEventMouseDown, [this](UIEvent& event) { OnMouseDown(event); }),
        m_Host.RegisterEventHandler(kEventMouseMove, [this](UIEvent& event) { OnMouseMove(event); }),
        m_Host.RegisterEventHandler(kEventMouseUp, [this](UIEvent& event) { OnMouseUp(event); }),
        m_Host.RegisterEventHandler(kEventMouseCancel, [this](UIEvent& event) { OnMouseCancel(event); }),
        m_Host.RegisterEventHandler(kEventKeyDown, [this](UIEvent& event) { OnKeyDown(event); }),
        m_Host.RegisterEventHandler(kEventFocusIn, [this](UIEvent&) { OnFocusChanged(true); }),
        m_Host.RegisterEventHandler(kEventFocusOut, [this](UIEvent&) { OnFocusChanged(false); }),
    };
    LiveSelections().push_back(this);
}

TextRunSelection::~TextRunSelection()
{
    std::vector<TextRunSelection*>& live = LiveSelections();
    live.erase(std::remove(live.begin(), live.end(), this), live.end());
    for (const UIElement::EventHandlerToken& token : m_Handlers)
        m_Host.UnregisterEventHandler(token);
}

void TextRunSelection::SetRuns(std::span<const Run> runs)
{
    std::string text;
    m_Labels.clear();
    m_Starts.clear();
    for (const Run& run : runs)
    {
        text += run.Separator;
        m_Labels.push_back(run.Text);
        m_Starts.push_back(text.size());
        text += run.Text->GetText();
    }

    const size_t selectedEnd = static_cast<size_t>(std::max(m_Cursor.SelectionEnd(), 0));
    const bool startKept = selectedEnd <= m_Text.size() &&
                           std::string_view(text).starts_with(std::string_view(m_Text).substr(0, selectedEnd));
    if (!startKept)
        m_Cursor = TextCursor{};
    m_Text = std::move(text);
    PaintSelection();
}

// The press starts a caret here but takes no focus yet: a control around the host (text on a
// button) captures the press and keeps its focus and its click. The release or the drag that
// stays with the host takes the focus.
void TextRunSelection::OnMouseDown(UIEvent& event)
{
    if (event.Button != kLeftButton)
        return;
    const std::optional<int> byte = HitTest(event.X, event.Y);
    if (!byte)
        return;
    m_Cursor.MoveTo(*byte, (event.Mods & Input::kModShift) != 0);
    m_Pressed = true;
    m_Dragging = false;
    m_PressWindowX = event.WindowX;
    m_PressWindowY = event.WindowY;
    ClearOtherSelections();
    PaintSelection();
}

void TextRunSelection::OnMouseMove(UIEvent& event)
{
    if (!m_Pressed)
        return;
    if (!event.ButtonDown)
    {
        m_Pressed = false;
        m_Dragging = false;
        return;
    }
    if (!m_Dragging)
    {
        if (std::hypot(event.WindowX - m_PressWindowX, event.WindowY - m_PressWindowY) < kDragThresholdPx)
            return;
        // From here the release is the drag's: it ends the selection and reaches no label.
        m_Dragging = true;
        event.Capture(&m_Host);
        FocusHost();
    }
    if (const std::optional<int> byte = HitTest(event.X, event.Y))
        m_Cursor.MoveTo(*byte, true);
    event.Stop();
    ClearOtherSelections();
    PaintSelection();
}

void TextRunSelection::OnMouseUp(UIEvent& event)
{
    if (m_Dragging)
        event.Stop();
    if (m_Pressed)
        FocusHost();
    m_Pressed = false;
    m_Dragging = false;
}

void TextRunSelection::OnMouseCancel(UIEvent&)
{
    m_Pressed = false;
    m_Dragging = false;
}

void TextRunSelection::OnKeyDown(UIEvent& event)
{
    const bool primary = Input::IsPrimaryShortcutModifier(event.Mods);
    if (primary && event.Key == Input::kKeyCode_A)
    {
        m_Cursor.Anchor = 0;
        m_Cursor.Caret = static_cast<int>(m_Text.size());
        ClearOtherSelections();
    }
    else if (primary && (event.Key == Input::kKeyCode_C || event.Key == Input::kKeyCode_X))
    {
        // The run is read-only: cut copies, as a read-only text area's does.
        CopySelection(event);
    }
    else if (event.Key == Input::kKeyCode_Escape && m_Cursor.HasSelection())
    {
        m_Cursor.Anchor = -1;
    }
    else
    {
        return;
    }
    event.Stop();
    PaintSelection();
}

void TextRunSelection::OnFocusChanged(bool focused)
{
    m_Focused = focused;
    PaintSelection();
}

void TextRunSelection::FocusHost()
{
    if (UIManager* ui = m_Host.GetOwnerManager())
        ui->FocusElement(&m_Host);
}

void TextRunSelection::ClearOtherSelections()
{
    if (!m_Cursor.HasSelection())
        return;
    const UIManager* ui = m_Host.GetOwnerManager();
    for (TextRunSelection* other : LiveSelections())
    {
        if (other == this || !other->m_Cursor.HasSelection() || other->m_Host.GetOwnerManager() != ui)
            continue;
        other->m_Cursor.Anchor = -1;
        other->PaintSelection();
    }
}

void TextRunSelection::CopySelection(UIEvent& event) const
{
    if (!m_Cursor.HasSelection())
        return;
    IPlatformApi* platform = event.Platform;
    if (!platform)
    {
        const UIManager* ui = m_Host.GetOwnerManager();
        platform = ui ? ui->GetPlatform() : nullptr;
    }
    if (!platform)
        return;
    const size_t start = static_cast<size_t>(m_Cursor.SelectionStart());
    const size_t end = std::min(static_cast<size_t>(m_Cursor.SelectionEnd()), m_Text.size());
    platform->SetClipboardText(m_Text.substr(start, end - start).c_str());
}

std::optional<int> TextRunSelection::HitTest(float x, float y) const
{
    UIManager* ui = m_Host.GetOwnerManager();
    if (!ui)
        return std::nullopt;

    // The label nearest the point, among those drawn with their present text, and the top and bottom
    // of those labels.
    size_t nearest = m_Labels.size();
    BoxDistance nearestDistance{std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    float runTop = std::numeric_limits<float>::max();
    float runBottom = std::numeric_limits<float>::lowest();
    for (size_t index = 0; index < m_Labels.size(); ++index)
    {
        const Label& label = *m_Labels[index];
        if (!DrawnShape(label))
            continue;
        runTop = std::min(runTop, label.GetLayoutY());
        runBottom = std::max(runBottom, label.GetLayoutY() + label.GetLayoutHeight());
        const BoxDistance distance = DistanceToBox(x, y, label.GetLayoutX(), label.GetLayoutY(),
                                                   label.GetLayoutWidth(), label.GetLayoutHeight());
        if (distance < nearestDistance)
        {
            nearest = index;
            nearestDistance = distance;
        }
    }
    if (nearest == m_Labels.size())
        return std::nullopt;
    // Above the text or below it, the caret goes to its start or its end, as in a browser.
    if (y < runTop)
        return 0;
    if (y > runBottom)
        return static_cast<int>(m_Text.size());

    // Its drawn line nearest the point.
    const Label& label = *m_Labels[nearest];
    const ITextMeasurable::TextShapeCache& shape = *DrawnShape(label);
    const ResolvedStyle& style = label.GetResolvedStyle();
    const float scale = std::max(0.01f, ui->GetContentScale());
    size_t line = 0;
    float lineLeft = 0.0f;
    BoxDistance lineDistance{std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    for (size_t index = 0; index < shape.Lines.size(); ++index)
    {
        const Mathematics::Rect box = DrawnLineBoxOf(label, shape, index, scale);
        const BoxDistance distance = DistanceToBox(x, y, box.X, box.Y, box.Width, box.Height);
        if (distance < lineDistance)
        {
            line = index;
            lineLeft = box.X;
            lineDistance = distance;
        }
    }

    const ITextMeasurable::TextShapeCache::Line& drawn = shape.Lines[line];
    Rendering::Text::FontAtlas* font = ui->ResolveFontForStyle(style);
    size_t byte = drawn.ByteStart;
    if (font)
    {
        const std::string_view lineText =
            std::string_view(label.GetText()).substr(drawn.ByteStart, drawn.ByteEnd - drawn.ByteStart);
        font->BuildCaretMapUtf8(lineText, std::max(1.0f, style.Visual.FontSize * scale), m_CaretX,
                                style.Visual.LetterSpacing * scale);
        if (shape.LastRunEllipsized.load(std::memory_order_relaxed))
            MapCaretsThroughEllipsisCut(
                CutLineForEllipsis(shape, line, style.Visual.TextOverflow, ContentBoxOf(label).Width * scale),
                m_CaretX);
        byte += NearestCaretByte(m_CaretX, (x - lineLeft) * scale);
    }
    return static_cast<int>(m_Starts[nearest] + byte);
}

void TextRunSelection::OnHostLayout()
{
    if (m_Cursor.HasSelection())
        PaintSelection();
}

void TextRunSelection::PaintSelection()
{
    const size_t selectedStart = static_cast<size_t>(std::max(m_Cursor.SelectionStart(), 0));
    const size_t selectedEnd = m_Cursor.HasSelection() ? static_cast<size_t>(m_Cursor.SelectionEnd()) : selectedStart;
    UIManager* ui = m_Host.GetOwnerManager();
    const float scale = ui ? std::max(0.01f, ui->GetContentScale()) : 1.0f;
    // Reused across paints on this thread (the UI thread), so a selection allocates once.
    static thread_local std::vector<RowSpan> s_Rows;
    static thread_local std::vector<LabelRows> s_LabelRows;
    if (m_Cursor.HasSelection())
        FitRows(m_Host, m_Labels, scale, s_Rows, s_LabelRows);
    // The label the previous text's fill runs to; its fill starts at its own left edge.
    size_t joinedIndex = m_Labels.size();
    for (size_t index = 0; index < m_Labels.size(); ++index)
    {
        Label& label = *m_Labels[index];
        const size_t start = m_Starts[index];
        const size_t end = start + label.GetText().size();
        TextSegmentation::ByteRange share;
        if (selectedStart < end && selectedEnd > start)
            share = {std::max(selectedStart, start) - start, std::min(selectedEnd, end) - start};
        const bool selected = share.Begin < share.End;
        // A fill covers a label's border box on each side that the selection goes on past and that
        // its line meets, and runs on to the next text on its row. A label of whitespace alone draws
        // nothing, so the band runs over it.
        const bool fromLeftEdge =
            selected && (joinedIndex == index || (selectedStart < start && FirstLineStartsTheBox(label, scale)));
        size_t next = index + 1;
        while (next < m_Labels.size() && DrawsNothing(*m_Labels[next]))
            ++next;
        std::optional<float> reach;
        if (selected && share.End == label.GetText().size() && next < m_Labels.size() && selectedEnd > m_Starts[next])
            reach = ReachToNext(label, *m_Labels[next], scale);
        if (reach)
            joinedIndex = next;
        else if (selected && share.End == label.GetText().size() && selectedEnd > end && LastLineEndsTheBox(label, scale))
            reach = 0.0f;
        // The fill covers the label's rows from top to bottom, so the bands of two rows meet.
        UITextSelectionAccess::RowReach rows;
        if (selected)
        {
            rows.AbovePx = label.GetLayoutY() - s_Rows[s_LabelRows[index].First].Top;
            rows.BelowPx = s_Rows[s_LabelRows[index].Last].Bottom - (label.GetLayoutY() + label.GetLayoutHeight());
        }
        if (UITextSelectionAccess::SetSelection(label, share, selected && m_Focused, fromLeftEdge, reach, rows))
            label.MarkDirty(UIElement::VisualDirty);
    }
}

} // namespace GameEngine::UI
