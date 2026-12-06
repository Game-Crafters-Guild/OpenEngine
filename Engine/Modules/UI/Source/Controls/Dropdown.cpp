#include "UI/Controls/Dropdown.h"

#include "../Layout/DropdownPopupPlacement.h"
#include "Input/KeyCodes.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Controls/Scrollbar.h"
#include "UI/Layout/ElementOverrideHelpers.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cstring>
#include <sstream>

namespace GameEngine {

namespace {

// Returned for an option that declares no art class and for an out-of-range
// index, so callers can hold a reference either way.
const std::string kNoArtClass;

// A closed popup has no layout height, so its first placement estimates one from
// the row metrics in widgets.css (a text or icon row) and controls/Dropdown.css
// (a picture row: the 48 px picture with its padding and margins).
constexpr float kEstimatedRowHeight = 24.0f;
constexpr float kEstimatedPictureRowHeight = 58.0f;
constexpr float kEstimatedPopupPadding = 4.0f;

// The picture row's layout, pinned to the editor mount like the control's stylesheet so
// a project file of the same name cannot replace it.
constexpr const char* kPictureRowLayoutPath = "editor:UI/controls/DropdownPictureRow.uxml";
// The text row with a line under its label, pinned like the picture row.
constexpr const char* kDescriptionRowLayoutPath = "editor:UI/controls/DropdownDescriptionRow.uxml";
// The class of a text row's description while its row is lit (controls/Dropdown.css).
constexpr const char* kHoveredDescriptionClass = "dropdown-text-row-description-hovered";
// The class of the one lit row of an open list: the keys and a moving pointer move it (controls/Dropdown.css).
constexpr const char* kHighlightedRowClass = "dropdown-item-highlighted";
// The class of every row of a Dropdown list: the lit row alone draws the hover look (controls/Dropdown.css).
constexpr const char* kOptionRowClass = "dropdown-option-row";
// The class of the popup's vertical ScrollView (defaults.css suppresses horizontal scrollbars on it).
constexpr const char* kItemsScrollClass = "dropdown-items-scroll";
// Rows stepped by PageUp/PageDown before the viewport has a measured height.
constexpr int kFallbackPageStepRows = 5;
// A row edge within this many layout pixels of the view's edge counts as inside the view.
constexpr float kRowInViewTolerance = 0.5f;
// Placement-settled passes that OnPostLayout waits for a shown vertical scrollbar to leave display none.
constexpr int kMaxPendingScrollWaitPasses = 2;

// Parse #rrggbb or #rgb to ARGB (0xAARRGGBB). Returns 0 and false on failure.
static bool TryParseHexColor(const char* s, uint32_t& outArgb)
{
    if (!s || s[0] != '#' || std::strlen(s) < 4)
        return false;
    auto hexNibble = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return (uint8_t)(c - '0');
        if (c >= 'a' && c <= 'f') return (uint8_t)(10 + (c - 'a'));
        if (c >= 'A' && c <= 'F') return (uint8_t)(10 + (c - 'A'));
        return 0xFFu;
    };
    const size_t len = std::strlen(s);
    uint8_t r, g, b;
    if (len >= 7)
    {
        r = (uint8_t)((hexNibble(s[1]) << 4) | hexNibble(s[2]));
        g = (uint8_t)((hexNibble(s[3]) << 4) | hexNibble(s[4]));
        b = (uint8_t)((hexNibble(s[5]) << 4) | hexNibble(s[6]));
    }
    else if (len >= 4)
    {
        r = hexNibble(s[1]) * 17u;
        g = hexNibble(s[2]) * 17u;
        b = hexNibble(s[3]) * 17u;
    }
    else
        return false;
    outArgb = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    return true;
}

// A row with an icon or a picture keeps its text in a child Label, so the row
// itself stays a flex container instead of a text-measure leaf; a picture row
// nests it one level down, in the text column. Either way this is the Label the
// option's color applies to.
static Label* ItemTextLabel(Label* row)
{
    for (const auto& child : row->GetChildren())
    {
        if (auto* text = dynamic_cast<Label*>(child.get()))
            return text;
        for (const auto& grandchild : child->GetChildren())
        {
            if (auto* text = dynamic_cast<Label*>(grandchild.get()))
                return text;
        }
    }
    return row;
}

static UIElement* ChildWithClass(const UIElement& parent, const char* className)
{
    for (const auto& child : parent.GetChildren())
    {
        if (child->HasClass(className))
            return child.get();
    }
    return nullptr;
}

static Label* TextRowDescriptionLabel(Label& row)
{
    UIElement* column = ChildWithClass(row, "dropdown-item-text");
    if (!column)
        return nullptr;
    return dynamic_cast<Label*>(ChildWithClass(*column, "dropdown-text-row-description"));
}

static bool AnyOptionDeclares(const std::vector<Dropdown::Option>& options, std::string Dropdown::Option::*field)
{
    return std::any_of(options.begin(), options.end(),
                       [field](const Dropdown::Option& option) { return !(option.*field).empty(); });
}

static void ApplyOptionColorToItemLabel(Label* raw, const Dropdown::Option& opt, bool isSelected, bool isHighlighted)
{
    if (isSelected || isHighlighted)
    {
        raw->Style().Reset(Style::Color);
        return;
    }
    if (!opt.color.empty())
    {
        uint32_t argb = 0;
        if (TryParseHexColor(opt.color.c_str(), argb))
            raw->Style().Set(Style::Color, argb);
        else
            raw->Style().Reset(Style::Color);
    }
    else
        raw->Style().Reset(Style::Color);
}

} // namespace

