#include "Graph/GraphCanvas.h"

#include "Graph/GraphModel.h"
#include "Graph/GraphPortedNode.h"
#include "Mathematics/Vector2.h"
#include "UI/ResolvedStyle.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{
constexpr float kCanvasWidthPx = 1200.0f;
constexpr float kCanvasHeightPx = 800.0f;
// The canvas paints the moving dot of a transition pulse in this color.
constexpr uint32_t kPulseDotColorArgb = 0xFFFFD37Au;

Graph::Port MakePort(const std::string& id, Graph::PortDirection direction)
{
    Graph::Port port;
    port.Id = id;
    port.Direction = direction;
    port.DataType = "float";
    return port;
}

Graph::Node MakeNode(const std::string& id, float x, float y, std::vector<Graph::Port> ports)
{
    Graph::Node node;
    node.Id = id;
    node.TypeId = "CanvasTestNode";
    node.PositionX = x;
    node.PositionY = y;
    node.Ports = std::move(ports);
    return node;
}

Graph::Edge MakeLink(const std::string& id, const std::string& target, const std::string& targetPort)
{
    Graph::Edge link;
    link.Id = id;
    link.SourceNodeId = "a";
    link.SourcePortId = "out";
    link.TargetNodeId = target;
    link.TargetPortId = targetPort;
    return link;
}

// Node "a" feeds "b" through link "ab" and "c" through link "ac".
Graph::Model MakeModel()
{
    Graph::Model model;
    model.Nodes.push_back(MakeNode("a", 0.0f, 0.0f, {MakePort("out", Graph::PortDirection::Out)}));
    model.Nodes.push_back(MakeNode("b", 480.0f, 0.0f,
                                   {MakePort("in1", Graph::PortDirection::In),
                                    MakePort("in2", Graph::PortDirection::In)}));
    model.Nodes.push_back(MakeNode("c", 480.0f, 320.0f, {MakePort("in1", Graph::PortDirection::In)}));
    model.Links.push_back(MakeLink("ab", "b", "in1"));
    model.Links.push_back(MakeLink("ac", "c", "in1"));
    return model;
}

void EraseLink(Graph::Model& model, const std::string& linkId)
{
    std::erase_if(model.Links, [&linkId](const Graph::Edge& link) { return link.Id == linkId; });
}

bool HasNodeWidget(const UIElement& element, const std::string& nodeId)
{
    if (const auto* node = dynamic_cast<const GraphPortedNode*>(&element); node && node->GetModelNodeId() == nodeId)
        return true;
    for (const auto& child : element.GetChildren())
        if (HasNodeWidget(*child, nodeId))
            return true;
    return false;
}

UIElement* NodeLayer(GraphCanvas& canvas)
{
    for (const auto& child : canvas.GetChildren())
        if (child->HasClass("graph-node-layer"))
            return child.get();
    return nullptr;
}

std::vector<UI::UIPrimitive> Draw(GraphCanvas& canvas)
{
    std::vector<UI::UIPrimitive> primitives;
    UI::PrimitiveEmitContext context{primitives, 0, 1.0f};
    const ResolvedStyle style{};
    canvas.OnGeneratePrimitives(context, style, 0.0f, 0.0f, kCanvasWidthPx, kCanvasHeightPx);
    return primitives;
}

bool IsWire(const UI::UIPrimitive& primitive)
{
    const UI::PrimitiveMode mode = UI::GetMode(primitive.ModeAndFlags);
    return mode == UI::PrimitiveMode::Line || mode == UI::PrimitiveMode::Bezier;
}

size_t WireCount(const std::vector<UI::UIPrimitive>& primitives)
{
    return static_cast<size_t>(std::count_if(primitives.begin(), primitives.end(), IsWire));
}

// The two end points of every wire piece, in draw order.
std::vector<Mathematics::Vector2> WireEnds(const std::vector<UI::UIPrimitive>& primitives)
{
    std::vector<Mathematics::Vector2> ends;
    for (const UI::UIPrimitive& primitive : primitives)
    {
        if (!IsWire(primitive))
            continue;
        ends.emplace_back(primitive.UvRect[0], primitive.UvRect[1]);
        ends.emplace_back(primitive.UvRect[2], primitive.UvRect[3]);
    }
    return ends;
}

size_t PulseDotCount(const std::vector<UI::UIPrimitive>& primitives)
{
    const uint32_t color = UI::PackFromARGB(kPulseDotColorArgb);
    return static_cast<size_t>(std::count_if(primitives.begin(), primitives.end(),
        [color](const UI::UIPrimitive& primitive)
        { return UI::GetMode(primitive.ModeAndFlags) == UI::PrimitiveMode::Rect && primitive.FillColor == color; }));
}

class GraphCanvasTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        Manager.SetRoot(std::make_unique<UIElement>());
        auto canvas = std::make_unique<GraphCanvas>(&Model);
        Canvas = canvas.get();
        Manager.GetRootElement()->AddChild(std::move(canvas));
    }

    Graph::Model Model = MakeModel();
    UIManager Manager{nullptr};
    GraphCanvas* Canvas = nullptr;
};

