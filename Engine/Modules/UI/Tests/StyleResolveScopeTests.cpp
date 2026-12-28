#include "UI/Controls/Mount.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include <gtest/gtest.h>

#if defined(GE_HAVE_YOGA) && GE_HAVE_YOGA
#include "UIRgTestHarness.h"
#include "UITreeTestHelpers.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::UIParsing;
using GameEngine::UITesting::AddChildAndGet;

namespace
{

constexpr int kTreeDepth = 4;
constexpr int kFanout = 3;

void BuildTree(UIElement& parent, int depth, std::vector<UIElement*>& out)
{
    if (depth == kTreeDepth)
        return;
    for (int i = 0; i < kFanout; ++i)
    {
        UIElement* child = AddChildAndGet(parent, std::make_unique<UIElement>());
        out.push_back(child);
        BuildTree(*child, depth + 1, out);
    }
}

void CollectReachable(UIElement* el, std::vector<UIElement*>& out)
{
    if (!el)
        return;
    out.push_back(el);
    for (auto& child : el->GetChildren())
        CollectReachable(child.get(), out);
    CollectReachable(el->GetMountTarget(), out);
}

void CollectSubtree(UIElement* el, std::vector<const UIElement*>& out)
{
    out.push_back(el);
    for (auto& child : el->GetChildren())
        CollectSubtree(child.get(), out);
}

// The fields that the resolve walk writes.
struct WalkedFields
{
    VisualStyle Visual;

    bool operator==(const WalkedFields& o) const
    {
        const VisualStyle& a = Visual;
        const VisualStyle& b = o.Visual;
        return a.Color == b.Color && a.FontSize == b.FontSize && a.FontWeight == b.FontWeight &&
               a.FontStyle == b.FontStyle && a.FontVariant == b.FontVariant && a.FontFamily == b.FontFamily &&
               a.TextAlign == b.TextAlign && a.TextAlignSpecified == b.TextAlignSpecified &&
               a.WordBreak == b.WordBreak && a.OverflowWrap == b.OverflowWrap &&
               a.WhiteSpace == b.WhiteSpace && a.LineHeight == b.LineHeight && a.LetterSpacing == b.LetterSpacing &&
               a.Cursor == b.Cursor && a.Visible == b.Visible && a.PointerEvents == b.PointerEvents &&
               a.Opacity == b.Opacity;
    }
};

std::shared_ptr<Stylesheet> ParseSheet(const char* css)
{
    auto sheet = std::make_shared<Stylesheet>();
    EXPECT_TRUE(CSSParser::ParseStylesFromString(css, *sheet));
    return sheet;
}

constexpr const char* kSheet =
    ".warm { color: #c82828; }\n"
    ".big { font-size: 20px; }\n"
    ".pct { font-size: 150%; }\n"
    ".bold { font-weight: bold; }\n"
    ".hidden { visibility: hidden; }\n"
    ".theme { --accent: #0ac80a; }\n"
    ".accent { color: var(--accent, #010203); }\n"
    ".fade { transition: color 0.05s linear; }\n"
    "uielement:disabled { color: #5a5a5a; }\n";

constexpr const char* kReloadSheet =
    ".warm { color: #2828c8; letter-spacing: 2px; }\n"
    ".theme { letter-spacing: 3px; }\n";

} // namespace