Dropdown::~Dropdown()
{
}

Dropdown::Dropdown()
    : DismissablePopup(this)
{
    AddClass("dropdown");
    // Control styling is a UI module UIStyle asset.
    RequestSubtreeStyleAssetPath("UI/controls/Dropdown.css", "editor");
    SetFocusable(true);
    EnsureHeader();
    EnsureItemsContainer();
}

void Dropdown::SetMode(Mode mode)
{
    if (m_Mode == mode)
        return;
    m_Mode = mode;
}

void Dropdown::SetOptions(const std::vector<Option>& options, int selectedIndex)
{
    m_Options = options;
    const OptionArt art = AnyOptionDeclares(m_Options, &Option::pictureClass) ? OptionArt::Picture
                          : AnyOptionDeclares(m_Options, &Option::iconClass)  ? OptionArt::Icon
                                                                              : OptionArt::None;
    EnsureHeader();
    if (art != m_OptionArt)
        RemoveHeaderArt();
    m_OptionArt = art;
    m_HighlightedIndex = -1;
    m_ItemsStale = true;
    EnsureItemsContainer();
    UpdatePopupWidthClass();
    RebuildUiItems();

    if (!m_Options.empty())
    {
        if (selectedIndex < 0 || selectedIndex >= static_cast<int>(m_Options.size()))
            selectedIndex = 0;
        SetSelectedIndex(selectedIndex);
        // SetSelectedIndex may early-return (same index) without updating the
        // header — force a refresh so the label reflects the new option set.
        UpdateHeaderLabel();
    }
    else
    {
        m_SelectedIndex = -1;
        Field<std::string>::SetValue(std::string());
        NotifyValueChanging();
        NotifyValueChanged();
        UpdateHeaderLabel();
    }
}

void Dropdown::SetOptionsFromLabels(const std::vector<std::string>& labels, int selectedIndex)
{
    std::vector<Option> options;
    options.reserve(labels.size());
    for (const auto& label : labels)
    {
        Option opt;
        opt.value = label;
        opt.label = label;
        options.push_back(std::move(opt));
    }
    SetOptions(options, selectedIndex);
}

void Dropdown::SetOptionsFromString(const std::string& csv)
{
    std::vector<std::string> labels;
    std::stringstream        ss(csv);
    std::string              item;
    while (std::getline(ss, item, ','))
    {
        labels.push_back(TrimWhitespace(std::move(item)));
    }
    SetOptionsFromLabels(labels);
}

void Dropdown::SetNoSelectionText(std::string text)
{
    if (m_NoSelectionText == text)
        return;
    m_NoSelectionText = std::move(text);
    UpdateHeaderLabel();
}

void Dropdown::SetHeaderText(std::string text)
{
    if (m_HeaderText == text)
        return;
    m_HeaderText = std::move(text);
    UpdateHeaderLabel();
}

const Dropdown::Option* Dropdown::SelectedOption() const
{
    if (m_SelectedIndex < 0 || m_SelectedIndex >= static_cast<int>(m_Options.size()))
    {
        return nullptr;
    }
    return &m_Options[static_cast<size_t>(m_SelectedIndex)];
}

bool Dropdown::IsSelectable(int index) const
{
    return index >= 0 && index < static_cast<int>(m_Options.size()) && !m_Options[static_cast<size_t>(index)].action;
}

void Dropdown::ChooseRow(int index)
{
    if (index < 0 || index >= static_cast<int>(m_Options.size()))
        return;
    if (!m_Options[static_cast<size_t>(index)].action)
    {
        SetSelectedIndex(index);
        return;
    }
    // The action may set new options, so it gets a copy of the value.
    const std::string value = m_Options[static_cast<size_t>(index)].value;
    if (m_OnAction)
        m_OnAction(value);
}

const std::string& Dropdown::GetSelectedValue() const
{
    static const std::string kEmpty;
    const Option* selected = SelectedOption();
    return selected ? selected->value : kEmpty;
}

const std::string& Dropdown::GetSelectedLabel() const
{
    static const std::string kEmpty;
    const Option* selected = SelectedOption();
    return selected ? selected->label : kEmpty;
}

