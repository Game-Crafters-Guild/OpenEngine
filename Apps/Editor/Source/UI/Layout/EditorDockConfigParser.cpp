#include "UI/Layout/EditorDockConfigParser.h"

#include "Editor/Registries/EditorPanelRegistry.h"
#include "Logger/Logger.h"
#include "Types/FlatSet.h"
#include "UI/UIElement.h"
#include "UI/Layout/DockConfigElements.h"

#include <algorithm>
#include <string>

namespace GameEngine
{
namespace EditorUI
{
namespace
{

static bool HasClass(const UIElement& el, const char* cls)
{
    if (!cls || !*cls)
        return false;
    const auto& classes = el.GetClasses();
    return std::find(classes.begin(), classes.end(), std::string(cls)) != classes.end();
}

static const UIElement* FindChildByClass(const UIElement& parent, const char* cls)
{
    for (const auto& c : parent.GetChildren())
    {
        if (!c)
            continue;
        if (HasClass(*c, cls))
            return c.get();
    }
    return nullptr;
}

static const UIElement* FindChildByClassAndId(const UIElement& parent, const char* cls, const char* id)
{
    for (const auto& c : parent.GetChildren())
    {
        if (!c)
            continue;
        if (!HasClass(*c, cls))
            continue;
        if (id && *id)
        {
            if (c->GetId() != id)
                continue;
        }
        return c.get();
    }
    return nullptr;
}

// A tab names a panel that the inventory declares or a panel that is in EditorPanelRegistry when the parse runs.
// A panel that registers after the parse fails the parse.
static bool IsKnownPanel(const FlatSet<std::string>& declaredPanels, const std::string& panelId)
{
    if (declaredPanels.Contains(panelId))
        return true;
    Editor::EditorPanelDescriptor registered;
    return Editor::EditorPanelRegistry::Get().TryGetPanel(panelId, registered);
}

static bool ParseLeaf(const UIElement& element, const FlatSet<std::string>& declaredPanels, std::unique_ptr<DockNode>& out)
{
    const auto* leafElement = dynamic_cast<const DockLeafNodeElement*>(&element);
    if (!leafElement)
        return false;
    auto leaf = DockNode::MakeLeaf();

    // Collect tabs in authored order.
    for (const auto& child : element.GetChildren())
    {
        if (!child)
            continue;
        const auto* tabElement = dynamic_cast<const DockTabNodeElement*>(child.get());
        if (!tabElement)
            continue;
        const std::string& panelId = tabElement->GetPanelId();
        if (panelId.empty())
            return false;
        if (!declaredPanels.Empty() && !IsKnownPanel(declaredPanels, panelId))
        {
            Logger::Log::Warning("Editor: the dock layout names the panel '{}', which its <DockPanels> list does not "
                                 "declare and no feature registered before the parse. Declare the panel in <DockPanels>, "
                                 "or register it in EditorPanelRegistry before the editor parses the layout.",
                                 panelId);
            return false;
        }
        leaf->AddTab(panelId);
    }

    // Optional active="PanelId"
    const std::string& active = leafElement->GetActiveTab();
    if (!active.empty())
    {
        (void)leaf->ActivateTab(active);
    }

    out = std::move(leaf);
    return true;
}

static bool ParseNodeRecursive(const UIElement& element,
                               const FlatSet<std::string>& declaredPanels,
                               std::unique_ptr<DockNode>& out)
{
    if (HasClass(element, "dock-leaf"))
    {
        return ParseLeaf(element, declaredPanels, out);
    }

    if (HasClass(element, "dock-split"))
    {
        const auto* splitElement = dynamic_cast<const DockSplitElement*>(&element);
        if (!splitElement)
            return false;
        const DockPosition direction = splitElement->GetDirection();
        const float ratio = splitElement->GetRatio();

        // Expect exactly two logical children for a split; ignore any non-node metadata.
        std::vector<const UIElement*> nodeChildren;
        nodeChildren.reserve(2);
        for (const auto& child : element.GetChildren())
        {
            if (!child)
                continue;
            if (HasClass(*child, "dock-leaf") || HasClass(*child, "dock-split"))
            {
                nodeChildren.push_back(child.get());
            }
        }
        if (nodeChildren.size() != 2)
            return false;

        std::unique_ptr<DockNode> first;
        std::unique_ptr<DockNode> second;
        if (!ParseNodeRecursive(*nodeChildren[0], declaredPanels, first))
            return false;
        if (!ParseNodeRecursive(*nodeChildren[1], declaredPanels, second))
            return false;

        auto split = std::make_unique<DockNode>();
        split->SetSplit(direction, ratio, std::move(first), std::move(second));
        out = std::move(split);
        return true;
    }

    return false;
}

} // namespace

bool TryParseEditorDockConfigFromDockspace(UIElement* dockspace, EditorDockConfig& out)
{
    out = EditorDockConfig{};
    if (!dockspace)
        return false;

    // Find dock-config root under dockspace.
    const UIElement* config = FindChildByClassAndId(*dockspace, "dock-config", "dock-config");
    if (!config)
        config = FindChildByClass(*dockspace, "dock-config");
    if (!config)
        return false;

    // Parse panel inventory.
    // Supports either:
    // - direct children of DockConfig, or
    // - a DockPanels container (recommended) containing DockablePanel children.
    FlatSet<std::string> panelIds;
    std::vector<const UIElement*> panelNodes;
    panelNodes.reserve(16);

    for (const auto& child : config->GetChildren())
    {
        if (!child)
            continue;
        if (HasClass(*child, "dock-panel"))
        {
            panelNodes.push_back(child.get());
            continue;
        }
        if (HasClass(*child, "dock-panels"))
        {
            for (const auto& grandchild : child->GetChildren())
            {
                if (!grandchild)
                    continue;
                if (HasClass(*grandchild, "dock-panel"))
                {
                    panelNodes.push_back(grandchild.get());
                }
            }
        }
    }

    for (const UIElement* panelNode : panelNodes)
    {
        if (!panelNode)
            continue;

        EditorDockPanelDef definition{};
        definition.id = panelNode->GetId();
        const auto* panelElement = dynamic_cast<const DockablePanelElement*>(panelNode);
        if (!panelElement)
            return false;
        definition.type = panelElement->GetPanelType();
        definition.title = panelElement->GetPanelTitle();
        definition.layout = panelElement->GetLayoutPath();
        definition.style = panelElement->GetStylePath();
        definition.icon = panelElement->GetTabIcon();
        definition.showInMenu = panelElement->GetShowInMenu();

        if (definition.id.empty() || definition.type.empty())
            return false;
        if (!panelIds.Insert(definition.id))
            return false;

        out.panels.push_back(std::move(definition));
    }
    if (out.panels.empty())
        return false;

    // Find the default layout node.
    const UIElement* layout = FindChildByClassAndId(*config, "dock-layout", "default");
    if (!layout)
        layout = FindChildByClass(*config, "dock-layout");
    if (!layout)
        return false;

    // A dock-layout should contain exactly one root node (leaf or split).
    const UIElement* layoutRoot = nullptr;
    for (const auto& child : layout->GetChildren())
    {
        if (!child)
            continue;
        if (HasClass(*child, "dock-leaf") || HasClass(*child, "dock-split"))
        {
            if (layoutRoot)
                return false;
            layoutRoot = child.get();
        }
    }
    if (!layoutRoot)
        return false;

    std::unique_ptr<DockNode> dockRoot;
    if (!ParseNodeRecursive(*layoutRoot, panelIds, dockRoot))
        return false;

    out.defaultLayout.root = std::move(dockRoot);
    return out.defaultLayout.root != nullptr;
}

} // namespace EditorUI
} // namespace GameEngine