// A class change on one leaf resolves the leaf and its ancestors only, not the whole tree.
TEST(StyleResolveScopeTests, LeafClassChangeVisitsOnlyItsAncestorChain)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev) GTEST_SKIP() << "Device init failed";
    UIRegistration::RegisterBuiltInControls();

    auto root = std::make_unique<UIElement>();
    std::vector<UIElement*> elements;
    BuildTree(*root, 0, elements);
    UIElement* leaf = elements.back();
    const size_t elementCount = elements.size() + 1;

    UIManager ui(dev);
    ui.SetRoot(std::move(root));
    ui.AddStylesheet(StylesheetHandle(ParseSheet(kSheet)));
    ui.SetUpdateProfilingEnabled(true);
    ui.Update(0.0f, /*interactive=*/true);
    ui.Update(0.0f, /*interactive=*/true);

    leaf->AddClass("warm");
    ui.Update(0.0f, /*interactive=*/true);

    UIManager::UpdateProfileFrame frame;
    ASSERT_TRUE(ui.GetLastUpdateProfileFrame(frame));
    EXPECT_EQ(frame.IdleFrame, 0u);
    EXPECT_GE(frame.StyleResolveVisits, 1u);
    EXPECT_LE(frame.StyleResolveVisits, static_cast<uint32_t>(kTreeDepth + 1))
        << "elements in the tree: " << elementCount;
    EXPECT_NE(leaf->GetResolvedStyle().Visual.Color, leaf->GetParent()->GetResolvedStyle().Visual.Color);

    // A class change on the root reaches every element that inherits its color.
    ui.GetRootElement()->AddClass("warm");
    ui.Update(0.0f, /*interactive=*/true);
    std::vector<const UIElement*> all;
    CollectSubtree(ui.GetRootElement(), all);
    for (const UIElement* el : all)
        EXPECT_EQ(el->GetResolvedStyle().Visual.Color, ui.GetRootElement()->GetResolvedStyle().Visual.Color);
}

namespace
{

// Marks every reachable element, so that the walk of ResolveStyles visits the whole tree.
void ResolveEveryElement(UIManager& ui)
{
    std::vector<UIElement*> nodes;
    CollectReachable(ui.GetRootElement(), nodes);
    for (UIElement* node : nodes)
        node->MarkDirty(UIElement::VisualDirty);
    ui.ResolveStyles();
}

struct StyleEdit
{
    const char* Name;
    bool AfterUpdate; // Applied after Update, so only the render-side ResolveStyles sees it.
    std::function<void()> Apply;
};

} // namespace