float Dropdown::WidthForLabel(std::string_view label) const
{
    UIManager* ui = GetOwnerManager();
    if (!ui || !m_HeaderContainer || !m_HeaderLabel)
        return 0.0f;
    const float text = ui->MeasureTextWidth(*m_HeaderLabel, label);
    if (text <= 0.0f)
        return 0.0f;
    const auto& labelLayout = m_HeaderLabel->GetResolvedStyle().Layout;
    float width = text + UI::Layout::HorizontalInsetPx(*this) +
                  UI::Layout::HorizontalInsetPx(*m_HeaderContainer) + UI::Layout::HorizontalInsetPx(*m_HeaderLabel) +
                  labelLayout.Margin.Left + labelLayout.Margin.Right;
    const float gap = m_HeaderContainer->GetResolvedStyle().Layout.ColumnGap;
    for (const UIElement* part : {static_cast<const UIElement*>(m_HeaderArt), static_cast<const UIElement*>(m_Chevron)})
    {
        if (!part || part->GetResolvedStyle().Layout.DisplayMode == DisplayMode::None)
            continue;
        const auto& layout = part->GetResolvedStyle().Layout;
        width += part->GetLayoutWidth() + layout.Margin.Left + layout.Margin.Right + gap;
    }
    return width;
}

void Dropdown::SetSelectedValue(const std::string& value)
{
    // An action row's value names no selection: it leaves the selection as it is.
    for (size_t i = 0; i < m_Options.size(); ++i)
    {
        if (m_Options[i].value == value && !m_Options[i].action)
        {
            SetSelectedIndex(static_cast<int>(i));
            return;
        }
    }
}

void Dropdown::SetSelectedIndex(int index)
{
    if (!IsSelectable(index))
        index = -1;

    if (m_SelectedIndex == index)
        return;

    m_SelectedIndex = index;

    if (m_SelectedIndex >= 0)
    {
        const auto& opt = m_Options[static_cast<size_t>(m_SelectedIndex)];
        if (GetValue() != opt.value)
        {
            Field<std::string>::SetValue(opt.value);
            NotifyValueChanging();
            NotifyValueChanged();
        }
    }
    else
    {
        if (!GetValue().empty())
        {
            Field<std::string>::SetValue(std::string());
            NotifyValueChanging();
            NotifyValueChanged();
        }
    }

    UpdateHeaderLabel();
    SyncItemSelectionClasses();
}

void Dropdown::SetSelectedIndexWithoutNotify(int index)
{
    if (!IsSelectable(index))
        index = -1;

    if (m_SelectedIndex == index)
        return;

    m_SelectedIndex = index;

    // Mirror SetSelectedIndex's backing-value update, but via the field's
    // without-notify path so OnValueChanged (which commits an edit) does not
    // fire. SetValueWithoutNotify already short-circuits an unchanged value.
    if (m_SelectedIndex >= 0)
        Field<std::string>::SetValueWithoutNotify(m_Options[static_cast<size_t>(m_SelectedIndex)].value);
    else
        Field<std::string>::SetValueWithoutNotify(std::string());

    UpdateHeaderLabel();
    SyncItemSelectionClasses();
}

void Dropdown::SyncItemSelectionClasses()
{
    for (size_t index = 0; index < m_ItemRows.size() && index < m_Options.size(); ++index)
    {
        Label* raw = m_ItemRows[index];
        const bool isSelected = (static_cast<int>(index) == m_SelectedIndex);
        const bool isHighlighted = static_cast<int>(index) == m_HighlightedIndex;
        if (isSelected)
            raw->AddClass("selected");
        else
            raw->RemoveClass("selected");

        const bool wasHighlighted = raw->HasClass(kHighlightedRowClass);
        if (isHighlighted != wasHighlighted)
        {
            if (isHighlighted)
                raw->AddClass(kHighlightedRowClass);
            else
                raw->RemoveClass(kHighlightedRowClass);
            if (Label* description = TextRowDescriptionLabel(*raw))
            {
                if (isHighlighted)
                    description->AddClass(kHoveredDescriptionClass);
                else
                    description->RemoveClass(kHoveredDescriptionClass);
            }
        }
        ApplyOptionColorToItemLabel(ItemTextLabel(raw), m_Options[index], isSelected, isHighlighted);
    }
}

void Dropdown::SetHighlightedIndex(int index, bool scrollIntoView)
{
    const int count = static_cast<int>(m_Options.size());
    const int nextIndex = (index >= 0 && index < count) ? index : -1;
    if (m_HighlightedIndex != nextIndex)
    {
        m_HighlightedIndex = nextIndex;
        SyncItemSelectionClasses();
    }
    if (scrollIntoView && m_HighlightedIndex >= 0)
    {
        ClearPendingScrollToActive();
        ScrollRowIntoView(m_HighlightedIndex);
    }
}

void Dropdown::OnRowPointerMove(int index, const Mathematics::Vector2& pointer)
{
    // UIManager sends a pointer move to the hovered row on every frame, and a scroll moves rows under a still pointer.
    if (m_LastRowPointer && *m_LastRowPointer == pointer)
        return;
    m_LastRowPointer = pointer;
    SetHighlightedIndex(index, /*scrollIntoView=*/false);
}

void Dropdown::ClearPendingScrollToActive()
{
    m_PendingScrollToActive = false;
    m_PendingScrollSettledPasses = 0;
}