TEST_F(GraphCanvasTests, RebuildingTheWidgetsDropsOnlyTheWidgetOfANodeThatLeftTheModel)
{
    ASSERT_TRUE(HasNodeWidget(*Canvas, "a"));
    ASSERT_TRUE(HasNodeWidget(*Canvas, "c"));
    EraseLink(Model, "ac");
    std::erase_if(Model.Nodes, [](const Graph::Node& node) { return node.Id == "c"; });

    Canvas->RebuildNodeWidgets();

    EXPECT_FALSE(HasNodeWidget(*Canvas, "c"));
    EXPECT_TRUE(HasNodeWidget(*Canvas, "a"));
    EXPECT_TRUE(HasNodeWidget(*Canvas, "b"));
}

TEST_F(GraphCanvasTests, DeletedNodesStayHiddenUntilTheDeferredDeleteRemovesThem)
{
    Canvas->SetSelectedNodeId("b");
    Canvas->DeleteSelectedNodes();
    Canvas->RebuildNodeWidgets();

    EXPECT_FALSE(HasNodeWidget(*Canvas, "b")) << "a rebuild before the flush must not bring the deleted node back";
    ASSERT_NE(Model.FindNode("b"), nullptr) << "the model changes only at the flush";

    Canvas->FlushDeferredModelMutation(); // the hidden node gets one painted frame first
    Canvas->FlushDeferredModelMutation();

    EXPECT_EQ(Model.FindNode("b"), nullptr);
    ASSERT_EQ(Model.Links.size(), 1u);
    EXPECT_EQ(Model.Links.front().Id, "ac");
    EXPECT_TRUE(HasNodeWidget(*Canvas, "a"));
    EXPECT_TRUE(HasNodeWidget(*Canvas, "c"));
}

TEST_F(GraphCanvasTests, ADeletedLinkIsNotDrawnWhileItsDeleteWaits)
{
    ASSERT_EQ(WireCount(Draw(*Canvas)), 2u);
    Canvas->SetSelectedLinkId("ab");
    Canvas->DeleteSelectedLink();

    EXPECT_EQ(WireCount(Draw(*Canvas)), 1u);
    ASSERT_EQ(Model.Links.size(), 2u) << "the model changes only at the flush";

    Canvas->FlushDeferredModelMutation();
    Canvas->FlushDeferredModelMutation();

    ASSERT_EQ(Model.Links.size(), 1u);
    EXPECT_EQ(Model.Links.front().Id, "ac");
    EXPECT_EQ(WireCount(Draw(*Canvas)), 1u);
}

TEST_F(GraphCanvasTests, ATransitionPulseDrawsItsDotUntilItFades)
{
    ASSERT_EQ(PulseDotCount(Draw(*Canvas)), 0u);
    Canvas->AddRuntimeTransitionPulses({"ab"});
    EXPECT_EQ(PulseDotCount(Draw(*Canvas)), 1u);

    Canvas->TickRuntimeTransitionAnimation(0.5f);
    EXPECT_EQ(PulseDotCount(Draw(*Canvas)), 1u);

    Canvas->TickRuntimeTransitionAnimation(1.0f);
    EXPECT_EQ(PulseDotCount(Draw(*Canvas)), 0u);
}

TEST_F(GraphCanvasTests, AddingARunningPulseAgainDoesNotRestartItsFade)
{
    Canvas->AddRuntimeTransitionPulses({"ab"});
    Canvas->TickRuntimeTransitionAnimation(0.5f);
    Canvas->AddRuntimeTransitionPulses({"ab"});
    Canvas->TickRuntimeTransitionAnimation(1.0f);

    EXPECT_EQ(PulseDotCount(Draw(*Canvas)), 0u) << "the second add must not give the running pulse a new fade";
}

TEST_F(GraphCanvasTests, ReconcilingKeepsTheSelectionAndPulsesOfWhatTheModelStillHas)
{
    Canvas->AddRuntimeTransitionPulses({"ab", "ac"});
    Canvas->SetSelectedNodeId("a");
    const Graph::Edge removed = Model.Links.front();
    EraseLink(Model, removed.Id);

    Canvas->ReconcileStateWithModel();

    EXPECT_TRUE(Canvas->IsNodeSelected("a"));
    Model.Links.push_back(removed);
    EXPECT_EQ(PulseDotCount(Draw(*Canvas)), 1u) << "the pulse of the removed link must not come back with it";
}

TEST_F(GraphCanvasTests, RetargetingALinkRedrawsItsStraightWireAtTheNewPort)
{
    Canvas->SetUseStraightLines(true);
    const std::vector<Mathematics::Vector2> before = WireEnds(Draw(*Canvas));
    ASSERT_FALSE(before.empty());

    Model.Links.front().TargetPortId = "in2";

    EXPECT_NE(WireEnds(Draw(*Canvas)), before) << "only the link's port id changed, and the wire must follow it";
}

TEST_F(GraphCanvasTests, ANodeTitleAlignmentReachesEveryOpenCanvas)
{
    const std::string original = GraphCanvas::GetNodeHeaderAlignment();
    const std::string other = original == "center" ? "right" : "center";
    auto second = std::make_unique<GraphCanvas>(&Model);

    GraphCanvas::SetNodeHeaderAlignment(other);

    EXPECT_TRUE(NodeLayer(*Canvas)->HasClass("gn-title-align--" + other));
    EXPECT_TRUE(NodeLayer(*second)->HasClass("gn-title-align--" + other));

    second.reset();
    GraphCanvas::SetNodeHeaderAlignment(original);
    EXPECT_TRUE(NodeLayer(*Canvas)->HasClass("gn-title-align--" + original));
}

} // namespace
