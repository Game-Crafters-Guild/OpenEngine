#include "Inspectors/MaterialKeyNotices/UnusedValuesNotice.h"

#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIPlatform.h"

#include <cmath>
#include <utility>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kStyleAssetPath = "UI/controls/UnusedValuesNotice/UnusedValuesNotice.css";
constexpr const char* kRemoveLabel = "Remove Unused Values";
constexpr const char* kCopyLabel = "Copy Shader Lines";
constexpr const char* kCopiedLabel = "Copied";
// The class this notice gives "N more", the words that stand for the names the line leaves out.
constexpr const char* kMoreClass = "unused-values-more";
// The class that makes the two buttons each take a row of their own (UnusedValuesNotice.css).
constexpr const char* kStackedButtonClass = "unused-values-stacked-button";
// A width change smaller than this, in logical pixels, keeps the last fit.
constexpr float kFitWidthTolerance = 0.5f;

// "3 values in this material are not used by its shader: `a`, `b` and *1 more*." with the first
// `shownCount` names in the code font. The names are the adapter's own read names, which hold no backtick.
std::string UnusedValuesMarkdown(const std::vector<std::string>& names, size_t shownCount)
{
    const size_t count = names.size();
    const std::string opening = std::to_string(count) +
                                (count == 1 ? " value in this material is" : " values in this material are") +
                                " not used by its shader: ";
    std::vector<std::string> shown;
    for (size_t index = 0; index < shownCount; ++index)
        shown.push_back("`" + names[index] + "`");
    std::string line = opening + Join(shown, ", ");
    if (shownCount < count)
        line += " and *" + std::to_string(count - shownCount) + " more*";
    return line + ".";
}

// Each value the shader uses in place of the file's, then where to declare the values.
std::string LineTooltip(const UnusedValuesNotice::Content& content)
{
    const std::string file = content.ShaderFile.empty() ? std::string("the surface shader file") : content.ShaderFile;
    const bool one = content.Names.size() == 1;
    return Join(content.ValueSentences, "\n") + (one ? "\nDeclare it in " : "\nDeclare them in ") + file +
           (one ? " to use the material's value." : " to use the material's values.");
}

std::string RemoveTooltip(const UnusedValuesNotice::Content& content)
{
    const bool one = content.Names.size() == 1;
    return std::string(one ? "Remove this value from " : "Remove these values from ") + content.MaterialFile +
           (one ? ". Undo restores it." : ". Undo restores them.");
}

std::string CopyTooltip(const UnusedValuesNotice::Content& content)
{
    const std::string file = content.ShaderFile.empty() ? std::string("the surface shader file") : content.ShaderFile;
    const bool one = content.Names.size() == 1;
    return std::string(one ? "Copy the // @property line that declares this value. Paste it into "
                           : "Copy the // @property lines that declare these values. Paste them into ") +
           file + ".";
}

void MarkEmphasis(UIElement& element)
{
    if (element.HasClass(MarkdownText::kEmphasisClass))
        element.AddClass(kMoreClass);
    for (const auto& child : element.GetChildren())
        MarkEmphasis(*child);
}

} // namespace

UnusedValuesNotice::UnusedValuesNotice(Content content, std::function<void()> onRemove)
    : InspectorNotice(std::string(), Kind::Warning), m_Content(std::move(content)), m_Shown(m_Content.Names.size())
{
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    SetAction(kRemoveLabel, RemoveTooltip(m_Content), std::move(onRemove));
    SetSecondAction(kCopyLabel, CopyTooltip(m_Content), [this]() { CopyShaderLines(); });
    ShowLine();
    if (MarkdownText* line = GetMarkdownText())
        line->SetTooltip(LineTooltip(m_Content));
    // Every tooltip of the notice opens above its part, so none covers the other button.
    for (UIElement* part : {static_cast<UIElement*>(GetMarkdownText()), static_cast<UIElement*>(GetAction()),
                            static_cast<UIElement*>(GetSecondAction())})
        if (part)
            part->SetTooltipPlacement(TooltipPlacement::Above);
    // The confirmation stays on the button until the pointer leaves it.
    if (Button* copy = GetSecondAction())
        copy->RegisterEventHandler(kEventMouseLeave, [this](UIEvent&) { ShowCopyLabel(); });
}

