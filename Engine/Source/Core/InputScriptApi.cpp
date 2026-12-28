#include "Input/InputScriptApi.h"

#include "Core/Engine.h"
#include "Input/InputSystem.h"

namespace GameEngine::Input::Script
{

namespace
{

// The input system that the game reads. Null when the program has none.
InputSystem* GameInput()
{
    return EngineCore::GetInstance().GetRuntimeInput();
}

} // namespace

bool IsKeyDown(Key key)
{
    InputSystem* input = GameInput();
    return input && input->IsKeyDown(static_cast<int>(key));
}

bool WasKeyPressed(Key key)
{
    InputSystem* input = GameInput();
    return input && input->WasKeyPressed(static_cast<int>(key));
}

bool WasKeyReleased(Key key)
{
    InputSystem* input = GameInput();
    return input && input->WasKeyReleased(static_cast<int>(key));
}

Mathematics::Vector2 GetMousePosition()
{
    InputSystem* input = GameInput();
    return input ? input->GetMousePosition() : Mathematics::Vector2();
}

Mathematics::Vector2 GetPlaySurfaceSize()
{
    InputSystem* input = GameInput();
    return input ? input->GetPlaySurfaceSize() : Mathematics::Vector2();
}

bool IsPointerInWindow()
{
    InputSystem* input = GameInput();
    return input && input->IsPointerInWindow();
}

bool IsWindowFocused()
{
    InputSystem* input = GameInput();
    return input && input->IsWindowFocused();
}

bool IsMouseButtonDown(MouseButton button)
{
    InputSystem* input = GameInput();
    return input && input->IsMouseButtonDown(static_cast<int>(button));
}

bool WasMouseButtonPressed(MouseButton button)
{
    InputSystem* input = GameInput();
    return input && input->WasMouseButtonPressed(static_cast<int>(button));
}

bool WasMouseButtonReleased(MouseButton button)
{
    InputSystem* input = GameInput();
    return input && input->WasMouseButtonReleased(static_cast<int>(button));
}

Mathematics::Vector2 GetMouseDelta()
{
    InputSystem* input = GameInput();
    return input ? input->GetMouseDelta() : Mathematics::Vector2();
}

void LockPointer()
{
    if (InputSystem* input = GameInput())
        input->LockPointer();
}

void UnlockPointer()
{
    if (InputSystem* input = GameInput())
        input->UnlockPointer();
}

PointerLockState GetPointerLockState()
{
    InputSystem* input = GameInput();
    return input ? input->GetPointerLockState() : PointerLockState::Unlocked;
}

bool IsGamepadConnected(std::int32_t gamepadIndex)
{
    InputSystem* input = GameInput();
    return input && input->IsGamepadConnected(gamepadIndex);
}

float GetGamepadAxis(std::int32_t gamepadIndex, GamepadAxis axis)
{
    InputSystem* input = GameInput();
    return input ? input->GetGamepadAxis(gamepadIndex, axis) : 0.0f;
}

bool IsGamepadButtonDown(std::int32_t gamepadIndex, GamepadButton button)
{
    InputSystem* input = GameInput();
    return input && input->IsGamepadButtonDown(gamepadIndex, button);
}

GamepadRuntimeState GetGamepadRuntimeState()
{
    InputSystem* input = GameInput();
    return input ? input->GetGamepadRuntimeState() : GamepadRuntimeState::Starting;
}

ActionState GetActionState(StringId action)
{
    InputSystem* input = GameInput();
    return input ? input->GetActionState(action) : ActionState();
}

void RegisterAction(StringId context, StringId action, ActionKind kind)
{
    ActionDesc desc{};
    desc.id = action;
    desc.isAxis = kind == ActionKind::Axis;
    if (InputSystem* input = GameInput())
        input->RegisterAction(context, desc);
}

void RemoveAction(StringId context, StringId action)
{
    if (InputSystem* input = GameInput())
        input->RemoveAction(context, action);
}

void ClearBindings(StringId context, StringId action)
{
    if (InputSystem* input = GameInput())
        input->ClearBindings(context, action);
}

namespace
{

void BindCode(StringId context, StringId action, DeviceType device, int code, float scale, ModifierFlags requiredMods,
              ModifierFlags forbiddenMods)
{
    ActionBinding binding;
    binding.device = device;
    binding.code = code;
    binding.scale = scale;
    binding.requiredMods = requiredMods;
    binding.forbiddenMods = forbiddenMods;
    if (InputSystem* input = GameInput())
        input->BindKey(context, action, binding);
}

} // namespace

void BindKey(StringId context, StringId action, Key key, float scale, ModifierFlags requiredMods,
             ModifierFlags forbiddenMods)
{
    BindCode(context, action, DeviceType::Keyboard, static_cast<int>(key), scale, requiredMods, forbiddenMods);
}

void BindMouseButton(StringId context, StringId action, MouseButton button, float scale, ModifierFlags requiredMods,
                     ModifierFlags forbiddenMods)
{
    BindCode(context, action, DeviceType::Mouse, static_cast<int>(button), scale, requiredMods, forbiddenMods);
}

void BindMouseAxis(StringId context, StringId action, MouseAxis axis, float scale)
{
    BindCode(context, action, DeviceType::Mouse, static_cast<int>(axis), scale, ModifierFlags::None,
             ModifierFlags::None);
}

void BindGamepadButton(StringId context, StringId action, GamepadButton button)
{
    BindCode(context, action, DeviceType::Gamepad, static_cast<int>(button), 1.0f, ModifierFlags::None,
             ModifierFlags::None);
}

void BindGamepadAxis(StringId context, StringId action, GamepadAxis axis, float scale)
{
    BindCode(context, action, DeviceType::Gamepad, static_cast<int>(axis), scale, ModifierFlags::None,
             ModifierFlags::None);
}

void PushContext(StringId context)
{
    if (InputSystem* input = GameInput())
        input->PushContext(context);
}

void PopContext(StringId context)
{
    if (InputSystem* input = GameInput())
        input->PopContext(context);
}

void SetContextEnabled(StringId context, bool enabled)
{
    if (InputSystem* input = GameInput())
        input->SetContextEnabled(context, enabled);
}

} // namespace GameEngine::Input::Script
