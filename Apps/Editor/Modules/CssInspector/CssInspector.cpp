#include "CssInspector/CssInspector.h"

#include "Mathematics/Vector2.h"
#include "UI/UIManager.h"
#include "UI/UIElement.h"
#include "UI/Controls/Label.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleDeclaration.h"
#include "UI/UIStyle.h"
#include "UI/StyleProperties.h"
#include "Types/ColorUtils.h"
#include "Types/FormatNumber.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{

namespace
{
    struct Segment { std::string text; uint32_t color; }; // color 0 = use default (100% white)
    const uint32_t kLabelColor = 0xB3FFFFFFu; // 70% opacity white for labels


    // The length with its CSS unit, to two decimals: 233.33vh, 0.5vmin.
    static std::string FormatLength(const StyleLength& length) {
        const std::string number = FormatFixed(length.Value, 2);
        switch (length.Unit)
        {
            case StyleLength::UnitType::Auto:    return "auto";
            case StyleLength::UnitType::Px:      return number + "px";
            case StyleLength::UnitType::Percent: return number + "%";
            case StyleLength::UnitType::Vw:      return number + "vw";
            case StyleLength::UnitType::Vh:      return number + "vh";
            case StyleLength::UnitType::Vmin:    return number + "vmin";
            case StyleLength::UnitType::Vmax:    return number + "vmax";
        }
        return number;
    }

    // Parse color code from tooltip text; returns 0xAARRGGBB for swatch background, or nullopt if not a color.
    static std::optional<uint32_t> parseColorFromText(std::string_view s)
    {
        // Six digits read as an opaque color, eight as alpha first; the callers below check the length first.
        auto readHex = [](std::string_view text, size_t start, size_t digits) -> std::optional<uint32_t> {
            const ColorUtils::HexColorForm form = digits == 6 ? ColorUtils::HexColorForm::Rgb : ColorUtils::HexColorForm::Argb;
            return ColorUtils::ParseHexColor(text.substr(start, digits), form);
        };
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
        if (s.size() >= 1 && s[0] == '#')
        {
            if (s.size() >= 9) { auto v = readHex(s, 1, 8); if (v) return *v; }
            if (s.size() >= 7) { auto v = readHex(s, 1, 6); if (v) return *v; }
            return std::nullopt;
        }
        if (s.size() >= 6)
        {
            auto v = readHex(s, 0, 6);
            if (v) return *v;
        }
        return std::nullopt;
    }

    static void appendSegment(std::vector<Segment>& segs, const std::string& text, uint32_t color = 0)
    {
        if (!text.empty()) segs.push_back(Segment{text, color});
    }

    static const char* StylePropertyIdName(StylePropertyId id)
    {
        switch (id)
        {
        case StylePropertyId::Display: return "display";
        case StylePropertyId::FlexDir: return "flex-direction";
        case StylePropertyId::Position: return "position";
        case StylePropertyId::PositionLeft: return "left";
        case StylePropertyId::PositionTop: return "top";
        case StylePropertyId::PositionRight: return "right";
        case StylePropertyId::PositionBottom: return "bottom";
        case StylePropertyId::ZIndex: return "z-index";
        case StylePropertyId::Width: return "width";
        case StylePropertyId::Height: return "height";
        case StylePropertyId::MinWidth: return "min-width";
        case StylePropertyId::MinHeight: return "min-height";
        case StylePropertyId::MaxWidth: return "max-width";
        case StylePropertyId::MaxHeight: return "max-height";
        case StylePropertyId::FlexGrow: return "flex-grow";
        case StylePropertyId::FlexShrink: return "flex-shrink";
        case StylePropertyId::Gap: return "gap";
        case StylePropertyId::Opacity: return "opacity";
        case StylePropertyId::Transform: return "transform";
        case StylePropertyId::TransformOrigin: return "transform-origin";
        case StylePropertyId::Visibility: return "visibility";
        case StylePropertyId::Color: return "color";
        case StylePropertyId::BackgroundColor: return "background-color";
        case StylePropertyId::FontSize: return "font-size";
        case StylePropertyId::FontWeight: return "font-weight";
        case StylePropertyId::FontFamily: return "font-family";
        case StylePropertyId::Overflow: return "overflow";
        case StylePropertyId::TextOverflow: return "text-overflow";
        case StylePropertyId::PaddingTop: return "padding-top";
        case StylePropertyId::PaddingRight: return "padding-right";
        case StylePropertyId::PaddingBottom: return "padding-bottom";
        case StylePropertyId::PaddingLeft: return "padding-left";
        case StylePropertyId::MarginTop: return "margin-top";
        case StylePropertyId::MarginRight: return "margin-right";
        case StylePropertyId::MarginBottom: return "margin-bottom";
        case StylePropertyId::MarginLeft: return "margin-left";
        default: return nullptr;
        }
    }

