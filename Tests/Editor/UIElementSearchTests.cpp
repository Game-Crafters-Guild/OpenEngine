// The element tree searches that the Editor tests share: the first match depth first, the start element included,
// and null when no element matches.

#include "UIElementSearch.h"

#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

using namespace GameEngine;
using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

namespace
{

Label* AddLabel(UIElement& parent, const std::string& text)
{
    auto label = std::make_unique<Label>();
    label->SetText(text);
    Label* added = label.get();
    parent.AddChild(std::move(label));
    return added;
}

// root
//   branch
//     deep: Label "Name"
//   later: Label "Name"
//   other: Label "Other"
struct SearchTree
{
    UIElement Root;
    UIElement* Branch = nullptr;
    Label* Deep = nullptr;
    Label* Later = nullptr;
    Label* Other = nullptr;

    SearchTree()
    {
        auto branch = std::make_unique<UIElement>();
        Branch = branch.get();
        Root.AddChild(std::move(branch));
        Deep = AddLabel(*Branch, "Name");
        Later = AddLabel(Root, "Name");
        Other = AddLabel(Root, "Other");
    }
};

} // namespace

TEST(EditorUIElementSearchTests, FindFirstGivesTheStartElementThenTheFirstMatchDepthFirst)
{
    SearchTree tree;
    EXPECT_EQ(FindFirst<UIElement>(tree.Root), &tree.Root);
    EXPECT_EQ(FindFirst<Label>(tree.Root), tree.Deep) << "a child's tree comes before the next child";
    EXPECT_EQ(FindFirst<Label>(*tree.Later), tree.Later);
    UIElement empty;
    EXPECT_EQ(FindFirst<Label>(empty), nullptr);
}

TEST(EditorUIElementSearchTests, FindLabelGivesTheFirstLabelWithExactlyTheText)
{
    SearchTree tree;
    EXPECT_EQ(FindLabel(tree.Root, "Name"), tree.Deep) << "a child's tree comes before the next child";
    EXPECT_EQ(FindLabel(*tree.Later, "Name"), tree.Later);
    EXPECT_EQ(FindLabel(tree.Root, "Other"), tree.Other);
    EXPECT_EQ(FindLabel(tree.Root, "Nam"), nullptr) << "the text matches whole, not as a prefix";
    EXPECT_EQ(FindLabel(tree.Root, "Missing"), nullptr);
}