void Dropdown::ScrollRowIntoView(int index)
{
    if (!m_ItemsScroll || index < 0 || static_cast<size_t>(index) >= m_ItemRows.size())
        return;
    const UIElement* content = m_ItemsScroll->GetViewport();
    const float viewportHeight = m_ItemsScroll->GetViewportHeight();
    if (!content || viewportHeight <= 0.0f)
        return;

    // First and last rows snap to the true scroll bounds so container padding stays intact and the thumb meets the track ends.
    if (index == 0)
    {
        m_ItemsScroll->SetScrollY(0.0f);
        return;
    }
    if (index == static_cast<int>(m_ItemRows.size()) - 1)
    {
        m_ItemsScroll->SetScrollY(m_ItemsScroll->GetContentHeight());
        return;
    }

    const Label* row = m_ItemRows[static_cast<size_t>(index)];
    const float rowHeight = row->GetLayoutHeight();
    if (rowHeight <= 0.0f)
        return;

    const auto& rowLayout = row->GetResolvedStyle().Layout;
    const float rowOffset = row->GetLayoutY() - content->GetLayoutY();
    const float rowTop = std::max(0.0f, rowOffset - rowLayout.Margin.Top);
    const float rowBottom = rowOffset + rowHeight + rowLayout.Margin.Bottom;
    const float scrollY = m_ItemsScroll->GetScrollY();
    if (rowTop < scrollY)
        m_ItemsScroll->SetScrollY(rowTop);
    else if (rowBottom > scrollY + viewportHeight)
        m_ItemsScroll->SetScrollY(rowBottom - viewportHeight);
}

// The rows that the open list shows whole at its current scroll (layout pixels of the scroll content).
int Dropdown::RowsInView() const
{
    const UIElement* content = m_ItemsScroll ? m_ItemsScroll->GetViewport() : nullptr;
    if (!content)
        return 0;
    const float viewTop = m_ItemsScroll->GetScrollY() - kRowInViewTolerance;
    const float viewBottom = m_ItemsScroll->GetScrollY() + m_ItemsScroll->GetViewportHeight() + kRowInViewTolerance;
    const float contentTop = content->GetLayoutY();
    return static_cast<int>(std::count_if(m_ItemRows.begin(), m_ItemRows.end(), [=](const Label* row) {
        const float rowTop = row->GetLayoutY() - contentTop;
        return row->GetLayoutHeight() > 0.0f && rowTop >= viewTop && rowTop + row->GetLayoutHeight() <= viewBottom;
    }));
}

bool Dropdown::HandleOpenMenuKey(int key)
{
    if (key == Input::kKeyCode_Escape)
    {
        CloseMenuUi();
        return true;
    }

    const int count = static_cast<int>(m_Options.size());
    if (key == Input::kKeyCode_Enter || key == Input::kKeyCode_NumPadEnter || key == Input::kKeyCode_Space)
    {
        if (m_HighlightedIndex >= 0 && m_HighlightedIndex < count)
            ChooseRow(m_HighlightedIndex);
        CloseMenuUi();
        return true;
    }

    if (count == 0)
        return false;

    int nextIndex = -1;
    if (key == Input::kKeyCode_Down)
    {
        nextIndex = m_HighlightedIndex < 0 ? 0 : std::min(m_HighlightedIndex + 1, count - 1);
    }
    else if (key == Input::kKeyCode_Up)
    {
        nextIndex = m_HighlightedIndex < 0 ? count - 1 : std::max(m_HighlightedIndex - 1, 0);
    }
    else if (key == Input::kKeyCode_Home)
    {
        nextIndex = 0;
    }
    else if (key == Input::kKeyCode_End)
    {
        nextIndex = count - 1;
    }
    else if (key == Input::kKeyCode_PageDown || key == Input::kKeyCode_PageUp)
    {
        const int direction = (key == Input::kKeyCode_PageDown) ? 1 : -1;
        // A page keeps one row of the view it leaves.
        int pageRows = kFallbackPageStepRows;
        if (m_ItemsScroll && m_ItemsScroll->GetViewportHeight() > 0.0f)
            pageRows = std::max(1, RowsInView() - 1);
        const int anchor = m_HighlightedIndex >= 0 ? m_HighlightedIndex : (direction > 0 ? 0 : count - 1);
        nextIndex = std::clamp(anchor + direction * pageRows, 0, count - 1);
    }
    else
    {
        return false;
    }

    SetHighlightedIndex(nextIndex, /*scrollIntoView=*/true);
    return true;
}

void Dropdown::SetNativeMenuInvoker(NativeMenuInvoker invoker)
{
    m_NativeMenuInvoker = std::move(invoker);
}

void Dropdown::SetAutoWidthPopup(bool enabled)
{
    if (m_AutoWidthPopup == enabled)
        return;
    m_AutoWidthPopup = enabled;
    EnsureItemsContainer();
    UpdatePopupWidthClass();
}

// The header sizes the popup, except when the popup needs more: a caller
// that asked for auto width, or the icon or picture column the control adds,
// which would otherwise be taken out of the labels and wrap them.
bool Dropdown::PopupFitsEntries() const
{
    return m_AutoWidthPopup || m_OptionArt != OptionArt::None;
}

