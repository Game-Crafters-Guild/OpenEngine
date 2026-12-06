#include "UI/Controls/NumberDisplayFit.h"

#include "Rendering/Text/FontAtlas.h"
#include "Rendering/Text/TextLayout.h"
#include "UI/Controls/TextField.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIManager.h"
#include "../UIManager/UIManager_Internal.h"

#include <algorithm>
#include <atomic>
#include <bit>

namespace GameEngine {

namespace {
// The text measures and the choices of every fit since the start of the process (the test-only friend reads them).
std::atomic<uint64> s_TextMeasureCount{0};
std::atomic<uint64> s_ChoiceCount{0};

// The least content scale the fit divides by, as the UI manager's own clamp of a scale.
constexpr float kMinContentScale = 0.01f;
// The color the fit shapes with; a measure reads only the glyph quads.
constexpr uint32 kInkColor = 0xFF000000u;

bool IsDigit(char c)
{
    return c >= '0' && c <= '9';
}
} // namespace

std::optional<NumberDisplayFit::Box> NumberDisplayFit::EditorFontBox(const TextInput& editor, UIManager& owner)
{
    // The font the renderer resolves for the editor's style, else the default font, as pointer routing does.
    const ResolvedStyle& style = editor.GetResolvedStyle();
    Rendering::Text::FontAtlas* font = owner.ResolveFontForStyle(style);
    if (!font)
        font = owner.GetDefaultFontAtlas();
    if (!font)
        return std::nullopt;

    // The renderer measures at the device font size.
    const float scale = std::max(kMinContentScale, owner.GetContentScale());
    Box box;
    box.Font = font;
    box.FontFamily = style.Visual.FontFamily ? static_cast<const void*>(style.Visual.FontFamily.get()) : nullptr;
    box.FontWeight = style.Visual.FontWeight;
    box.FontStyle = static_cast<uint8>(style.Visual.FontStyle);
    box.FontVariant = static_cast<uint8>(style.Visual.FontVariant);
    box.PixelSize = std::max(1.0f, style.Visual.FontSize * scale);
    box.LetterSpacingPx = style.Visual.LetterSpacing * scale;
    box.ContentScale = scale;
    return box;
}

std::optional<NumberDisplayFit::Box> NumberDisplayFit::EditorBox(const TextInput& editor, UIManager& owner)
{
    const float layoutWidth = editor.GetLayoutWidth();
    if (layoutWidth <= 0.0f)
        return std::nullopt;
    std::optional<Box> box = EditorFontBox(editor, owner);
    if (!box)
        return std::nullopt;

    // The renderer starts the text at the content box and masks it at the padding box snapped to whole device
    // pixels (RestingTextRoom, device px). The fit keeps the editor's RightClearance of that room free.
    const float scale = box->ContentScale;
    const ResolvedStyle& style = editor.GetResolvedStyle();
    const Box4& padding = editor.GetLayoutPadding();
    const float clearance = RightClearance(padding.Right);
    box->WidthPx = RestingTextRoom(editor.GetLayoutX() * scale, layoutWidth * scale, padding, style.Layout.BorderWidth,
                                   scale) -
                   clearance * scale;
    box->LeadPx = std::min(kLeftPaddingGivenPx, std::max(0.0f, padding.Left)) * scale;
    return box;
}

bool NumberDisplayFit::IsCurrent(const Box& box, double value, uint32 formatKey) const
{
    return m_HasChoice && m_Box == box && m_ValueBits == std::bit_cast<uint64>(value) && m_FormatKey == formatKey;
}

void NumberDisplayFit::Choose(const Box& box, double value, uint32 formatKey, std::span<const std::string> forms, Cut cut)
{
    s_ChoiceCount.fetch_add(1, std::memory_order_relaxed);
    m_Box = box;
    m_ValueBits = std::bit_cast<uint64>(value);
    m_FormatKey = formatKey;
    m_HasChoice = true;
    m_LeadPx = 0.0f;
    if (forms.empty())
    {
        m_Shown.clear();
        m_IsShortForm = false;
        return;
    }

    // A form that fits the room wins, the most precise first. Before a form becomes a cut, the box gives up to its
    // lead of left padding: the first form that fits with it, else a cut that uses it, starts left of the content
    // box by what it needs.
    std::size_t ledIndex = forms.size();
    float ledWidth = 0.0f;
    for (std::size_t index = 0; index < forms.size(); ++index)
    {
        const float width = MeasureWidth(box, forms[index]);
        if (width <= box.WidthPx)
        {
            m_Shown = forms[index];
            m_IsShortForm = index > 0;
            return;
        }
        if (ledIndex == forms.size() && width <= box.WidthPx + box.LeadPx)
        {
            ledIndex = index;
            ledWidth = width;
        }
    }
    if (ledIndex < forms.size())
    {
        m_Shown = forms[ledIndex];
        m_IsShortForm = ledIndex > 0;
        m_LeadPx = ledWidth - box.WidthPx;
        return;
    }
    float cutWidth = 0.0f;
    m_Shown = CutToFit(box, forms.back(), cut, cutWidth);
    m_IsShortForm = true;
    m_LeadPx = std::clamp(cutWidth - box.WidthPx, 0.0f, box.LeadPx);
}

float NumberDisplayFit::RightClearance(float paddingRight)
{
    return std::min(kRightClearancePx, std::max(0.0f, paddingRight));
}

float NumberDisplayFit::GetLeadPx() const
{
    return m_HasChoice ? m_LeadPx / m_Box.ContentScale : 0.0f;
}

float NumberDisplayFit::TextWidth(const Box& box, const std::string& text)
{
    return MeasureWidth(box, text) / box.ContentScale;
}

float NumberDisplayFit::MeasureWidth(const Box& box, const std::string& text)
{
    s_TextMeasureCount.fetch_add(1, std::memory_order_relaxed);
    // The right edge of the undilated glyph quads from the text's start: the renderer masks the glyphs at the room's
    // right edge, so a text paints whole when its ink ends inside the room, whatever its last advance and its letter
    // spacing leave after it.
    static thread_local Rendering::Text::FontAtlas::ShapeResult shaped;
    box.Font->ShapeText(text, box.PixelSize, shaped, kInkColor, box.LetterSpacingPx);
    float right = 0.0f;
    for (const Rendering::Text::FontAtlas::GlyphPlacement& glyph : shaped.glyphs)
        right = std::max(right, glyph.x + glyph.width);
    return right;
}

uint64 NumberDisplayFit::TextMeasureCount()
{
    return s_TextMeasureCount.load(std::memory_order_relaxed);
}

uint64 NumberDisplayFit::ChoiceCount()
{
    return s_ChoiceCount.load(std::memory_order_relaxed);
}

std::string NumberDisplayFit::CutToFit(const Box& box, const std::string& text, Cut cut, float& outWidthPx)
{
    const std::string ellipsis(Rendering::Text::TextLayout::EllipsisText(*box.Font));
    outWidthPx = MeasureWidth(box, ellipsis);
    if (cut == Cut::EllipsisAlone)
        return ellipsis;
    // The longest start that ends in a digit and fits with the ellipsis after it, in the room and the box's lead, so a
    // cut never ends at a sign, a decimal point or a separator.
    for (std::size_t length = text.empty() ? 0 : text.size() - 1; length > 0; --length)
    {
        if (!IsDigit(text[length - 1]))
            continue;
        std::string candidate = text.substr(0, length) + ellipsis;
        const float width = MeasureWidth(box, candidate);
        if (width <= box.WidthPx + box.LeadPx)
        {
            outWidthPx = width;
            return candidate;
        }
    }
    return ellipsis;
}

} // namespace GameEngine