void UnusedValuesNotice::OnPostLayout()
{
    InspectorNotice::OnPostLayout();
    const MarkdownText* line = GetMarkdownText();
    if (!line)
        return;
    const float width = line->GetLayoutWidth();
    if (width <= 0.0f || m_ShowPending)
        return;
    if (std::fabs(width - m_FitWidth) > kFitWidthTolerance)
    {
        m_FitWidth = width;
        if (m_Shown != m_Content.Names.size())
        {
            m_Shown = m_Content.Names.size();
            RequestShowLine();
            return;
        }
    }
    FitButtons();
    // The rows are the layout's own, so each name less waits for the next layout to be counted. One
    // name always shows, on a fourth row when it must.
    if (m_Shown > 1 && CountLineRows() > kMaxLines)
    {
        --m_Shown;
        RequestShowLine();
    }
}

void UnusedValuesNotice::RequestShowLine()
{
    // Not inside the layout: a text replaced there keeps its old words in the layout of the plate
    // until the end of the dispatch, and the plate keeps their height.
    m_ShowPending = PostSafeAction([this]() {
        m_ShowPending = false;
        ShowLine();
    });
}

void UnusedValuesNotice::ShowLine()
{
    SetMarkdownText(UnusedValuesMarkdown(m_Content.Names, m_Shown));
    if (MarkdownText* line = GetMarkdownText())
        MarkEmphasis(*line);
}

void UnusedValuesNotice::FitButtons()
{
    Button* remove = GetAction();
    Button* copy = GetSecondAction();
    const UIElement* plate = remove ? remove->GetParent() : nullptr;
    if (!remove || !copy || !plate)
        return;
    // The buttons' own widths are read while they sit at their content width, and kept.
    if (!m_Stacked)
    {
        m_ButtonsWidth = remove->GetLayoutWidth() + copy->GetLayoutWidth();
        if (m_ButtonsWidth <= 0.0f)
            return;
    }
    const auto& plateBox = plate->GetResolvedStyle().Layout;
    const float rowWidth = plate->GetLayoutWidth() - plateBox.Padding.Left - plateBox.Padding.Right;
    const bool stacked = m_ButtonsWidth + plateBox.ColumnGap > rowWidth;
    if (stacked == m_Stacked)
        return;
    m_Stacked = stacked;
    for (Button* button : {remove, copy})
    {
        if (stacked)
            button->AddClass(kStackedButtonClass);
        else
            button->RemoveClass(kStackedButtonClass);
    }
}

int UnusedValuesNotice::CountLineRows() const
{
    const MarkdownText* line = GetMarkdownText();
    if (!line || line->GetChildren().empty())
        return 0;
    // The line is one paragraph. Its rows are its height over the height of its first word (the count).
    // A name stays on one row: a name wider than the line ends in an ellipsis (UnusedValuesNotice.css).
    const UIElement* paragraph = line->GetChildren().back().get();
    if (paragraph->GetChildren().empty())
        return 0;
    const float rowHeight = paragraph->GetChildren().front()->GetLayoutHeight();
    if (rowHeight <= 0.0f)
        return 0;
    return static_cast<int>(std::lround(paragraph->GetLayoutHeight() / rowHeight));
}

void UnusedValuesNotice::CopyShaderLines()
{
    const UIManager* ui = GetOwnerManager();
    UI::IPlatformApi* platform = ui ? ui->GetPlatform() : nullptr;
    if (!platform)
        return;
    platform->SetClipboardText(m_Content.ShaderLines.c_str());
    if (Button* copy = GetSecondAction())
        copy->SetText(kCopiedLabel);
}

void UnusedValuesNotice::ShowCopyLabel()
{
    if (Button* copy = GetSecondAction())
        copy->SetText(kCopyLabel);
}

} // namespace GameEngine::Editor
