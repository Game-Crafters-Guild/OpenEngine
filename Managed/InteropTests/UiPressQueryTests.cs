using System.Numerics;
using System.Runtime.InteropServices;
using NUnit.Framework;
using GameEngine.Scripting;

namespace GameEngine.ManagedInteropTests
{
    /// <summary>
    /// <see cref="Ui.TakesPointerPressAt"/> over the native shim's double of its export
    /// (Tests/NativeShim/GameEngineNativeShimUi.cpp): the position crosses unchanged, and each answer of the
    /// export becomes the right result and receiver. Where a press really goes is pinned in UITests against
    /// the real tree (PointerPressQueryTests, GameUIPointerPressQueryTests).
    /// </summary>
    public class UiPressQueryTests
    {
        private const string kLib = "GameEngine.Native";

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestUI_AddElement(
            [MarshalAs(UnmanagedType.LPUTF8Str)] string elementId,
            [MarshalAs(UnmanagedType.LPUTF8Str)] string tagLower, out ulong outInstanceId);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestUI_SetPressAnswer(int taken, ulong receiverInstanceId);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestUI_GetLastPressPoint(out float outX, out float outY);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestUI_Reset();

        /// <summary>Each test seeds its own answer, so the double starts empty.</summary>
        [SetUp]
        public void Reset() => Assert.That(GE_TestUI_Reset(), Is.EqualTo(0));

        /// <summary>An element that receives the press comes back as the wrapper FindElement returns.</summary>
        [Test]
        public void APressThatAnElementTakesGivesThatElementsWrapper()
        {
            Assert.That(GE_TestUI_AddElement("fire", "button", out ulong buttonId), Is.EqualTo(0));
            Ui.Element? button = Ui.FindElement("fire");
            Assert.That(button, Is.Not.Null);
            Assert.That(GE_TestUI_SetPressAnswer(1, buttonId), Is.EqualTo(0));

            Assert.That(Ui.TakesPointerPressAt(new Vector2(12.5f, 40.25f), out Ui.Element? receiver), Is.True);
            Assert.That(receiver, Is.SameAs(button), "the receiver is the wrapper FindElement returns");
            Assert.That(GE_TestUI_GetLastPressPoint(out float x, out float y), Is.EqualTo(0));
            Assert.That(x, Is.EqualTo(12.5f), "the position crosses as it is, in the mouse's units");
            Assert.That(y, Is.EqualTo(40.25f));
        }

        /// <summary>A press that an open popup takes is taken, with no receiving element.</summary>
        [Test]
        public void APressThatAPopupTakesIsTakenWithNoReceiver()
        {
            Assert.That(GE_TestUI_SetPressAnswer(1, 0), Is.EqualTo(0));

            Assert.That(Ui.TakesPointerPressAt(new Vector2(3f, 4f), out Ui.Element? receiver), Is.True);
            Assert.That(receiver, Is.Null);
        }

        /// <summary>A press that goes past the game UI is not taken.</summary>
        [Test]
        public void APressThatPassesTheUiByIsNotTaken()
        {
            Assert.That(GE_TestUI_SetPressAnswer(0, 0), Is.EqualTo(0));

            Assert.That(Ui.TakesPointerPressAt(new Vector2(3f, 4f), out Ui.Element? receiver), Is.False);
            Assert.That(receiver, Is.Null);
        }

        /// <summary>A position that is not a number is not taken, whatever the export would answer.</summary>
        [Test]
        public void APositionThatIsNotANumberIsNotTaken()
        {
            Assert.That(GE_TestUI_AddElement("fire", "button", out ulong buttonId), Is.EqualTo(0));
            Assert.That(GE_TestUI_SetPressAnswer(1, buttonId), Is.EqualTo(0));

            Assert.That(Ui.TakesPointerPressAt(new Vector2(float.NaN, 4f), out Ui.Element? receiver), Is.False);
            Assert.That(receiver, Is.Null);
        }
    }
}