void Dropdown::UpdatePopupWidthClass()
{
    if (PopupFitsEntries())
        m_ItemsContainer->AddClass("fit-content");
    else
        m_ItemsContainer->RemoveClass("fit-content");
    for (Label* row : m_ItemRows)
        UpdateTextRowClass(*row);
}

// A text row of a popup sized to its entries stays on one line (theme/widgets.css). An icon or
// picture row keeps its text in a child Label, which has a one-line rule of its own.
void Dropdown::UpdateTextRowClass(UIElement& row) const
{
    if (PopupFitsEntries() && m_OptionArt == OptionArt::None)
        row.AddClass("dropdown-item-fit-content");
    else
        row.RemoveClass("dropdown-item-fit-content");
}

// An open popup re-places itself after every layout pass: its own width and height are not
// known until laid out, and once placement settles it scrolls the active row into view.
void Dropdown::OnPostLayout()
{
    if (!IsMenuOpen())
        return;
    const bool boundChanged = UpdatePopupPlacement();
    if (!m_PendingScrollToActive || !m_ItemsScroll || m_ItemsScroll->GetViewportHeight() <= 0.0f)
        return;

    const auto* verticalBar = dynamic_cast<const Scrollbar*>(m_ItemsScroll->GetVerticalScrollbar());
    const bool scrollbarSettled =
        !verticalBar || verticalBar->IsHidden() ||
        verticalBar->GetResolvedStyle().Layout.DisplayMode != DisplayMode::None;
    if (!boundChanged || m_ItemsScroll->GetContentHeight() > m_ItemsScroll->GetViewportHeight())
    {
        const int targetIndex = m_HighlightedIndex >= 0 ? m_HighlightedIndex : m_SelectedIndex;
        if (targetIndex >= 0)
            ScrollRowIntoView(targetIndex);
        else
            m_ItemsScroll->SetScrollY(0.0f);
    }
    if (boundChanged)
    {
        m_PendingScrollSettledPasses = 0;
    }
    else if (scrollbarSettled || ++m_PendingScrollSettledPasses >= kMaxPendingScrollWaitPasses)
    {
        ClearPendingScrollToActive();
    }
}

// Places the popup against its header and caps the list to the available room (layout pixels).
// Each change is applied only when it differs; returns true when the height bound changed.
bool Dropdown::UpdatePopupPlacement()
{
    if (!m_ItemsContainer || !m_ItemsScroll)
    {
        RemoveClass("open-upward");
        return false;
    }
    const float rowHeight = m_OptionArt == OptionArt::Picture ? kEstimatedPictureRowHeight : kEstimatedRowHeight;
    const float estimatedHeight = kEstimatedPopupPadding + static_cast<float>(m_Options.size()) * rowHeight;
    return UI::Layout::PlaceDropdownPopup(
        *this, *m_ItemsContainer, *m_ItemsScroll,
        {.TotalHeight = estimatedHeight, .FixedSiblingsHeight = 0.0f, .EstimatedRowHeight = rowHeight});
}

void Dropdown::EnsureHeader()
{
    if (m_HeaderLabel)
        return;

    // Header container (the clickable row)
    auto container = std::make_unique<UIElement>();
    m_HeaderContainer = container.get();
    m_HeaderContainer->AddClass("dropdown-header");
    /* Same shared class TextFieldBase puts on its inner editor: a dropdown
       header is a field editor for styling purposes, so one selector can reach
       every field's editable surface instead of enumerating control types. */
    m_HeaderContainer->AddClass("field-editor");
    // Delegate focus for mouse/tap interactions on the header to the
    // Dropdown itself so keyboard focus and UI.FocusIn/Out are expressed in
    // terms of the control, not its internal label.
    m_HeaderContainer->SetFocusProxy(this);

    m_HeaderContainer->RegisterEventHandler(kEventMouseDown, [this](UIEvent& e) {
        // Treat primary mouse button as the activator for opening the menu.
        if (e.Button != 0 && e.Button != 1)
            return;
        if (!IsEnabled())
            return;

        if (UIManager* manager = GetOwnerManager())
            manager->FocusElement(this);
        if (m_Mode == Mode::Native)
            OpenMenuNative();
        else
            OpenMenuUi();

        e.Stop();
    });

    // Text label (fills available space) — proxy focus to the Dropdown so
    // clicking the label (or chevron) registers focus on the outer control
    // and FocusOut fires correctly when the user clicks elsewhere.
    auto lbl = std::make_unique<Label>();
    m_HeaderLabel = lbl.get();
    m_HeaderLabel->AddClass("dropdown-header-label");
    m_HeaderLabel->SetFocusProxy(this);
    m_HeaderContainer->AddChild(std::move(lbl));

    // Chevron indicator (right-aligned)
    auto chevron = std::make_unique<UIElement>();
    m_Chevron = chevron.get();
    m_Chevron->AddClass("dropdown-chevron");
    m_Chevron->SetFocusProxy(this);
    m_HeaderContainer->AddChild(std::move(chevron));

    AddChild(std::move(container));
}