    static void appendStyleDeclarationLinesToSegments(std::vector<Segment>& segs, const StyleDeclaration& ovr)
    {
        ovr.ForEachProp([&](StylePropertyId id, const StyleDeclarationEntry& entry)
        {
            const char* name = StylePropertyIdName(id);
            if (!name) return;
            std::string label = std::string("  ") + name + ": ";
            std::string value;
            if (entry.Keyword != StyleKeyword::None)
            {
                value = (entry.Keyword == StyleKeyword::Inherit) ? "inherit" :
                        (entry.Keyword == StyleKeyword::Initial) ? "initial" : "unset";
            }
            else if (auto* f = std::get_if<float>(&entry.Value))
                value = std::to_string(*f);
            else if (auto* i = std::get_if<int>(&entry.Value))
                value = std::to_string(*i);
            else if (auto* u = std::get_if<uint32_t>(&entry.Value))
                value = ColorUtils::FormatHexColor(*u, ColorUtils::HexColorForm::Argb);
            else if (auto* b = std::get_if<bool>(&entry.Value))
                value = *b ? "true" : "false";
            else if (auto* len = std::get_if<StyleLength>(&entry.Value))
                value = FormatLength(*len);
            else
                value = "(...)";

            appendSegment(segs, label, kLabelColor);
            appendSegment(segs, value + ";\n", 0);
        });
    }

