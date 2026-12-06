using System.Numerics;
using System.Runtime.InteropServices;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The generated Input class through the real GameEngine.Native: the table binds for the committed hash and every
    /// crossing shape reaches its thunk. With no runtime input a query answers its default, and with the test input
    /// system the pad queries answer the injected state.
    /// </summary>
    [NonParallelizable]
    public class InputBindingTests
    {
        private const string kScene = "BindingTestScene";
        // Slot count from Input/GamepadCodes.h.
        private const int kMaxGamepads = 4;

        private static readonly StringId Gameplay = StringId.Of("Gameplay");
        private static readonly StringId Jump = StringId.Of("Gameplay.Jump");

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_OpenInput();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_CloseInput();

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_SetGamepadState(int gamepadIndex, float[] axes, int axisCount, int connected);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_SetGamepadButton(int gamepadIndex, int button, int down);

        /// <summary>The queries answer their defaults.</summary>
        [Test]
        public void QueriesAnswerTheirDefaultsWithNoInputSystem()
        {
            Assert.That(Input.IsKeyDown(Key.W), Is.False);
            Assert.That(Input.WasMouseButtonPressed(MouseButton.Left), Is.False);
            Assert.That(Input.GetMouseDelta(), Is.EqualTo(Vector2.Zero));
            Assert.That(Input.GetPlaySurfaceSize(), Is.EqualTo(Vector2.Zero));
            Assert.That(Input.GetPointerLockState(), Is.EqualTo(PointerLockState.Unlocked));
            Assert.That(Input.GetGamepadRuntimeState(), Is.EqualTo(GamepadRuntimeState.Starting));
            Assert.That(Input.IsGamepadConnected(0), Is.False);
            Assert.That(Input.GetGamepadAxis(0, GamepadAxis.LeftX), Is.Zero);
            Assert.That(Input.IsGamepadButtonDown(0, GamepadButton.A), Is.False);
            ActionState state = Input.GetActionState(Jump);
            Assert.That(state.Pressed || state.JustPressed || state.JustReleased, Is.False);
            Assert.That(state.Value, Is.Zero);
        }

        /// <summary>Per-slot gamepad queries return false and zero when disconnected or out of range, and return the
        /// injected stick and button state for the active slot while slot 0 stays at rest.</summary>
        [Test]
        public void GamepadPollQueriesReadEachSlotAndGuardOutOfRangeIndices()
        {
            // Ensure the standalone engine is running before attaching the test input system.
            Assert.That(Input.IsGamepadConnected(0), Is.False);
            Assert.That(GE_TestScene_OpenInput(), Is.EqualTo(0));
            try
            {
                foreach (int slot in new[] { -1, 0, 1, kMaxGamepads })
                {
                    Assert.That(Input.IsGamepadConnected(slot), Is.False);
                    Assert.That(Input.GetGamepadAxis(slot, GamepadAxis.LeftX), Is.Zero);
                    Assert.That(Input.IsGamepadButtonDown(slot, GamepadButton.A), Is.False);
                }

                int axisCount = Enum.GetValues<GamepadAxis>().Length;
                float[] restAxes = new float[axisCount];
                float[] activeAxes = new float[axisCount];
                activeAxes[(int)GamepadAxis.LeftX] = 0.75f;
                activeAxes[(int)GamepadAxis.RightTrigger] = 0.5f;

                Assert.That(GE_TestScene_SetGamepadState(0, restAxes, axisCount, 1), Is.EqualTo(0));
                Assert.That(GE_TestScene_SetGamepadState(1, activeAxes, axisCount, 1), Is.EqualTo(0));
                Assert.That(GE_TestScene_SetGamepadButton(1, (int)GamepadButton.A, 1), Is.EqualTo(0));

                Assert.That(Input.IsGamepadConnected(0), Is.True);
                Assert.That(Input.IsGamepadConnected(1), Is.True);
                Assert.That(Input.IsGamepadConnected(2), Is.False);
                Assert.That(Input.GetGamepadAxis(0, GamepadAxis.LeftX), Is.Zero);
                Assert.That(Input.GetGamepadAxis(1, GamepadAxis.LeftX), Is.EqualTo(0.75f));
                Assert.That(Input.GetGamepadAxis(1, GamepadAxis.RightTrigger), Is.EqualTo(0.5f));
                Assert.That(Input.IsGamepadButtonDown(0, GamepadButton.A), Is.False);
                Assert.That(Input.IsGamepadButtonDown(1, GamepadButton.A), Is.True);
                Assert.That(Input.IsGamepadButtonDown(1, GamepadButton.B), Is.False);

                Assert.That(GE_TestScene_SetGamepadButton(1, (int)GamepadButton.A, 0), Is.EqualTo(0));
                Assert.That(Input.IsGamepadButtonDown(1, GamepadButton.A), Is.False);

                Assert.That(GE_TestScene_SetGamepadState(1, restAxes, axisCount, 0), Is.EqualTo(0));
                Assert.That(Input.IsGamepadConnected(1), Is.False);
                Assert.That(Input.GetGamepadAxis(1, GamepadAxis.LeftX), Is.Zero);
                Assert.That(Input.IsGamepadConnected(0), Is.True);
            }
            finally
            {
                Assert.That(GE_TestScene_CloseInput(), Is.EqualTo(0));
            }
        }

        /// <summary>The requests, the typed bindings among them, cross and do nothing.</summary>
        [Test]
        public void RequestsCrossAndDoNothingWithNoInputSystem()
        {
            Assert.DoesNotThrow(() =>
            {
                Input.RegisterAction(Gameplay, Jump, ActionKind.Button);
                Input.BindKey(Gameplay, Jump, Key.Space, forbiddenMods: ModifierFlags.Control | ModifierFlags.Alt);
                Input.BindKey(Gameplay, Jump, Key.A, -1f);
                Input.BindMouseButton(Gameplay, Jump, MouseButton.Back, 0.5f);
                Input.BindMouseAxis(Gameplay, Jump, MouseAxis.ScrollY, 0.5f);
                Input.BindGamepadButton(Gameplay, Jump, GamepadButton.A);
                Input.BindGamepadAxis(Gameplay, Jump, GamepadAxis.RightTrigger);
                Input.LockPointer();
                Input.UnlockPointer();
            });
        }

        /// <summary>An id of 0 throws ArgumentException with the text of the thunk the call reached.</summary>
        [TestCase("Input.GetActionState")]
        [TestCase("Input.RegisterAction")]
        [TestCase("Input.BindKey")]
        [TestCase("Input.PushContext")]
        public void IdZeroIsRefusedByTheThunkOfTheCall(string function)
        {
            StringId none = new StringId(0);
            TestDelegate call = function switch
            {
                "Input.GetActionState" => () => Input.GetActionState(none),
                "Input.RegisterAction" => () => Input.RegisterAction(none, Jump, ActionKind.Button),
                "Input.BindKey" => () => Input.BindKey(none, Jump, Key.Space),
                _ => () => Input.PushContext(none),
            };

            ArgumentException? error = Assert.Throws<ArgumentException>(call);

            Assert.That(error!.Message, Does.StartWith(function + ": `"));
            Assert.That(error.Message, Does.Contain("is 0, which names no id"));
        }
    }
}
