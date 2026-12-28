// The Input script API facade answers what the game's InputSystem answers, or a default without one, and the
// layouts the script API description computes for its records are the compiler's.
#include "Input/InputScriptApi.h"

#include "Core/Engine.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Mathematics/VectorPrinting.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <fstream>
#include <string>
#include <string_view>

using namespace GameEngine::Input;
using GameEngine::Mathematics::Vector2;

namespace
{

constexpr std::int32_t kKeyA = kKeyCode_A;
constexpr std::int32_t kMouseLeft = kMouseButton_Left;
constexpr ContextId kContext = HashInput("ScriptApi.Context");
constexpr ActionId kJump = HashInput("ScriptApi.Jump");

// Makes `input` the input system that the game reads, for one test.
class GameInputScope
{
  public:
    explicit GameInputScope(InputSystem& input) { GameEngine::EngineCore::GetInstance().SetRuntimeInput(&input); }
    ~GameInputScope() { GameEngine::EngineCore::GetInstance().SetRuntimeInput(nullptr); }
    GameInputScope(const GameInputScope&) = delete;
    GameInputScope& operator=(const GameInputScope&) = delete;
};

// The record's entry in the module's committed description, by its id ("Input.ActionState").
nlohmann::json DescribedRecord(std::string_view id)
{
    std::ifstream file(GE_ENGINE_API_DESCRIPTION);
    const nlohmann::json module = nlohmann::json::parse(file);
    for (const nlohmann::json& record : module.at("records"))
        if (record.at("id").get<std::string>() == id)
            return record;
    return {};
}

std::size_t DescribedOffset(const nlohmann::json& record, std::string_view field)
{
    for (const nlohmann::json& entry : record.at("fields"))
        if (entry.at("name").get<std::string>() == field)
            return entry.at("offset").get<std::size_t>();
    return static_cast<std::size_t>(-1);
}

std::string DescribedDoc(const nlohmann::json& record, std::string_view field)
{
    for (const nlohmann::json& entry : record.at("fields"))
        if (entry.at("name").get<std::string>() == field)
            if (const auto it = entry.find("doc"); it != entry.end() && it->is_string())
                return it->get<std::string>();
    return {};
}

} // namespace

// A program without an application, such as a test, has no input system: a script asks without a check of its own.
TEST(InputScriptApiTests, WithoutAnInputSystemAQueryAnswersItsDefaultAndARequestDoesNothing)
{
    ASSERT_EQ(GameEngine::EngineCore::GetInstance().GetRuntimeInput(), nullptr);

    EXPECT_FALSE(Script::IsKeyDown(Key::A));
    EXPECT_FALSE(Script::WasKeyPressed(Key::A));
    EXPECT_FALSE(Script::WasKeyReleased(Key::A));
    EXPECT_FALSE(Script::IsMouseButtonDown(MouseButton::Left));
    EXPECT_FALSE(Script::WasMouseButtonPressed(MouseButton::Left));
    EXPECT_FALSE(Script::WasMouseButtonReleased(MouseButton::Left));
    EXPECT_FALSE(Script::IsPointerInWindow());
    EXPECT_FALSE(Script::IsWindowFocused());
    EXPECT_FALSE(Script::IsGamepadConnected(0));
    EXPECT_FALSE(Script::IsGamepadButtonDown(0, GamepadButton::A));
    EXPECT_EQ(Script::GetGamepadAxis(0, GamepadAxis::LeftX), 0.0f);
    EXPECT_EQ(Script::GetMousePosition(), Vector2());
    EXPECT_EQ(Script::GetPlaySurfaceSize(), Vector2());
    EXPECT_EQ(Script::GetMouseDelta(), Vector2());
    EXPECT_EQ(Script::GetGamepadRuntimeState(), GamepadRuntimeState::Starting);

    Script::LockPointer();
    EXPECT_EQ(Script::GetPointerLockState(), PointerLockState::Unlocked);
    Script::UnlockPointer();

    Script::RegisterAction(kContext, kJump, ActionKind::Button);
    Script::BindKey(kContext, kJump, Key::A);
    Script::BindMouseButton(kContext, kJump, MouseButton::Left);
    Script::BindMouseAxis(kContext, kJump, MouseAxis::MotionX);
    Script::BindGamepadButton(kContext, kJump, GamepadButton::A);
    Script::BindGamepadAxis(kContext, kJump, GamepadAxis::LeftX);
    Script::PushContext(kContext);
    Script::SetContextEnabled(kContext, true);
    EXPECT_FALSE(Script::GetActionState(kJump).pressed);
    Script::PopContext(kContext);
    Script::ClearBindings(kContext, kJump);
    Script::RemoveAction(kContext, kJump);
}

