// The Input script API through its generated table, end to end on the runtime sink: the calls the
// C# Input class makes (Managed/Scripting.Bindings/Generated/Input.g.cs), so the chain a script
// actually gets is what is pinned here rather than the C++ API underneath it.
#include "gtest/gtest.h"

#include "Core/Engine.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Scripting/ScriptingABI.h"
#include "scripting/Input.script.gen.h"

namespace
{
using GameEngine::Input::ActionKind;
using GameEngine::Input::ActionState;
using GameEngine::Input::GamepadAxis;
using GameEngine::Input::GamepadButton;
using GameEngine::Input::Key;
using GameEngine::Input::ModifierFlags;
using GameEngine::Input::PointerLockState;

// Ids the way a script makes them (StringId from a name).
constexpr uint64_t kScriptContext = GameEngine::Input::HashInput("Script.Gameplay");
constexpr uint64_t kMoveForward = GameEngine::Input::HashInput("Script.Gameplay.MoveForward");
constexpr uint64_t kJump = GameEngine::Input::HashInput("Script.Gameplay.Jump");

// Points the scripts' input at a sink this test owns, and puts the engine back afterwards so no
// other suite inherits it.
struct ScopedRuntimeInput
{
    explicit ScopedRuntimeInput(GameEngine::Input::InputSystem& sink)
    {
        GameEngine::EngineCore::GetInstance().SetRuntimeInput(&sink);
    }
    ~ScopedRuntimeInput() { GameEngine::EngineCore::GetInstance().SetRuntimeInput(nullptr); }
};

const GE_Input_Table_v1& InputTable()
{
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_Input_GetInterface(GE_Input_Hash, &table, &size), GE_Result_Ok);
    EXPECT_EQ(size, sizeof(GE_Input_Table_v1));
    return *static_cast<const GE_Input_Table_v1*>(table);
}

} // namespace

TEST(ScriptingAbi_Input, BoundActionIsReadableWithoutPushingAContext)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();

    ASSERT_EQ(input.RegisterAction(kScriptContext, kMoveForward, ActionKind::Button), GE_Result_Ok);
    ASSERT_EQ(input.BindKey(kScriptContext, kMoveForward, Key::W, 1.0f, ModifierFlags::None, ModifierFlags::None), GE_Result_Ok);

    // The binding claims the key, so the chain stops here and nothing downstream
    // sees the press. The action it was claimed for must therefore be live.
    EXPECT_TRUE(sink.OnKey(GameEngine::Input::kKeyCode_W, GameEngine::Input::kKeyActionPress, /*mods=*/0));
    sink.Update(0.016f);

    ActionState state{};
    ASSERT_EQ(input.GetActionState(kMoveForward, &state), GE_Result_Ok);
    EXPECT_TRUE(state.pressed) << "a claimed key must not read as a dead action";
    EXPECT_TRUE(state.justPressed);

    sink.OnKey(GameEngine::Input::kKeyCode_W, GameEngine::Input::kKeyActionRelease, /*mods=*/0);
    sink.Update(0.016f);

    ASSERT_EQ(input.GetActionState(kMoveForward, &state), GE_Result_Ok);
    EXPECT_FALSE(state.pressed);
    EXPECT_TRUE(state.justReleased);
}

// A script reads a pad button's press and release through the same action state a key fills.
TEST(ScriptingAbi_Input, GamepadButtonActionReportsItsPressAndRelease)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();

    ASSERT_EQ(input.RegisterAction(kScriptContext, kJump, ActionKind::Button), GE_Result_Ok);
    ASSERT_EQ(input.BindGamepadButton(kScriptContext, kJump, GamepadButton::A), GE_Result_Ok);
    const float axes[GameEngine::Input::kGamepadAxisCount] = {};
    sink.OnGamepadState(0, axes, GameEngine::Input::kGamepadAxisCount, /*connected=*/true);

    EXPECT_TRUE(sink.OnGamepadButton(0, static_cast<int>(GamepadButton::A), /*down=*/true));
    sink.Update(0.016f);
    ActionState state{};
    ASSERT_EQ(input.GetActionState(kJump, &state), GE_Result_Ok);
    EXPECT_TRUE(state.pressed);
    EXPECT_TRUE(state.justPressed);
    EXPECT_FALSE(state.justReleased);

    sink.OnGamepadButton(0, static_cast<int>(GamepadButton::A), /*down=*/false);
    sink.Update(0.016f);
    ASSERT_EQ(input.GetActionState(kJump, &state), GE_Result_Ok);
    EXPECT_FALSE(state.pressed);
    EXPECT_FALSE(state.justPressed);
    EXPECT_TRUE(state.justReleased);
}