    static void formatCssSummarySegments(const UIManager* ui, const UIElement* el, std::vector<Segment>& segs)
    {
        if (!ui || !el) return;
        appendSegment(segs, ui->GetElementSelector(el), 0);
        const ResolvedStyle* rs = ui->TryGetResolvedStyleFor(el);
        if (rs)
        {
            const auto& lo = rs->Layout;
            const auto& vs = rs->Visual;
            auto px = [](float v) { return std::to_string(static_cast<int>(v)); };
            auto prop = [&segs](const char* label, const std::string& value) {
                appendSegment(segs, std::string(label), kLabelColor);
                appendSegment(segs, value + ";\n", 0);
            };
            appendSegment(segs, " {\n", kLabelColor);
            prop("  display: ", std::string(lo.DisplayMode == DisplayMode::Flex ? "flex" : lo.DisplayMode == DisplayMode::Block ? "block" : lo.DisplayMode == DisplayMode::Inline ? "inline" : "none"));
            prop("  position: ", std::string(lo.PositionType == PositionType::Absolute ? "absolute" : "relative"));
            if (!lo.Width.IsAuto()) prop("  width: ", FormatLength(lo.Width));
            if (!lo.Height.IsAuto()) prop("  height: ", FormatLength(lo.Height));
            if (lo.Padding.Top != 0.f || lo.Padding.Left != 0.f) prop("  padding: ", px(lo.Padding.Top) + " " + px(lo.Padding.Right) + " " + px(lo.Padding.Bottom) + " " + px(lo.Padding.Left));
            if (lo.Margin.Top != 0.f || lo.Margin.Left != 0.f) prop("  margin: ", px(lo.Margin.Top) + " " + px(lo.Margin.Right) + " " + px(lo.Margin.Bottom) + " " + px(lo.Margin.Left));
            // The color label holds the '#', so its value segment starts at the first digit.
            if (vs.HasColor) { appendSegment(segs, "  color: #", kLabelColor); appendSegment(segs, ColorUtils::FormatHexColor(vs.Color, ColorUtils::HexColorForm::Rgb).substr(1) + ";\n", 0); }
            if ((vs.BackgroundColor & 0xFF000000u) != 0) { appendSegment(segs, "  background: ", kLabelColor); appendSegment(segs, ColorUtils::FormatHexColor(vs.BackgroundColor, ColorUtils::HexColorForm::Argb) + ";\n", 0); }
            if (vs.HasFontSize) prop("  font-size: ", px(vs.FontSize) + "px");
            if (vs.HasFontFamily && vs.FontFamily && !vs.FontFamily->empty())
            {
                std::string fam;
                for (size_t i = 0; i < vs.FontFamily->size(); ++i)
                {
                    if (i) fam += ", ";
                    const std::string& s = (*vs.FontFamily)[i];
                    if (s.find(' ') != std::string::npos || s.find(',') != std::string::npos)
                        fam += "\"" + s + "\"";
                    else
                        fam += s;
                }
                prop("  font-family: ", fam);
            }
            if (vs.HasFontWeight && vs.FontWeight != 400) prop("  font-weight: ", std::to_string(vs.FontWeight));
            if (vs.HasFontStyle && vs.FontStyle != FontStyle::Normal)
                prop("  font-style: ", std::string(vs.FontStyle == FontStyle::Italic ? "italic" : vs.FontStyle == FontStyle::Oblique ? "oblique" : "normal"));
            if (lo.FlexGrow != 0.f) prop("  flex-grow: ", std::to_string(lo.FlexGrow));
            if (lo.Gap != 0.f) prop("  gap: ", px(lo.Gap) + (lo.GapIsPercent ? "%" : "px"));
            appendSegment(segs, "}", kLabelColor);
        }
        else
            appendSegment(segs, " { (no resolved style) }", kLabelColor);

        const auto& inlineOvr = el->InlineStyle();
        if (!inlineOvr.IsEmpty())
        {
            appendSegment(segs, "\n/* inline style */\n", kLabelColor);
            appendStyleDeclarationLinesToSegments(segs, inlineOvr);
        }
    }

    static std::string formatCssSummary(const UIManager* ui, const UIElement* el)
    {
        std::vector<Segment> segs;
        formatCssSummarySegments(ui, el, segs);
        std::string out;
        for (const auto& s : segs) out += s.text;
        return out;
    }

    // Full selector path from root down to el (for display and copy).
    static std::string buildPathString(const UIManager* ui, const UIElement* el)
    {
        if (!ui || !el) return std::string();
        std::vector<UIElement*> stack;
        for (UIElement* e = const_cast<UIElement*>(el); e; e = e->GetParent())
            stack.push_back(e);
        std::string path;
        for (int i = static_cast<int>(stack.size()) - 1; i >= 0; --i)
        {
            if (i < static_cast<int>(stack.size()) - 1) path += " > ";
            path += ui->GetElementSelector(stack[static_cast<size_t>(i)]);
        }
        return path;
    }
}

UIElement* CssInspector::GetDisplayedElement(UIManager* ui) const
{
    if (!ui) return nullptr;
    UIElement* hovered = ui->GetHoveredElement();
    if (!hovered) return nullptr;
    std::vector<UIElement*> layers;
    for (UIElement* e = hovered; e; e = e->GetParent())
        layers.push_back(e);
    int idx = m_DisplayLayerIndex;
    if (idx >= static_cast<int>(layers.size())) idx = layers.size() > 0 ? static_cast<int>(layers.size()) - 1 : 0;
    if (idx < 0) idx = 0;
    return layers[static_cast<size_t>(idx)];
}

std::string CssInspector::GetSummaryForElement(const UIManager* ui, const UIElement* el) const
{
    return formatCssSummary(ui, el);
}

std::string CssInspector::GetSummaryIncludingPathForElement(const UIManager* ui, const UIElement* el) const
{
    std::string path = buildPathString(ui, el);
    std::string summary = formatCssSummary(ui, el);
    if (path.empty()) return summary;
    return "path: " + path + "\n\n" + summary;
}