TEST(InputScriptApiTests, KeyAndButtonQueriesAnswerFromTheSystem)
{
    InputSystem input;
    const GameInputScope game(input);
    input.OnKey(kKeyA, kKeyActionPress, 0);
    input.OnMouseButton(kMouseLeft, true, 0);
    input.Update(0.016f);
    EXPECT_TRUE(Script::IsKeyDown(Key::A));
    EXPECT_TRUE(Script::WasKeyPressed(Key::A));
    EXPECT_FALSE(Script::WasKeyReleased(Key::A));
    EXPECT_TRUE(Script::IsMouseButtonDown(MouseButton::Left));
    EXPECT_TRUE(Script::WasMouseButtonPressed(MouseButton::Left));
    EXPECT_FALSE(Script::WasMouseButtonReleased(MouseButton::Left));

    input.OnKey(kKeyA, kKeyActionRelease, 0);
    input.OnMouseButton(kMouseLeft, false, 0);
    input.Update(0.016f);
    EXPECT_FALSE(Script::IsKeyDown(Key::A));
    EXPECT_FALSE(Script::WasKeyPressed(Key::A));
    EXPECT_TRUE(Script::WasKeyReleased(Key::A));
    EXPECT_FALSE(Script::IsMouseButtonDown(MouseButton::Left));
    EXPECT_TRUE(Script::WasMouseButtonReleased(MouseButton::Left));
}

TEST(InputScriptApiTests, PointerQueriesAnswerFromTheSystem)
{
    InputSystem input;
    const GameInputScope game(input);
    EXPECT_FALSE(Script::IsPointerInWindow());
    EXPECT_FALSE(Script::IsWindowFocused());

    input.OnWindowFocus(true);
    input.OnMouseMove({100.0f, 50.0f});
    input.OnMouseMove({104.0f, 47.0f});
    input.Update(0.016f);
    EXPECT_EQ(Script::GetMousePosition(), Vector2(104.0f, 47.0f));
    EXPECT_EQ(Script::GetMouseDelta(), Vector2(4.0f, -3.0f));
    EXPECT_TRUE(Script::IsPointerInWindow());
    EXPECT_TRUE(Script::IsWindowFocused());
}

TEST(InputScriptApiTests, PointerLockFollowsTheRequestAndTheHostsGrant)
{
    InputSystem input{SinkRole::Gameplay};
    const GameInputScope game(input);
    IRawInputSink& host = input;

    Script::LockPointer();
    EXPECT_EQ(Script::GetPointerLockState(), PointerLockState::Pending);
    host.OnPointerLock(true);
    EXPECT_EQ(Script::GetPointerLockState(), PointerLockState::Locked);
    Script::UnlockPointer();
    EXPECT_EQ(Script::GetPointerLockState(), PointerLockState::Unlocked);
}

TEST(InputScriptApiTests, GamepadPollQueriesReadEachSlotAndGuardOutOfRangeIndices)
{
    InputSystem input;
    const GameInputScope game(input);

    for (const std::int32_t slot : {-1, 0, 1, kMaxGamepads})
    {
        EXPECT_FALSE(Script::IsGamepadConnected(slot));
        EXPECT_FLOAT_EQ(Script::GetGamepadAxis(slot, GamepadAxis::LeftX), 0.0f);
        EXPECT_FALSE(Script::IsGamepadButtonDown(slot, GamepadButton::A));
    }

    const float restAxes[kGamepadAxisCount] = {};
    float activeAxes[kGamepadAxisCount] = {};
    activeAxes[static_cast<int>(GamepadAxis::LeftX)] = 0.75f;
    activeAxes[static_cast<int>(GamepadAxis::RightTrigger)] = 0.5f;

    input.OnGamepadState(0, restAxes, kGamepadAxisCount, /*connected=*/true);
    input.OnGamepadState(1, activeAxes, kGamepadAxisCount, /*connected=*/true);
    ASSERT_TRUE(input.OnGamepadButton(1, static_cast<int>(GamepadButton::A), /*down=*/true));

    EXPECT_TRUE(Script::IsGamepadConnected(0));
    EXPECT_TRUE(Script::IsGamepadConnected(1));
    EXPECT_FALSE(Script::IsGamepadConnected(2));
    EXPECT_FLOAT_EQ(Script::GetGamepadAxis(0, GamepadAxis::LeftX), 0.0f);
    EXPECT_FLOAT_EQ(Script::GetGamepadAxis(1, GamepadAxis::LeftX), 0.75f);
    EXPECT_FLOAT_EQ(Script::GetGamepadAxis(1, GamepadAxis::RightTrigger), 0.5f);
    EXPECT_FALSE(Script::IsGamepadButtonDown(0, GamepadButton::A));
    EXPECT_TRUE(Script::IsGamepadButtonDown(1, GamepadButton::A));
    EXPECT_FALSE(Script::IsGamepadButtonDown(1, GamepadButton::B));

    EXPECT_FALSE(input.OnGamepadButton(1, static_cast<int>(GamepadButton::A), /*down=*/false));
    EXPECT_FALSE(Script::IsGamepadButtonDown(1, GamepadButton::A));

    input.OnGamepadState(1, restAxes, kGamepadAxisCount, /*connected=*/false);
    EXPECT_FALSE(Script::IsGamepadConnected(1));
    EXPECT_FLOAT_EQ(Script::GetGamepadAxis(1, GamepadAxis::LeftX), 0.0f);
    EXPECT_TRUE(Script::IsGamepadConnected(0));
}