TEST(ScriptingAbi_Input, DisablingTheContextWithdrawsTheClaimAndTheAction)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();

    ASSERT_EQ(input.RegisterAction(kScriptContext, kMoveForward, ActionKind::Button), GE_Result_Ok);
    ASSERT_EQ(input.BindKey(kScriptContext, kMoveForward, Key::W, 1.0f, ModifierFlags::None, ModifierFlags::None), GE_Result_Ok);
    ASSERT_EQ(input.SetContextEnabled(kScriptContext, /*enabled=*/0), GE_Result_Ok);

    // Both answers are judged on the same enabled contexts: a script that switches
    // its context off stops claiming the key and stops reading the action.
    EXPECT_FALSE(sink.OnKey(GameEngine::Input::kKeyCode_W, GameEngine::Input::kKeyActionPress, /*mods=*/0));
    sink.Update(0.016f);

    ActionState state{};
    ASSERT_EQ(input.GetActionState(kMoveForward, &state), GE_Result_Ok);
    EXPECT_FALSE(state.pressed);
}

// A StringId of 0 names no context or action: refused, and nothing is registered under id 0.
TEST(ScriptingAbi_Input, IdZeroIsRefused)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();
    ActionState state{};

    EXPECT_EQ(input.RegisterAction(0, kMoveForward, ActionKind::Button), GE_Result_InvalidArg);
    EXPECT_EQ(input.RegisterAction(kScriptContext, 0, ActionKind::Button), GE_Result_InvalidArg);
    EXPECT_EQ(input.GetActionState(0, &state), GE_Result_InvalidArg);
    EXPECT_EQ(input.PushContext(0), GE_Result_InvalidArg);
}

// The position is always readable — (0,0) before the pointer first reaches the
// window — and the two states say whether it is one to act on, so a script
// neither unwraps a missing value nor mistakes the origin for a real corner.
TEST(ScriptingAbi_Input, PointerStatesSayWhetherThePositionIsOneToActOn)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();

    GameEngine::Mathematics::Vector2 position{-7.0f, -7.0f};
    uint8_t inWindow = 42;
    uint8_t focused = 42;
    ASSERT_EQ(input.GetMousePosition(&position), GE_Result_Ok);
    EXPECT_EQ(position.x, 0.0f);
    EXPECT_EQ(position.y, 0.0f);
    ASSERT_EQ(input.IsPointerInWindow(&inWindow), GE_Result_Ok);
    EXPECT_EQ(inWindow, 0);
    ASSERT_EQ(input.IsWindowFocused(&focused), GE_Result_Ok);
    EXPECT_EQ(focused, 0);

    sink.OnMouseMove({12.0f, 34.0f});
    sink.OnWindowFocus(true);
    ASSERT_EQ(input.GetMousePosition(&position), GE_Result_Ok);
    EXPECT_EQ(position.x, 12.0f);
    EXPECT_EQ(position.y, 34.0f);
    ASSERT_EQ(input.IsPointerInWindow(&inWindow), GE_Result_Ok);
    EXPECT_EQ(inWindow, 1);
    ASSERT_EQ(input.IsWindowFocused(&focused), GE_Result_Ok);
    EXPECT_EQ(focused, 1);

    // Leaving and losing focus clear the states; the last position stands.
    sink.OnMouseLeave();
    sink.OnWindowFocus(false);
    ASSERT_EQ(input.GetMousePosition(&position), GE_Result_Ok);
    EXPECT_EQ(position.x, 12.0f);
    EXPECT_EQ(position.y, 34.0f);
    ASSERT_EQ(input.IsPointerInWindow(&inWindow), GE_Result_Ok);
    EXPECT_EQ(inWindow, 0);
    ASSERT_EQ(input.IsWindowFocused(&focused), GE_Result_Ok);
    EXPECT_EQ(focused, 0);

    EXPECT_EQ(input.IsPointerInWindow(nullptr), GE_Result_InvalidArg);
    EXPECT_EQ(input.IsWindowFocused(nullptr), GE_Result_InvalidArg);
}

// A script asks for the pointer lock, reads Pending until the host grants it, and Locked while the
// host holds it; withdrawing the request reads Unlocked.
TEST(ScriptingAbi_Input, PointerLockFollowsTheScriptsRequestAndTheHostsGrant)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();
    PointerLockState state = PointerLockState::Locked;

    ASSERT_EQ(input.GetPointerLockState(&state), GE_Result_Ok);
    EXPECT_EQ(state, PointerLockState::Unlocked);

    ASSERT_EQ(input.LockPointer(), GE_Result_Ok);
    ASSERT_EQ(input.GetPointerLockState(&state), GE_Result_Ok);
    EXPECT_EQ(state, PointerLockState::Pending);

    static_cast<GameEngine::Input::IRawInputSink&>(sink).OnPointerLock(true);
    ASSERT_EQ(input.GetPointerLockState(&state), GE_Result_Ok);
    EXPECT_EQ(state, PointerLockState::Locked);

    ASSERT_EQ(input.UnlockPointer(), GE_Result_Ok);
    ASSERT_EQ(input.GetPointerLockState(&state), GE_Result_Ok);
    EXPECT_EQ(state, PointerLockState::Unlocked);
}

