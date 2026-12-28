// The search of the Inspector: what it marks, what it hides, and what is left of it after a row is deleted.

#include "Panels/Inspector/InspectorSearchFilter.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>

namespace GameEngine
{
namespace
{

using Editor::InspectorSearchFilter;
using EditorTesting::FindLabel;
using EditorTesting::FindLabelRow;

UIElement& AddRow(UIElement& parent, const std::string& text)
{
    auto row = std::make_unique<UIElement>();
    row->AddClass("inspector-row");
    auto label = std::make_unique<Label>();
    label->SetText(text);
    row->AddChild(std::move(label));
    UIElement& added = *row;
    parent.AddChild(std::move(row));
    return added;
}

Foldout& AddSection(UIElement& parent, const std::string& title)
{
    auto section = std::make_unique<Foldout>();
    section->SetTitle(title);
    section->SetExpanded(false);
    Foldout& added = *section;
    parent.AddChild(std::move(section));
    return added;
}

bool IsHidden(const UIElement& element) { return element.HasClass("search-filtered-out"); }
bool IsMarked(const UIElement& element) { return element.HasClass("search-match"); }

} // namespace

TEST(InspectorSearchFilterTests, ASearchOpensTheSectionWithAMatchAndHidesTheRest)
{
    UIElement content;
    Foldout& shape = AddSection(content, "Shape");
    UIElement& radius = AddRow(*shape.GetContentContainer(), "Radius");
    UIElement& closed = AddRow(*shape.GetContentContainer(), "Closed");
    Foldout& sound = AddSection(content, "Sound");
    UIElement& volume = AddRow(*sound.GetContentContainer(), "Volume");
    InspectorSearchFilter search;

    search.Apply(content, "RADI");
    EXPECT_TRUE(IsMarked(*FindLabel(content, "Radius")));
    EXPECT_FALSE(IsHidden(radius));
    EXPECT_TRUE(IsHidden(closed));
    EXPECT_TRUE(shape.IsExpanded());
    EXPECT_FALSE(IsHidden(shape));
    EXPECT_FALSE(sound.IsExpanded());
    EXPECT_TRUE(IsHidden(sound));

    search.Apply(content, "sound");
    EXPECT_TRUE(IsHidden(shape));
    EXPECT_FALSE(IsMarked(*FindLabel(content, "Radius")));
    EXPECT_FALSE(IsHidden(volume)) << "a section whose title matches shows all of its rows";
}

TEST(InspectorSearchFilterTests, AKeptSectionStaysAndOpensOnlyWhenNothingMatches)
{
    UIElement content;
    Foldout& spline = AddSection(content, "Spline");
    UIElement& closed = AddRow(*spline.GetContentContainer(), "Closed");
    Foldout& points = AddSection(*spline.GetContentContainer(), "Control Points");
    points.AddClass("search-kept");
    Foldout& sound = AddSection(content, "Sound");
    AddRow(*sound.GetContentContainer(), "Volume");
    InspectorSearchFilter search;

    search.Apply(content, "volume");
    EXPECT_FALSE(IsHidden(spline));
    EXPECT_FALSE(IsHidden(points));
    EXPECT_FALSE(spline.IsExpanded()) << "the search opened a section without a match";
    EXPECT_TRUE(IsHidden(closed));

    search.Apply(content, "location");
    EXPECT_TRUE(spline.IsExpanded());
    EXPECT_TRUE(points.IsExpanded());
    EXPECT_FALSE(IsHidden(points));
    EXPECT_TRUE(IsHidden(closed));
    EXPECT_TRUE(IsHidden(sound));
}

TEST(InspectorSearchFilterTests, TheScopeLimitsTheSearchToLabelsOrToTitles)
{
    UIElement content;
    Foldout& section = AddSection(content, "Radius of the Bend");
    AddRow(*section.GetContentContainer(), "Radius");
    InspectorSearchFilter search;

    search.SetScope(InspectorSearchFilter::Scope::Labels);
    search.Apply(content, "radius");
    EXPECT_TRUE(IsMarked(*FindLabel(content, "Radius")));
    EXPECT_FALSE(IsMarked(section));

    search.SetScope(InspectorSearchFilter::Scope::Sections);
    search.Apply(content, "radius");
    EXPECT_FALSE(IsMarked(*FindLabel(content, "Radius")));
    EXPECT_TRUE(IsMarked(section));
}

TEST(InspectorSearchFilterTests, ARowThatReplacesADeletedOneIsSearchedAndTheEndOfTheSearchClearsIt)
{
    UIElement content;
    AddRow(content, "Radius");
    UIElement& roll = AddRow(content, "Roll");
    InspectorSearchFilter search;
    search.Apply(content, "radius");
    ASSERT_TRUE(IsHidden(roll));

    content.RemoveAllChildren();
    AddRow(content, "Roll");
    AddRow(content, "Radius");
    search.Refresh(content);
    EXPECT_TRUE(IsHidden(*FindLabelRow(content, "Roll")));
    EXPECT_TRUE(IsMarked(*FindLabel(content, "Radius")));

    search.Apply(content, "");
    EXPECT_FALSE(IsHidden(*FindLabelRow(content, "Roll")));
    EXPECT_FALSE(IsMarked(*FindLabel(content, "Radius")));
    search.Refresh(content);
    EXPECT_FALSE(IsHidden(*FindLabelRow(content, "Roll"))) << "a search that ended came back";
}

} // namespace GameEngine