TEST(InputScriptApiTests, ActionAuthoringDrivesTheActionState)
{
    InputSystem input;
    const GameInputScope game(input);
    Script::RegisterAction(kContext, kJump, ActionKind::Button);
    Script::BindKey(kContext, kJump, Key::A);
    Script::PushContext(kContext);
    input.OnKey(kKeyA, kKeyActionPress, 0);
    input.Update(0.016f);
    EXPECT_TRUE(Script::GetActionState(kJump).pressed);
    EXPECT_TRUE(Script::GetActionState(kJump).justPressed);

    Script::SetContextEnabled(kContext, false);
    EXPECT_FALSE(Script::GetActionState(kJump).pressed);
    Script::SetContextEnabled(kContext, true);
    EXPECT_TRUE(Script::GetActionState(kJump).pressed);

    Script::ClearBindings(kContext, kJump);
    input.OnKey(kKeyA, kKeyActionRelease, 0);
    input.OnKey(kKeyA, kKeyActionPress, 0);
    input.Update(0.016f);
    EXPECT_FALSE(Script::GetActionState(kJump).pressed);

    Script::PopContext(kContext);
    Script::RemoveAction(kContext, kJump);
    EXPECT_FALSE(Script::GetActionState(kJump).pressed);
}

// Each typed binding reaches its device: a key with a forbidden modifier, a mouse button, and the
// pointer's motion as an axis times its scale.
TEST(InputScriptApiTests, TypedBindingsReadTheirDevice)
{
    InputSystem input;
    const GameInputScope game(input);
    const ActionId fire = HashInput("ScriptApi.Fire");
    const ActionId look = HashInput("ScriptApi.Look");
    Script::RegisterAction(kContext, kJump, ActionKind::Button);
    Script::RegisterAction(kContext, fire, ActionKind::Button);
    Script::RegisterAction(kContext, look, ActionKind::Axis);
    Script::BindKey(kContext, kJump, Key::A, 1.0f, ModifierFlags::None, ModifierFlags::Control);
    Script::BindMouseButton(kContext, fire, MouseButton::Right);
    Script::BindMouseAxis(kContext, look, MouseAxis::MotionX, 2.0f);

    input.OnKey(kKeyA, kKeyActionPress, kModControl);
    input.Update(0.016f);
    EXPECT_FALSE(Script::GetActionState(kJump).pressed) << "Control is forbidden on the key";

    input.OnMouseButton(kMouseButton_Right, true, 0);
    input.OnMouseMove({100.0f, 50.0f});
    input.Update(0.016f);
    input.OnMouseMove({104.0f, 47.0f});
    input.Update(0.016f);
    EXPECT_TRUE(Script::GetActionState(fire).pressed);
    EXPECT_FLOAT_EQ(Script::GetActionState(look).value, 8.0f);
}

// Two keys make one axis: each held key adds its scale to the axis action's value.
TEST(InputScriptApiTests, KeysWithOppositeScalesMakeOneAxis)
{
    InputSystem input;
    const GameInputScope game(input);
    const ActionId move = HashInput("ScriptApi.MoveX");
    Script::RegisterAction(kContext, move, ActionKind::Axis);
    Script::BindKey(kContext, move, Key::A, -1.0f);
    Script::BindKey(kContext, move, Key::D, 1.0f);

    input.OnKey(kKeyCode_A, kKeyActionPress, 0);
    input.Update(0.016f);
    EXPECT_FLOAT_EQ(Script::GetActionState(move).value, -1.0f);

    input.OnKey(kKeyCode_A, kKeyActionRelease, 0);
    input.OnKey(kKeyCode_D, kKeyActionPress, 0);
    input.Update(0.016f);
    EXPECT_FLOAT_EQ(Script::GetActionState(move).value, 1.0f);
}

TEST(InputScriptApiTests, DescribedRecordLayoutsAreTheCompilers)
{
    const nlohmann::json state = DescribedRecord("Input.ActionState");
    ASSERT_FALSE(state.is_null());
    EXPECT_EQ(state.at("size").get<std::size_t>(), sizeof(ActionState));
    EXPECT_EQ(state.at("align").get<std::size_t>(), alignof(ActionState));
    EXPECT_EQ(DescribedOffset(state, "pressed"), offsetof(ActionState, pressed));
    EXPECT_EQ(DescribedOffset(state, "justPressed"), offsetof(ActionState, justPressed));
    EXPECT_EQ(DescribedOffset(state, "justReleased"), offsetof(ActionState, justReleased));
    EXPECT_EQ(DescribedOffset(state, "value"), offsetof(ActionState, value));
}

TEST(InputScriptApiTests, DescribedActionStateFieldsCarryDocumentation)
{
    const nlohmann::json state = DescribedRecord("Input.ActionState");
    ASSERT_FALSE(state.is_null());
    EXPECT_FALSE(DescribedDoc(state, "pressed").empty());
    EXPECT_FALSE(DescribedDoc(state, "justPressed").empty());
    EXPECT_FALSE(DescribedDoc(state, "justReleased").empty());
    EXPECT_FALSE(DescribedDoc(state, "value").empty());
}