void CssInspector::OnScrollWheel(float deltaY)
{
    if (deltaY > 0.f)
        m_DisplayLayerIndex++;
    else if (deltaY < 0.f)
        m_DisplayLayerIndex--;
    if (m_DisplayLayerIndex < 0)
        m_DisplayLayerIndex = 0;
    // upper bound clamped in Update() when we have layer count
}

void CssInspector::SetEnabled(bool on)
{
    if (m_Enabled == on)
        return;
    m_Enabled = on;
    if (on)
        return;

    for (const UIManagerRef& reference : m_ActiveManagers)
    {
        UIManager* manager = reference.Get();
        UIElement* root = manager ? manager->GetRootElement() : nullptr;
        if (!root)
            continue;
        if (UIElement* overlay = root->FindById("css-inspector-overlay"_sid))
            overlay->Style().Set(Style::Display, DisplayMode::None);
        if (UIElement* highlight = root->FindById("css-inspector-highlight"_sid))
            highlight->Style().Set(Style::Display, DisplayMode::None);
    }
    m_ActiveManagers.clear();
}

void CssInspector::Update(UIManager* ui, int windowWidth, int windowHeight)
{
    if (!m_Enabled || !ui)
        return;
    UIElement* root = ui->GetRootElement();
    if (!root)
        return;

    const auto existing = std::find_if(m_ActiveManagers.begin(), m_ActiveManagers.end(),
                                      [ui](const UIManagerRef& reference) { return reference.Get() == ui; });
    if (existing == m_ActiveManagers.end())
    {
        std::erase_if(m_ActiveManagers, [](const UIManagerRef& reference) { return !reference.Get(); });
        m_ActiveManagers.emplace_back(ui);
    }

    UIElement* overlay = root->FindById("css-inspector-overlay"_sid);
    UIElement* highlight = root->FindById("css-inspector-highlight"_sid);

    UIElement* hovered = ui->GetHoveredElement();
    if (!hovered)
    {
        if (overlay)
            overlay->Style().Set(Style::Display, DisplayMode::None);
        if (highlight)
            highlight->Style().Set(Style::Display, DisplayMode::None);
        return;
    }

    // Build layer stack: hovered (topmost) then parent, grandparent, ... up to root
    std::vector<UIElement*> layers;
    for (UIElement* e = hovered; e; e = e->GetParent())
        layers.push_back(e);

    // Reset display layer when hovered element changes; clamp to valid range
    const uint64_t hoveredId = hovered->GetInstanceId();
    if (hoveredId != m_LastHoveredInstanceId)
    {
        m_LastHoveredInstanceId = hoveredId;
        m_DisplayLayerIndex = 0;
    }
    const int numLayers = static_cast<int>(layers.size());
    if (m_DisplayLayerIndex >= numLayers)
        m_DisplayLayerIndex = numLayers > 0 ? numLayers - 1 : 0;
    if (m_DisplayLayerIndex < 0)
        m_DisplayLayerIndex = 0;

    UIElement* displayedEl = layers[static_cast<size_t>(m_DisplayLayerIndex)];

    // Yellow border around displayed layer. Layout rects are already in root (absolute) space.
    // Layout is content box: expand by padding and border so the highlight matches the drawn edge.
    float hx = displayedEl->GetLayoutX();
    float hy = displayedEl->GetLayoutY();
    float hw = displayedEl->GetLayoutWidth();
    float hh = displayedEl->GetLayoutHeight();
    const ResolvedStyle* hoverStyle = ui->TryGetResolvedStyleFor(displayedEl);
    if (hoverStyle)
    {
        const auto& pad = hoverStyle->Layout.Padding;
        const auto& bw = hoverStyle->Layout.BorderWidth;
        hx -= pad.Left + bw.Left;
        hy -= pad.Top + bw.Top;
        hw += pad.Left + pad.Right + bw.Left + bw.Right;
        hh += pad.Top + pad.Bottom + bw.Top + bw.Bottom;
        if (hw < 0.f) { hx += hw; hw = 0.f; }
        if (hh < 0.f) { hy += hh; hh = 0.f; }
    }
    if (!highlight)
    {
        auto hl = std::make_unique<UIElement>();
        hl->SetId("css-inspector-highlight");
        hl->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PositionLeft, StyleLength::Px(0.f))
            .Set(Style::PositionTop, StyleLength::Px(0.f))
            .Set(Style::Width, StyleLength::Px(1.f))
            .Set(Style::Height, StyleLength::Px(1.f))
            .Set(Style::ZIndex, 9998)
            .Set(Style::PointerEvents, false)
            .Set(Style::BackgroundColor, (uint32_t)0x00000000)
            .Set(Style::BorderTopWidth, 2.f)
            .Set(Style::BorderRightWidth, 2.f)
            .Set(Style::BorderBottomWidth, 2.f)
            .Set(Style::BorderLeftWidth, 2.f)
            .Set(Style::BorderTopColor, (uint32_t)0xFFFFFF00)
            .Set(Style::BorderRightColor, (uint32_t)0xFFFFFF00)
            .Set(Style::BorderBottomColor, (uint32_t)0xFFFFFF00)
            .Set(Style::BorderLeftColor, (uint32_t)0xFFFFFF00);
        highlight = hl.get();
        root->AddChild(std::move(hl));
    }
    highlight->Style()
        .Set(Style::Display, DisplayMode::Block)
        .Set(Style::PositionLeft, StyleLength::Px(hx))
        .Set(Style::PositionTop, StyleLength::Px(hy))
        .Set(Style::Width, StyleLength::Px(hw))
        .Set(Style::Height, StyleLength::Px(hh));

    // Tooltip follows mouse (like tooltips)
    const Mathematics::Vector2 mousePosition = ui->GetMousePosition();
    const float tooltipOffset = 14.f;
    const float tooltipWidth = 475.f;
    const float tooltipHeight = 500.f;
    float tooltipX = mousePosition.x + tooltipOffset;
    float tooltipY = mousePosition.y + tooltipOffset;
    if (tooltipX + tooltipWidth > static_cast<float>(windowWidth))
        tooltipX = static_cast<float>(windowWidth) - tooltipWidth - 8.f;
    if (tooltipY + tooltipHeight > static_cast<float>(windowHeight))
        tooltipY = static_cast<float>(windowHeight) - tooltipHeight - 8.f;
    if (tooltipX < 8.f) tooltipX = 8.f;
    if (tooltipY < 8.f) tooltipY = 8.f;

    if (!overlay)
    {
        auto container = std::make_unique<UIElement>();
        container->SetId("css-inspector-overlay");
        container->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PositionLeft, StyleLength::Px(0.f))
            .Set(Style::PositionTop, StyleLength::Px(0.f))
            .Set(Style::Width, StyleLength::Px(tooltipWidth))
            .Set(Style::Height, StyleLength::Px(tooltipHeight))
            .Set(Style::ZIndex, 9999)
            .Set(Style::PointerEvents, false)
            .Set(Style::BackgroundColor, (uint32_t)0xEE1a1a1a)
            .Set(Style::BorderRadius, CornerRadiiTLTRBRBL{6.f, 6.f, 6.f, 6.f})
            .Set(Style::PaddingTop, StyleLength::Px(16.f))
            .Set(Style::PaddingRight, StyleLength::Px(16.f))
            .Set(Style::PaddingBottom, StyleLength::Px(16.f))
            .Set(Style::PaddingLeft, StyleLength::Px(16.f));
        overlay = container.get();
        root->AddChild(std::move(container));
    }

    overlay->Style()
        .Set(Style::Display, DisplayMode::Block)
        .Set(Style::PositionLeft, StyleLength::Px(tooltipX))
        .Set(Style::PositionTop, StyleLength::Px(tooltipY))
        .Set(Style::Width, StyleLength::Px(tooltipWidth))
        .Set(Style::Height, StyleLength::Px(tooltipHeight));

    // Build tooltip: layer line, then CSS block, then full path at bottom (wrapped: one selector per line)
    // Labels (property names, "path:", etc.) 70% opacity; values 100%.
    const uint32_t kWhite = 0xFFFFFFFFu;
    std::vector<Segment> segs;
    appendSegment(segs, "layer ", kLabelColor);
    appendSegment(segs, std::to_string(m_DisplayLayerIndex + 1) + " of " + std::to_string(numLayers), 0);
    appendSegment(segs, " (scroll to change)\n", kLabelColor);
    formatCssSummarySegments(ui, displayedEl, segs);
    // Full path at bottom, wrapped (each selector on its own line)
    std::string pathStr = buildPathString(ui, displayedEl);
    if (!pathStr.empty())
    {
        appendSegment(segs, "\n\npath:\n", kLabelColor);
        const char* sep = " > ";
        size_t pos = 0;
        bool first = true;
        while (pos <= pathStr.size())
        {
            size_t next = pathStr.find(sep, pos);
            if (next == std::string::npos) next = pathStr.size();
            std::string part(pathStr.substr(pos, next - pos));
            if (!part.empty())
            {
                appendSegment(segs, first ? "  " : "  > ", kLabelColor);
                appendSegment(segs, part + "\n", 0);
                first = false;
            }
            if (next >= pathStr.size()) break;
            pos = next + strlen(sep);
        }
    }
    overlay->RemoveAllChildren();

    using RowContent = std::vector<std::pair<std::string, uint32_t>>;
    std::vector<RowContent> rows;
    RowContent currentRow;
    for (const Segment& s : segs)
    {
        size_t pos = 0;
        for (;;)
        {
            size_t next = s.text.find('\n', pos);
            if (next == std::string::npos)
            {
                if (pos < s.text.size())
                    currentRow.push_back({s.text.substr(pos), s.color});
                break;
            }
            if (pos < next)
                currentRow.push_back({s.text.substr(pos, next - pos), s.color});
            if (!currentRow.empty())
            {
                rows.push_back(std::move(currentRow));
                currentRow = RowContent();
            }
            pos = next + 1;
        }
    }
    if (!currentRow.empty())
        rows.push_back(std::move(currentRow));

    auto column = std::make_unique<UIElement>();
    column->Style()
        .Set(Style::Display, DisplayMode::Flex)
        .Set(Style::FlexDir, FlexDirection::Column);
    for (const RowContent& rowContent : rows)
    {
        auto rowEl = std::make_unique<UIElement>();
        rowEl->Style()
            .Set(Style::Display, DisplayMode::Flex)
            .Set(Style::FlexDir, FlexDirection::Row);
        for (const auto& [text, color] : rowContent)
        {
            if (text.empty()) continue;
            std::optional<uint32_t> swatchColor = parseColorFromText(text);
            if (swatchColor)
            {
                auto swatch = std::make_unique<UIElement>();
                swatch->Style()
                    .Set(Style::Width, StyleLength::Px(14.f))
                    .Set(Style::Height, StyleLength::Px(14.f))
                    .Set(Style::MarginRight, StyleLength::Px(4.f))
                    .Set(Style::BackgroundColor, (uint32_t)*swatchColor)
                    .Set(Style::BorderTopWidth, 1.f)
                    .Set(Style::BorderRightWidth, 1.f)
                    .Set(Style::BorderBottomWidth, 1.f)
                    .Set(Style::BorderLeftWidth, 1.f)
                    .Set(Style::BorderTopColor, (uint32_t)0xFF444444u)
                    .Set(Style::BorderRightColor, (uint32_t)0xFF444444u)
                    .Set(Style::BorderBottomColor, (uint32_t)0xFF444444u)
                    .Set(Style::BorderLeftColor, (uint32_t)0xFF444444u);
                rowEl->AddChild(std::move(swatch));
            }
            auto label = std::make_unique<Label>();
            label->SetText(text);
            label->Style()
                .Set(Style::FontSize, StyleLength::Px(14.f))
                .Set(Style::Color, (uint32_t)(color != 0 ? color : kWhite));
            rowEl->AddChild(std::move(label));
        }
        if (rowEl->GetChildren().size() > 0)
            column->AddChild(std::move(rowEl));
    }
    if (column->GetChildren().size() > 0)
        overlay->AddChild(std::move(column));
}

} // namespace GameEngine