// After each kind of edit that can change an input of the walk, the partial walk gives the styles of a full walk.
TEST(StyleResolveScopeTests, PartialResolveEqualsWholeTreeResolve)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev) GTEST_SKIP() << "Device init failed";
    UIRegistration::RegisterBuiltInControls();

    auto rootOwner = std::make_unique<UIElement>();
    std::vector<UIElement*> scratch;
    BuildTree(*rootOwner, 0, scratch);
    auto mountOwner = std::make_unique<Mount>();
    Mount* mount = mountOwner.get();
    rootOwner->GetChildren()[0]->AddChild(std::move(mountOwner));
    auto mountTarget = std::make_unique<UIElement>();
    AddChildAndGet(*mountTarget, std::make_unique<UIElement>());
    auto secondMountTarget = std::make_unique<UIElement>();
    AddChildAndGet(*secondMountTarget, std::make_unique<UIElement>())->AddClass("bold");

    UIManager ui(dev);
    ui.SetRoot(std::move(rootOwner));
    mount->SetTarget(mountTarget.get());
    ui.AddStylesheet(StylesheetHandle(ParseSheet(kSheet)));
    ui.Update(0.0f, /*interactive=*/true);

    // a has grandchildren (b, then c) that declare no inherited property.
    UIElement* root = ui.GetRootElement();
    UIElement* mountParent = root->GetChildren()[0].get();
    UIElement* a = root->GetChildren()[1].get();
    UIElement* b = a->GetChildren()[0].get();
    UIElement* c = b->GetChildren()[0].get();
    UIElement* other = root->GetChildren()[2].get();
    UIElement* otherLeaf = other->GetChildren()[0]->GetChildren()[0].get();
    const StylesheetHandle reloadSheet(ParseSheet(kReloadSheet));
    UIElement* added = nullptr;

    const std::vector<StyleEdit> edits = {
        {"class on an ancestor", false, [&] { a->AddClass("warm"); }},
        {"class removed from the ancestor", false, [&] { a->RemoveClass("warm"); }},
        {"variable user", false, [&] { otherLeaf->AddClass("accent"); }},
        {"variable set on its ancestor", false, [&] { other->AddClass("theme"); }},
        {":disabled on an ancestor", false, [&] { b->SetEnabled(false); }},
        {":disabled cleared", false, [&] { b->SetEnabled(true); }},
        {"inline inherited color before Update", false, [&] { a->Style().Set(Style::Color, 0xFF102030u); }},
        {"inline inherited color after Update", true, [&] { a->Style().Set(Style::Color, 0xFF405060u); }},
        // Only the Mount's inherited output changes, so the walk must enter its target for that reason alone.
        {"inline inherited color on the Mount's parent after Update", true,
         [&] { mountParent->Style().Set(Style::Color, 0xFF708090u); }},
        {"inline font size after Update", true, [&] { a->Style().Set(Style::FontSize, StyleLength::Px(11.0f)); }},
        {"inline percentage font size", false,
         [&] { c->Style().Set(Style::FontSize, StyleLength::Percent(150.0f)); }},
        {"stylesheet added", false, [&] { ui.AddStylesheet(reloadSheet); }},
        {"stylesheet removed", false, [&] { ui.ReplaceGlobalStylesheetBlock({reloadSheet.get()}, {}); }},
        {"subtree reparented", false, [&] { other->AddChild(a->TakeChild(b)); }},
        {"child added", false, [&] { added = AddChildAndGet(*c, std::make_unique<UIElement>()); added->AddClass("big"); }},
        {"child removed, a transition declared", false, [&] { c->RemoveChild(added); c->AddClass("fade"); }},
        {"mount target changed, a color transition started", false,
         [&] { mount->SetTarget(secondMountTarget.get()); c->AddClass("warm"); }},
        {"color transition frame", false, [] {}},
        {"color transition end", false, [] {}},
    };

    std::vector<WalkedFields> previousReference;
    std::vector<UIElement*> initialNodes;
    CollectReachable(ui.GetRootElement(), initialNodes);
    for (UIElement* node : initialNodes)
        previousReference.push_back({node->GetResolvedStyle().Visual});

    for (const StyleEdit& edit : edits)
    {
        if (!edit.AfterUpdate)
            edit.Apply();
        ui.Update(0.02f, /*interactive=*/true);
        if (edit.AfterUpdate)
            edit.Apply();
        // Transitions write styles after Update's own walk; the render side resolves them.
        ui.ResolveStyles();

        std::vector<UIElement*> nodes;
        CollectReachable(ui.GetRootElement(), nodes);
        std::vector<WalkedFields> partial;
        partial.reserve(nodes.size());
        for (UIElement* node : nodes)
            partial.push_back({node->GetResolvedStyle().Visual});

        ResolveEveryElement(ui);
        std::vector<WalkedFields> reference;
        for (UIElement* node : nodes)
            reference.push_back({node->GetResolvedStyle().Visual});
        for (size_t i = 0; i < nodes.size(); ++i)
        {
            EXPECT_TRUE(partial[i] == reference[i])
                << "after '" << edit.Name << "': element " << i << " of " << nodes.size()
                << " differs from the walk of every element";
        }
        // An edit that changes no resolved style tests nothing.
        EXPECT_FALSE(reference == previousReference) << "'" << edit.Name << "' changes no resolved style";
        previousReference = std::move(reference);
    }
}

// A stylesheet change cascades every element again, and the cascade leaves an inline percentage font size
// for the walk. So the build pass must mark each element that it cascades.
TEST(StyleResolveScopeTests, StylesheetChangeResolvesInlinePercentageFontSize)
{
    auto* dev = SharedHeadlessDevice();
    if (!dev) GTEST_SKIP() << "Device init failed";
    UIRegistration::RegisterBuiltInControls();

    auto root = std::make_unique<UIElement>();
    UIElement* child = AddChildAndGet(*root, std::make_unique<UIElement>());
    UIManager ui(dev);
    ui.SetRoot(std::move(root));
    ui.AddStylesheet(StylesheetHandle(ParseSheet(kSheet)));
    child->Style().Set(Style::FontSize, StyleLength::Percent(150.0f));
    ui.Update(0.0f, /*interactive=*/true);
    ui.Update(0.0f, /*interactive=*/true);
    const float expected = ui.GetRootElement()->GetResolvedStyle().Visual.FontSize * 1.5f;
    ASSERT_FLOAT_EQ(child->GetResolvedStyle().Visual.FontSize, expected);

    ui.AddStylesheet(StylesheetHandle(ParseSheet(kReloadSheet)));
    ui.Update(0.0f, /*interactive=*/true);
    ui.ResolveStyles();
    EXPECT_FLOAT_EQ(child->GetResolvedStyle().Visual.FontSize, expected);
}

#endif
