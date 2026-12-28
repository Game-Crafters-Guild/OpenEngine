#include "Panels/Inspector/InspectorFocusKeeper.h"

#include "Inspectors/InspectorUIHelpers.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/InspectorSection.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <ranges>
#include <typeinfo>
#include <utility>

namespace GameEngine::Editor
{

namespace
{
bool IsRow(const UIElement& element)
{
    return element.HasClass("inspector-row");
}

// The text that names `row`: its label, or the first label in its label cell. Empty without one.
std::string RowName(UIElement& row)
{
    if (const auto* const label = dynamic_cast<const Label*>(InspectorUI::RowLabel(&row)))
        return label->GetText();
    for (const auto& cell : row.GetChildren())
        if (cell->HasClass("inspector-label-cell"))
            for (const auto& child : cell->GetChildren())
                if (const auto* const label = dynamic_cast<const Label*>(child.get()))
                    return label->GetText();
    return {};
}

// What stays the same for an element when its inspector rebuilds: the title of a section or a foldout, the label of a
// row, and the type and the first class of each other element. Empty for a row without a label.
std::string NameOf(UIElement& element)
{
    if (const auto* const section = dynamic_cast<const InspectorSection*>(&element))
        return "section " + section->GetTitle();
    if (const auto* const foldout = dynamic_cast<const Foldout*>(&element))
        return "foldout " + foldout->GetTitle();
    if (IsRow(element))
    {
        const std::string name = RowName(element);
        return name.empty() ? name : "row " + name;
    }
    const std::vector<std::string>& classes = element.GetClasses();
    return typeid(element).name() + (classes.empty() ? std::string() : " " + classes.front());
}

// The children of `parent` with the name `name`, in their order.
std::vector<UIElement*> ChildrenNamed(const UIElement& parent, const std::string& name)
{
    std::vector<UIElement*> children;
    for (const auto& child : parent.GetChildren())
        if (NameOf(*child) == name)
            children.push_back(child.get());
    return children;
}
} // namespace

InspectorFocusKeeper::InspectorFocusKeeper(UIElement& inspector) : m_Inspector(inspector)
{
    const UIManager* const ui = inspector.GetOwnerManager();
    if (!ui || ui->GetFocusedElementId().empty())
        return;
    std::vector<UIElement*> path;
    for (UIElement* element = inspector.FindById(HashStringId(ui->GetFocusedElementId()));
         element && element != &inspector; element = element->GetParent())
        path.push_back(element);

    std::vector<Step> place;
    bool isInRow = false;
    for (UIElement* const element : std::views::reverse(path))
    {
        Step step{.Name = NameOf(*element)};
        const std::vector<UIElement*> alike = ChildrenNamed(*element->GetParent(), step.Name);
        const auto position = std::ranges::find(alike, element);
        if (step.Name.empty() || position == alike.end() || (!isInRow && alike.size() > 1))
            return;
        step.Index = static_cast<std::size_t>(position - alike.begin());
        place.push_back(std::move(step));
        isInRow = isInRow || IsRow(*element);
    }
    m_Place = std::move(place);
}

InspectorFocusKeeper::~InspectorFocusKeeper()
{
    UIManager* const ui = m_Inspector.GetOwnerManager();
    if (m_Place.empty() || !ui || !ui->GetFocusedElementId().empty())
        return;
    UIElement* const element = FindPlace();
    if (!element || !element->IsFocusable())
        return;
    ui->FocusElement(element);
    // As after Enter in a field that stays: the next text replaces the old one.
    if (auto* const text = dynamic_cast<TextField*>(element))
        text->SelectAll();
}

UIElement* InspectorFocusKeeper::FindPlace() const
{
    UIElement* place = &m_Inspector;
    bool isInRow = false;
    for (const Step& step : m_Place)
    {
        const std::vector<UIElement*> alike = ChildrenNamed(*place, step.Name);
        if (step.Index >= alike.size() || (!isInRow && alike.size() > 1))
            return nullptr;
        place = alike[step.Index];
        isInRow = isInRow || IsRow(*place);
    }
    return place;
}

} // namespace GameEngine::Editor
