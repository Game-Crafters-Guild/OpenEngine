// GameUI::TakesPointerPressAt and its scripting export: a point in the units of the mouse position,
// on the play surface that the host publishes to the game's input, asks the press rule of the game
// UI (UI::TakesPointerPressAt, PointerPressQueryTests) at the matching UI pixel.
#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>

#include "GameUIHudFixture.h"

// The game UI's own export is under test here, not a restatement of it.
#include "Scripting/ScriptingABI.h"

#include "Core/Engine.h"
#include "Engine/GameUI/GameplayUI.h"
#include "Input/InputSystem.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"

using namespace GameEngine;
using GameEngine::UITesting::HudFixture;

namespace
{

// The game's input for one test: the host publishes the play surface to it, in the units of its
// mouse position.
class RuntimeInputScope
{
  public:
    RuntimeInputScope() { EngineCore::GetInstance().SetRuntimeInput(&m_Input); }
    ~RuntimeInputScope() { EngineCore::GetInstance().SetRuntimeInput(nullptr); }
    RuntimeInputScope(const RuntimeInputScope&) = delete;
    RuntimeInputScope& operator=(const RuntimeInputScope&) = delete;

    Input::InputSystem& Get() { return m_Input; }

  private:
    Input::InputSystem m_Input;
};

// The document is the 80x40 `btn` box at (40, 40) of the 200x200 game UI; the rest is open screen.
constexpr const char* kSmallHud = "<uielement class='btn'><uielement id='badge' /></uielement>\n";

} // namespace

// The play surface is 100 units square and the game UI 200 UI pixels square, so a surface point
// asks the UI at twice its coordinates.
TEST(GameUIPointerPressQueryTests, ASurfacePointAsksTheGameUiAtTheMatchingUiPixel)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    UIRegistration::RegisterBuiltInControls();

    RuntimeInputScope input;
    input.Get().SetPlaySurface(Mathematics::Vector2(100.0f, 100.0f), 1.0f);
    HudFixture hud(dev.get(), "gameui_press_query_surface", kSmallHud);
    ASSERT_TRUE(hud.Ok);
    UIElement* document = hud.Host->FindDocumentRoot(hud.Entity);
    ASSERT_NE(document, nullptr);
    const Mathematics::Rect rect = document->GetWindowRect();
    ASSERT_FLOAT_EQ(rect.X, 40.0f) << "fixture precondition: the document sits at (40, 40) of the game UI";
    ASSERT_FLOAT_EQ(rect.Width, 80.0f);

    // UI pixel (110, 70) is on the document; the same numbers as a surface point are UI pixel (220, 140), off it.
    const Mathematics::Vector2 onDocument(55.0f, 35.0f);
    UIElement* receiver = nullptr;
    EXPECT_TRUE(GameUI::TakesPointerPressAt(onDocument, &receiver));
    EXPECT_EQ(receiver, document);
    EXPECT_FALSE(GameUI::TakesPointerPressAt(Mathematics::Vector2(110.0f, 70.0f), &receiver))
        << "a point in UI pixels is not a surface point";
    EXPECT_EQ(receiver, nullptr);
    EXPECT_FALSE(GameUI::TakesPointerPressAt(Mathematics::Vector2(10.0f, 10.0f), &receiver))
        << "open screen passes the press to the game";

    uint64_t instanceId = 7;
    ASSERT_EQ(GE_GameUI_TakesPointerPressAt(onDocument.x, onDocument.y, &instanceId), GE_Result_Ok);
    EXPECT_EQ(instanceId, document->GetInstanceId());
    EXPECT_EQ(GE_GameUI_TakesPointerPressAt(onDocument.x, onDocument.y, nullptr), GE_Result_Ok)
        << "the out-parameter is optional";
    instanceId = 7;
    EXPECT_EQ(GE_GameUI_TakesPointerPressAt(10.0f, 10.0f, &instanceId), GE_Result_NotFound);
    EXPECT_EQ(instanceId, 0u) << "a press that passes the game UI by zeroes the out-parameter";
    EXPECT_EQ(GE_GameUI_TakesPointerPressAt(std::nanf(""), 10.0f, &instanceId), GE_Result_InvalidArg);
}

// Before the host publishes the surface the game UI cannot place the point, and takes no press.
TEST(GameUIPointerPressQueryTests, NoPublishedSurfaceTakesNoPress)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    UIRegistration::RegisterBuiltInControls();

    RuntimeInputScope input;
    HudFixture hud(dev.get(), "gameui_press_query_no_surface", kSmallHud);
    ASSERT_TRUE(hud.Ok);
    const Mathematics::Vector2 onDocument(55.0f, 35.0f);
    EXPECT_FALSE(GameUI::TakesPointerPressAt(onDocument));
    uint64_t instanceId = 7;
    EXPECT_EQ(GE_GameUI_TakesPointerPressAt(onDocument.x, onDocument.y, &instanceId), GE_Result_NotFound);
    EXPECT_EQ(instanceId, 0u);
}