const std::string& Dropdown::ArtClass(const Option& option) const
{
    switch (m_OptionArt)
    {
    case OptionArt::Icon:
        return option.iconClass;
    case OptionArt::Picture:
        return option.pictureClass;
    case OptionArt::None:
        break;
    }
    return kNoArtClass;
}

void Dropdown::EnsureHeaderArt()
{
    if (m_HeaderArt || !m_HeaderContainer)
        return;

    auto art = std::make_unique<UIElement>();
    m_HeaderArt = art.get();
    m_HeaderArt->AddClass(m_OptionArt == OptionArt::Picture ? "dropdown-header-picture" : "dropdown-header-icon");
    m_HeaderArt->SetFocusProxy(this);
    // Leading slot: the header reads art, label, chevron.
    m_HeaderContainer->InsertChild(0, std::move(art));
}

void Dropdown::RemoveHeaderArt()
{
    if (!m_HeaderArt)
        return;
    m_HeaderContainer->RemoveChild(m_HeaderArt);
    m_HeaderArt = nullptr;
    m_HeaderArtClass.clear();
}

void Dropdown::BuildIconRow(Label& row, const Option& option)
{
    // Every row of an annotated control gets the column, so a row whose
    // option declares no icon still lines its text up with the rest.
    auto icon = std::make_unique<UIElement>();
    icon->AddClass("dropdown-item-icon");
    if (!option.iconClass.empty())
        icon->AddClass(option.iconClass);
    icon->SetFocusProxy(this);
    row.AddChild(std::move(icon));
    // A Label with children is no longer a Yoga text-measure leaf. Keep
    // the option text in its own flow child so both row height and
    // fit-content popup width still include the glyph metrics.
    auto text = std::make_unique<Label>();
    text->AddClass("dropdown-item-label");
    text->SetText(option.label);
    text->SetFocusProxy(this);
    row.AddChild(std::move(text));
}

void Dropdown::BuildPictureRow(Label& row, const Option& option)
{
    // The popup rebuilds its rows each time it opens, and an open dropdown has an
    // owner, so a row built before then stays empty until it is shown.
    UIManager* ui = GetOwnerManager();
    if (!ui)
    {
        m_ItemsStale = true;
        return;
    }
    if (!ui->InstantiateLayoutChildrenFromAssetPath(&row, kPictureRowLayoutPath))
    {
        Logger::Log::Error("Dropdown: {} did not instantiate, so the picture rows are empty. Check that it is "
                           "staged under the editor asset mount.",
                           kPictureRowLayoutPath);
        return;
    }
    UIElement* picture = ChildWithClass(row, "dropdown-item-picture-image");
    UIElement* column = ChildWithClass(row, "dropdown-item-text");
    auto* name = column ? dynamic_cast<Label*>(ChildWithClass(*column, "dropdown-item-label")) : nullptr;
    auto* description = column ? dynamic_cast<Label*>(ChildWithClass(*column, "dropdown-item-description")) : nullptr;
    if (!picture || !name || !description)
    {
        Logger::Log::Error("Dropdown: {} is missing a part of the picture row.", kPictureRowLayoutPath);
        return;
    }
    if (!option.pictureClass.empty())
        picture->AddClass(option.pictureClass);
    name->SetText(option.label);
    // Focus stays on the control, and the row stays the one press and hover surface.
    for (UIElement* part : {picture, column, static_cast<UIElement*>(name), static_cast<UIElement*>(description)})
        part->SetFocusProxy(this);
    if (option.description.empty())
        column->RemoveChild(description);
    else
        description->SetText(option.description);
}

void Dropdown::BuildDescriptionRow(Label& row, const Option& option)
{
    // With no owner yet the row shows its label alone; the popup rebuilds its rows when it opens.
    UIManager* ui = GetOwnerManager();
    if (!ui)
    {
        m_ItemsStale = true;
        row.SetText(option.label);
        return;
    }
    if (!ui->InstantiateLayoutChildrenFromAssetPath(&row, kDescriptionRowLayoutPath))
    {
        Logger::Log::Error("Dropdown: {} did not instantiate, so the row shows no description. Check that it is "
                           "staged under the editor asset mount.",
                           kDescriptionRowLayoutPath);
        row.SetText(option.label);
        return;
    }
    UIElement* column = ChildWithClass(row, "dropdown-item-text");
    auto* name = column ? dynamic_cast<Label*>(ChildWithClass(*column, "dropdown-item-label")) : nullptr;
    auto* description = column ? dynamic_cast<Label*>(ChildWithClass(*column, "dropdown-item-description")) : nullptr;
    if (!name || !description)
    {
        Logger::Log::Error("Dropdown: {} is missing a part of the row.", kDescriptionRowLayoutPath);
        return;
    }
    name->SetText(option.label);
    description->SetText(option.description);
    for (UIElement* part : {column, static_cast<UIElement*>(name), static_cast<UIElement*>(description)})
        part->SetFocusProxy(this);
}

