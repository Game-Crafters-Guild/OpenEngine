// The keyboard focus of an inspector over a rebuild of its rows: it goes to the control in the same place, so that the
// next key goes on from the last one.

#include "Panels/Inspector/InspectorFocusKeeper.h"

#include "Components/Rendering/WindVolume.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/WindVolumeInspector.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/InspectorSection.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

class InspectorFocusKeeperTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto window = std::make_unique<UIElement>();
        m_Window = window.get();
        auto inspector = std::make_unique<UIElement>();
        m_Inspector = inspector.get();
        m_Window->AddChild(std::move(inspector));
        m_Ui.SetRoot(std::move(window));
    }

    // A section with one button in each row.
    void AddSection(const std::string& title, const std::vector<std::string>& labels)
    {
        auto section = std::make_unique<InspectorSection>(title);
        for (const std::string& label : labels)
            InspectorUI::AddFieldRow(section->GetContentRoot(), label, std::make_unique<Button>())
                ->SetTooltip(title + "/" + label);
        m_Inspector->AddChild(std::move(section));
    }

    void Focus(const std::string& place) { m_Ui.FocusElement(FindPlace(m_Window, place)); }

    // The place of the element with the focus, or empty.
    std::string FocusedPlace()
    {
        const std::string& id = m_Ui.GetFocusedElementId();
        const UIElement* const element = id.empty() ? nullptr : m_Window->FindById(HashStringId(id));
        return element ? element->GetTooltip() : std::string();
    }

    void Rebuild(const std::function<void()>& build)
    {
        const Editor::InspectorFocusKeeper keepFocus(*m_Inspector);
        m_Inspector->RemoveAllChildren();
        build();
    }

    static UIElement* FindPlace(UIElement* element, const std::string& place)
    {
        if (element->GetTooltip() == place)
            return element;
        for (const auto& child : element->GetChildren())
            if (UIElement* const found = FindPlace(child.get(), place))
                return found;
        return nullptr;
    }

    UIManager m_Ui{nullptr};
    UIElement* m_Window = nullptr;
    UIElement* m_Inspector = nullptr;
};

TEST_F(InspectorFocusKeeperTests, TheFocusStaysInItsRowWhenOtherRowsAndSectionsComeAndGo)
{
    AddSection("Light", {"Color", "Range"});
    AddSection("Fog", {"Color", "Range"});
    Focus("Fog/Range");
    Rebuild([this] {
        AddSection("Wind", {"Range"});
        AddSection("Fog", {"Density", "Color", "Height", "Range"});
    });
    EXPECT_EQ(FocusedPlace(), "Fog/Range");
}

TEST_F(InspectorFocusKeeperTests, ARowThatIsGoneGivesTheFocusToNoOther)
{
    AddSection("Light", {"Color", "Range"});
    Focus("Light/Range");
    Rebuild([this] { AddSection("Light", {"Color", "Angle"}); });
    EXPECT_EQ(FocusedPlace(), "");
}

// The next key must not act on another entry of a list, so a row that cannot be told from another one gets no focus.
TEST_F(InspectorFocusKeeperTests, ARowWithoutALabelOrWithTheLabelOfAnotherRowGetsNoFocus)
{
    for (const std::vector<std::string>& labels : {std::vector<std::string>{"", "Range"}, {"Rock", "Rock", "Range"}})
    {
        m_Inspector->RemoveAllChildren();
        AddSection("Parts", labels);
        Focus("Parts/" + labels.front());
        ASSERT_NE(FocusedPlace(), "") << "control: the row had the focus";
        Rebuild([&] { AddSection("Parts", labels); });
        EXPECT_EQ(FocusedPlace(), "") << labels.front();
    }
}