// A script reads connection, axes, and buttons per pad slot through the generated Input table:
// slot 1 reports its stick and button while slot 0 stays at rest, and out-of-range slots return
// disconnected and zero.
TEST(ScriptingAbi_Input, GamepadPollQueriesReadEachSlotThroughTheGeneratedTable)
{
    GameEngine::Input::InputSystem sink{GameEngine::Input::SinkRole::Gameplay};
    ScopedRuntimeInput scoped(sink);
    const GE_Input_Table_v1& input = InputTable();

    for (const int32_t slot : {-1, 0, 1, GameEngine::Input::kMaxGamepads})
    {
        uint8_t connected = 42;
        float axis = -7.0f;
        uint8_t buttonDown = 42;
        ASSERT_EQ(input.IsGamepadConnected(slot, &connected), GE_Result_Ok);
        ASSERT_EQ(input.GetGamepadAxis(slot, GamepadAxis::LeftX, &axis), GE_Result_Ok);
        ASSERT_EQ(input.IsGamepadButtonDown(slot, GamepadButton::A, &buttonDown), GE_Result_Ok);
        EXPECT_EQ(connected, 0);
        EXPECT_FLOAT_EQ(axis, 0.0f);
        EXPECT_EQ(buttonDown, 0);
    }

    const float restAxes[GameEngine::Input::kGamepadAxisCount] = {};
    float activeAxes[GameEngine::Input::kGamepadAxisCount] = {};
    activeAxes[static_cast<int>(GamepadAxis::LeftX)] = 0.75f;
    activeAxes[static_cast<int>(GamepadAxis::RightTrigger)] = 0.5f;

    sink.OnGamepadState(0, restAxes, GameEngine::Input::kGamepadAxisCount, /*connected=*/true);
    sink.OnGamepadState(1, activeAxes, GameEngine::Input::kGamepadAxisCount, /*connected=*/true);
    // Polling slot 1 button A above claimed it for gameplay, so the press is accepted.
    ASSERT_TRUE(sink.OnGamepadButton(1, static_cast<int>(GamepadButton::A), /*down=*/true));

    uint8_t connected = 0;
    float axis = 0.0f;
    uint8_t buttonDown = 0;
    ASSERT_EQ(input.IsGamepadConnected(0, &connected), GE_Result_Ok);
    EXPECT_EQ(connected, 1);
    ASSERT_EQ(input.IsGamepadConnected(1, &connected), GE_Result_Ok);
    EXPECT_EQ(connected, 1);
    ASSERT_EQ(input.GetGamepadAxis(0, GamepadAxis::LeftX, &axis), GE_Result_Ok);
    EXPECT_FLOAT_EQ(axis, 0.0f);
    ASSERT_EQ(input.GetGamepadAxis(1, GamepadAxis::LeftX, &axis), GE_Result_Ok);
    EXPECT_FLOAT_EQ(axis, 0.75f);
    ASSERT_EQ(input.GetGamepadAxis(1, GamepadAxis::RightTrigger, &axis), GE_Result_Ok);
    EXPECT_FLOAT_EQ(axis, 0.5f);
    ASSERT_EQ(input.IsGamepadButtonDown(0, GamepadButton::A, &buttonDown), GE_Result_Ok);
    EXPECT_EQ(buttonDown, 0);
    ASSERT_EQ(input.IsGamepadButtonDown(1, GamepadButton::A, &buttonDown), GE_Result_Ok);
    EXPECT_EQ(buttonDown, 1);

    EXPECT_EQ(input.IsGamepadConnected(0, nullptr), GE_Result_InvalidArg);
    EXPECT_EQ(input.GetGamepadAxis(0, GamepadAxis::LeftX, nullptr), GE_Result_InvalidArg);
    EXPECT_EQ(input.IsGamepadButtonDown(0, GamepadButton::A, nullptr), GE_Result_InvalidArg);
}

// A binding built from another Input description is refused, never served.
TEST(ScriptingAbi_Input, TableForAnotherHashIsRefused)
{
    const void* table = &kScriptContext;
    uint32_t size = 7;

    EXPECT_EQ(GE_Input_GetInterface(GE_Input_Hash + 1, &table, &size), GE_Result_InvalidArg);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
}