void Dropdown::EnsureItemsContainer()
{
    if (m_ItemsContainer)
    {
        // Give the popup container a stable, discoverable id for automation/debugging.
        // This is intentionally derived from the dropdown id so UI replay scenarios can
        // target/probe the popup without needing extra theme/layout authoring.
        if (!GetId().empty())
            m_ItemsContainer->SetId(GetId() + ":items");
        return;
    }

    auto container = std::make_unique<UIElement>();
    m_ItemsContainer = container.get();
    m_ItemsContainer->AddClass("dropdown-items");
    if (!GetId().empty())
        m_ItemsContainer->SetId(GetId() + ":items");
    // Keep focus ownership on the Dropdown when interacting with the popup
    // list so that losing focus (clicking elsewhere) can reliably close it.
    m_ItemsContainer->SetFocusProxy(this);
    m_ItemsContainer->SetOverlayLayer(OverlayLayer::Dropdown);
    m_ItemsContainer->RegisterEventHandler(kEventMouseDown, [this](UIEvent& e) {
        // The popup is an input shield: clicks on its background must never
        // fall through to controls visually underneath it.
        e.Capture(this);
        e.Stop();
    });

    auto scroll = std::make_unique<ScrollView>();
    m_ItemsScroll = scroll.get();
    m_ItemsScroll->AddClass(kItemsScrollClass);
    m_ItemsScroll->SetFocusProxy(this);
    m_ItemsScroll->RegisterEventHandler(kEventScroll, [this](UIEvent&) { ClearPendingScrollToActive(); });
    if (UIElement* verticalBar = m_ItemsScroll->GetVerticalScrollbar())
        verticalBar->RegisterEventHandler(kEventMouseDown, [this](UIEvent&) { ClearPendingScrollToActive(); });
    m_ItemsContainer->AddChild(std::move(scroll));

    AddChild(std::move(container));
}

void Dropdown::RebuildUiItems()
{
    // If this is called from within an event dispatch (e.g. the header's
    // mouse-down handler), UIElement::RemoveChild will defer actual child
    // removal via PostAction(). A synchronous while-loop that expects
    // GetChildren() to shrink would then spin forever. Mirror the TreeView
    // pattern and defer the entire rebuild to a safe point after dispatch.
    if (UIElement::IsInEventDispatch())
    {
        this->PostSafeAction([this]() { this->RebuildUiItems(); });
        return;
    }

    if (!m_ItemsContainer || !m_ItemsScroll || !m_ItemsScroll->GetViewport())
        return;

    m_ItemsStale = false;
    m_ItemRows.clear();
    m_ItemsScroll->GetViewport()->RemoveAllChildren();

    for (size_t optionIndex = 0; optionIndex < m_Options.size(); ++optionIndex)
    {
        auto lbl = std::make_unique<Label>();
        Label* raw = lbl.get();
        raw->AddClass("dropdown-item");
        raw->AddClass(kOptionRowClass);
        if (m_Options[optionIndex].action)
            raw->AddClass("dropdown-item-action");
        // The row draws the rule above it (controls/Dropdown.css), so every child of the list is a row.
        if (m_Options[optionIndex].separatorBefore)
            raw->AddClass("dropdown-item-separated");
        UpdateTextRowClass(*raw);
        raw->SetFocusProxy(this);
        const int index = static_cast<int>(optionIndex);
        const bool isSelected = (m_SelectedIndex == index);
        // SyncItemSelectionClasses puts the lit class on the row and on its description after the rows are built.
        const bool isHighlighted = m_HighlightedIndex == index;
        if (isSelected)
            raw->AddClass("selected");
        switch (m_OptionArt)
        {
        case OptionArt::Icon:
            BuildIconRow(*raw, m_Options[optionIndex]);
            break;
        case OptionArt::Picture:
            BuildPictureRow(*raw, m_Options[optionIndex]);
            break;
        case OptionArt::None:
            if (m_Options[optionIndex].description.empty())
                raw->SetText(m_Options[optionIndex].label);
            else
                BuildDescriptionRow(*raw, m_Options[optionIndex]);
            break;
        }
        ApplyOptionColorToItemLabel(ItemTextLabel(raw), m_Options[optionIndex], isSelected, isHighlighted);

        raw->RegisterEventHandler(kEventMouseMove, [this, index](UIEvent& e) {
            if (IsMenuOpen())
                OnRowPointerMove(index, Mathematics::Vector2(e.X, e.Y));
        });

        raw->RegisterEventHandler(kEventMouseDown, [this, index](UIEvent& e) {
            if (e.Button != 0 && e.Button != 1)
                return;
            e.Capture(this);
            ChooseRow(index);
            CloseMenuUi();
            e.Stop();
        });

        m_ItemRows.push_back(raw);
        m_ItemsScroll->AddContent(std::move(lbl));
    }

    if (IsMenuOpen())
    {
        SyncItemSelectionClasses();
        m_PendingScrollToActive = true;
        m_PendingScrollSettledPasses = 0;
    }
}