// As after Enter in a field that stays: the whole text is selected, so the next text replaces it.
TEST_F(InspectorFocusKeeperTests, ATextFieldComesBackWithItsTextSelected)
{
    const auto build = [this] {
        auto section = std::make_unique<InspectorSection>("Mark-up");
        auto field = std::make_unique<TextField>();
        field->SetValue("rock, moss");
        InspectorUI::AddFieldRow(section->GetContentRoot(), "Tags", std::move(field));
        m_Inspector->AddChild(std::move(section));
    };
    build();
    m_Ui.FocusElement(EditorTesting::FindFirst<TextField>(*m_Inspector));
    Rebuild(build);
    (void)m_Ui.OnChar('x');
    EXPECT_EQ(EditorTesting::FindFirst<TextField>(*m_Inspector)->GetValue(), "x");
}

TEST_F(InspectorFocusKeeperTests, AFocusOutsideOrMovedDuringTheRebuildStays)
{
    auto outside = std::make_unique<Button>();
    outside->SetTooltip("outside");
    m_Window->AddChild(std::move(outside));
    AddSection("Light", {"Color", "Range"});

    Focus("outside");
    Rebuild([this] { AddSection("Light", {"Color", "Range"}); });
    EXPECT_EQ(FocusedPlace(), "outside");

    Focus("Light/Range");
    Rebuild([this] {
        AddSection("Light", {"Color", "Range"});
        Focus("Light/Color");
    });
    EXPECT_EQ(FocusedPlace(), "Light/Color");
}

// The Inspector shows an asset in two containers: the rows of the selection, and the rows of the asset.
TEST_F(InspectorFocusKeeperTests, ASecondSpaceWorksInTheRebuiltRowsOfAnAsset)
{
    int presses = 0;
    const auto addRow = [&presses](UIElement* content, const std::string& label) {
        auto button = std::make_unique<Button>();
        button->RegisterEventHandler(kEventButtonClick, [&presses](UIEvent&) { ++presses; });
        InspectorUI::AddFieldRow(content, label, std::move(button))->SetTooltip(label);
    };
    const auto build = [&] {
        addRow(InspectorUI::AddAssetSelectionContent(m_Inspector), "Ship in builds");
        addRow(InspectorUI::AddAssetContent(m_Inspector), "Generate Mips");
    };
    build();
    for (const char* const label : {"Ship in builds", "Generate Mips"})
    {
        presses = 0;
        Focus(label);
        for (int press = 1; press <= 2; ++press)
        {
            (void)m_Ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0);
            (void)m_Ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionRelease, 0);
            EXPECT_EQ(presses, press) << label;
            Rebuild(build);
        }
        m_Ui.SetFocusById("");
    }
}

// Space in the Global row of a wind volume exchanges the rows below it. A second Space exchanges them back.
TEST_F(InspectorFocusKeeperTests, ASecondKeyWorksInTheRebuiltRowsOfAWindVolume)
{
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::WindVolume{});
    Editor::UndoRedoService undo;
    RegisterWindVolumeInspector();
    const auto* const inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::WindVolume>();
    ASSERT_NE(inspector, nullptr);
    std::vector<std::function<void()>> frameChecks;
    bool isRebuildAsked = false;
    InspectorContext context{};
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    context.FrameRefreshCallbacks = &frameChecks;
    context.RequestInspectorRefresh = [&isRebuildAsked] { isRebuildAsked = true; };
    const auto build = [&] {
        frameChecks.clear();
        auto section = std::make_unique<InspectorSection>("Wind Volume");
        context.Parent = section->GetContentRoot();
        m_Inspector->AddChild(std::move(section));
        (*inspector)(context);
    };
    build();
    m_Ui.FocusElement(EditorTesting::FindFirst<Toggle>(*m_Inspector));

    for (const bool isGlobal : {true, false})
    {
        (void)m_Ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0);
        (void)m_Ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionRelease, 0);
        ASSERT_EQ(world.GetComponent<Components::WindVolume>(entity)->IsGlobal, isGlobal);
        for (const auto& check : std::vector(frameChecks))
            check();
        ASSERT_TRUE(std::exchange(isRebuildAsked, false));
        Rebuild(build);
    }
}

} // namespace
