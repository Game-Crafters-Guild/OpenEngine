#include "Panels/Inspector/InspectorSearchFilter.h"

#include "Types/StringUtils.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ListView.h"
#include "UI/UIElement.h"

namespace GameEngine::Editor
{

namespace
{

constexpr const char* kMatchClass = "search-match";
constexpr const char* kHiddenClass = "search-filtered-out";
constexpr const char* kKeptClass = "search-kept";

void Open(UIElement& element)
{
    auto* section = dynamic_cast<Foldout*>(&element);
    if (section && !section->IsExpanded())
        section->SetExpanded(true);
}

// Opens the kept sections and the sections around them. Returns whether `element` or an element in it is kept.
bool OpenKeptSections(UIElement& element)
{
    bool hasKept = element.HasClass(kKeptClass);
    for (const auto& child : element.GetChildren())
        hasKept |= OpenKeptSections(*child);
    if (hasKept)
        Open(element);
    return hasKept;
}

void RemoveMarks(UIElement& element)
{
    element.RemoveClass(kMatchClass);
    element.RemoveClass(kHiddenClass);
    for (const auto& child : element.GetChildren())
        RemoveMarks(*child);
}

// Hides the rows and the sections that hold no match and no kept section and stand in no matching section. Returns
// whether `element` or an element in it matches or is kept.
bool HideTheRest(UIElement& element, const UIElement& content, bool isInMatch)
{
    const bool isShown = isInMatch || element.HasClass(kMatchClass);
    bool isNeeded = isShown || element.HasClass(kKeptClass);
    for (const auto& child : element.GetChildren())
        isNeeded |= HideTheRest(*child, content, isShown);

    const bool isRowOrSection = element.GetParent() == &content || element.HasClass("inspector-row") ||
                                dynamic_cast<const Foldout*>(&element) != nullptr;
    if (isRowOrSection && !isNeeded)
        element.AddClass(kHiddenClass);
    return isNeeded;
}

} // namespace

void InspectorSearchFilter::Apply(UIElement& content, std::string_view text)
{
    m_Text = text;
    if (m_Text.empty())
        RemoveMarks(content);
    else
        Refresh(content);
}

void InspectorSearchFilter::Refresh(UIElement& content) const
{
    if (m_Text.empty())
        return;
    RemoveMarks(content);
    if (!MarkMatches(content))
        (void)OpenKeptSections(content);
    for (const auto& child : content.GetChildren())
        (void)HideTheRest(*child, content, /*isInMatch=*/false);
}

// Returns whether `element` or an element in it matches, and opens each section for which that is true.
bool InspectorSearchFilter::MarkMatches(UIElement& element) const
{
    // A row of a list shows another item after a scroll, and a mark would stay on the row.
    if (dynamic_cast<const ListView*>(&element))
        return false;

    bool hasMatch = IsMatch(element);
    if (hasMatch)
        element.AddClass(kMatchClass);
    for (const auto& child : element.GetChildren())
        hasMatch |= MarkMatches(*child);

    if (hasMatch)
        Open(element);
    return hasMatch;
}

bool InspectorSearchFilter::IsMatch(const UIElement& element) const
{
    if (const auto* label = m_Scope != Scope::Sections ? dynamic_cast<const Label*>(&element) : nullptr)
        return ContainsIgnoreCase(label->GetText(), m_Text);
    if (const auto* section = m_Scope != Scope::Labels ? dynamic_cast<const Foldout*>(&element) : nullptr)
        return ContainsIgnoreCase(section->GetTitle(), m_Text);
    return false;
}

} // namespace GameEngine::Editor