void Dropdown::UpdateHeaderLabel()
{
    EnsureHeader();
    if (!m_HeaderLabel)
        return;

    UpdateHeaderArt();

    if (m_SelectedIndex >= 0 && m_SelectedIndex < static_cast<int>(m_Options.size()))
    {
        const Option& opt = m_Options[static_cast<size_t>(m_SelectedIndex)];
        m_HeaderLabel->SetText(m_HeaderText.empty() ? opt.label : m_HeaderText);
        if (!opt.color.empty())
        {
            uint32_t argb = 0;
            if (TryParseHexColor(opt.color.c_str(), argb))
                m_HeaderLabel->Style().Set(Style::Color, argb);
            else
                m_HeaderLabel->Style().Reset(Style::Color);
        }
        else
            m_HeaderLabel->Style().Reset(Style::Color);
    }
    else
    {
        m_HeaderLabel->SetText(m_HeaderText.empty() ? m_NoSelectionText : m_HeaderText);
        m_HeaderLabel->Style().Reset(Style::Color);
    }
}

void Dropdown::UpdateHeaderArt()
{
    const Option* selected = SelectedOption();
    if (m_OptionArt == OptionArt::None || !selected)
    {
        RemoveHeaderArt();
        return;
    }
    EnsureHeaderArt();

    const std::string& artClass = ArtClass(*selected);
    if (artClass == m_HeaderArtClass)
        return;

    if (!m_HeaderArtClass.empty())
        m_HeaderArt->RemoveClass(m_HeaderArtClass);
    m_HeaderArtClass = artClass;
    if (!m_HeaderArtClass.empty())
        m_HeaderArt->AddClass(m_HeaderArtClass);
}

void Dropdown::OpenMenuUi()
{
    EnsureItemsContainer();
    if (m_ItemsStale)
        RebuildUiItems();

    // Toggle an "open" class on both the dropdown root and the items
    // container so selectors can target either element.
    const bool isOpen = m_ItemsContainer && m_ItemsContainer->HasClass("open");
    if (isOpen)
    {
        CloseMenuUi();
        return;
    }

    // The list opens with its selected row lit. A pointer that rests where a row opens lights no row until it moves.
    const int count = static_cast<int>(m_Options.size());
    m_HighlightedIndex = (m_SelectedIndex >= 0 && m_SelectedIndex < count) ? m_SelectedIndex : -1;
    const UIManager* manager = GetOwnerManager();
    m_LastRowPointer.reset();
    if (manager && manager->IsMousePositionKnown())
        m_LastRowPointer = manager->GetMousePosition();
    m_PendingScrollToActive = true;
    m_PendingScrollSettledPasses = 0;
    SyncItemSelectionClasses();
    UpdatePopupPlacement();
    AddClass("open");
    if (m_ItemsContainer)
        m_ItemsContainer->AddClass("open");
    if (m_HeaderLabel)
        m_HeaderLabel->Style().Reset(Style::Color);
}

void Dropdown::CloseMenuUi()
{
    RemoveClass("open");
    if (m_ItemsContainer)
        m_ItemsContainer->RemoveClass("open");
    m_HighlightedIndex = -1;
    ClearPendingScrollToActive();
    if (m_ItemsScroll)
        m_ItemsScroll->SetScrollY(0.0f);
    SyncItemSelectionClasses();
    UpdateHeaderLabel();
}

bool Dropdown::IsMenuOpen() const
{
    return HasClass("open") || (m_ItemsContainer && m_ItemsContainer->HasClass("open"));
}

void Dropdown::OpenMenuNative()
{
    if (!m_NativeMenuInvoker)
    {
        // Fallback to UI-mode behavior if no native invoker is installed.
        OpenMenuUi();
        return;
    }

    std::vector<std::string> labels;
    labels.reserve(m_Options.size());
    for (const auto& opt : m_Options)
        labels.push_back(opt.label);

    int current = m_SelectedIndex;
    Dropdown* self = this;
    auto       onSelected = [self](int index) {
        if (!self)
            return;
        self->ChooseRow(index);
    };

    m_NativeMenuInvoker(*this, labels, current, std::move(onSelected));
}

void Dropdown::OnEvent(UIEvent& e)
{
    if (e.Id == kEventFocusOut)
    {
        // Auto-close the UI dropdown when focus is lost.
        CloseMenuUi();
    }

    // A disabled control never activates, so keyboard events cannot open or navigate its list.
    if (e.Id == kEventKeyDown && IsEnabled())
    {
        if (IsMenuOpen())
        {
            if (HandleOpenMenuKey(e.Key))
            {
                e.Stop();
                return;
            }
        }
        else if (e.Key == Input::kKeyCode_Space || e.Key == Input::kKeyCode_Enter ||
                 e.Key == Input::kKeyCode_NumPadEnter)
        {
            if (m_Mode == Mode::Native)
                OpenMenuNative();
            else
                OpenMenuUi();
            e.Stop();
            return;
        }
    }

    // Defer all other events to the base Field bridge so focus/text behavior
    // remains consistent with other field-like controls.
    Field<std::string>::OnEvent(e);
}

} // namespace GameEngine
