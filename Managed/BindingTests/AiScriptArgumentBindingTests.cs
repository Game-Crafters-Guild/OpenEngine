using System.Numerics;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using GameEngine.Scripting;
using NUnit.Framework;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// C# conditions and tasks with arguments through the real GameEngine.Native: a program file sets the arguments of
    /// a generated class, its methods read them, the texts of the list reach the registry as written, and the structs of
    /// the C interface have the layout of their C# copies. BindingTestScene (Tests/ScriptBindings) compiles the
    /// programs and runs the AI ticks.
    /// </summary>
    [NonParallelizable]
    public class AiScriptArgumentBindingTests
    {
        private const string kScene = "BindingTestScene";
        private const string kSound = "00112233-4455-6677-8899-aabbccddeeff";
        private const int kMaxArgumentBytes = 64;

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_CompileAiTree([MarshalAs(UnmanagedType.LPUTF8Str)] string text,
            out int program);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AddAiProgramMover(int program, out ulong mover);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_StepAi(int ticks);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_GiveAiParameter(ulong agent, uint parameter, ulong entity);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AiArgumentText([MarshalAs(UnmanagedType.LPUTF8Str)] string name,
            int isTask, uint index, byte[] caption, uint captionCapacity, byte[] unit, uint unitCapacity);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AiArgumentLayout(out uint size, uint[] offsets, uint offsetCount,
            out uint defaultBytes);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AiMaxArgumentBytes(out uint bytes);

        [DllImport(kScene, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_TestScene_AiTaskCallLayout(out uint size, uint[] offsets, uint offsetCount);

        // Trying runs `task`; it moves to Done when the task completes.
        private static string Try(string task) => """
            { "root": { "id": 1, "name": "Root", "children": [
              { "id": 2, "name": "Trying", "tasks": [TASK], "transitions": [ { "to": 3, "on": "completion" } ] },
              { "id": 3, "name": "Done", "tasks": ["BindingTest.Hold"] } ] } }
            """.Replace("TASK", task);

        private static int Compile(string text)
        {
            Assert.That(GE_TestScene_CompileAiTree(text, out int program), Is.EqualTo(0), text);
            return program;
        }

        private static Entity AddMover(int program)
        {
            Assert.That(GE_TestScene_AddAiProgramMover(program, out ulong id), Is.EqualTo(0));
            return Entity.FromBits(id);
        }

        private static void Step(int ticks)
        {
            Assert.That(GE_TestScene_StepAi(ticks), Is.EqualTo(0));
        }

        // The size and the field offsets of the internal C# copy `typeName` of a struct of the C interface.
        private static (int Size, nint[] Offsets) LayoutOf(string typeName, string[] fields)
        {
            Type type = typeof(AiScriptNames).Assembly.GetType(typeName, throwOnError: true)!;
            nint[] offsets = fields.Select(field => Marshal.OffsetOf(type, field)).ToArray();
            return (Marshal.SizeOf(type), offsets);
        }

        /// <summary>A generated condition with one argument of each type gets the values of the program file, and the
        /// defaults of the arguments that the file leaves out (a number and an asset).</summary>
        [Test]
        public void GeneratedConditionGetsTheValuesOfTheFile()
        {
            int program = Compile("""
                { "parameters": [ { "id": 3, "name": "Post" } ],
                  "root": { "id": 1, "name": "Root", "tasks": ["BindingTest.Hold"],
                    "enterIf": { "name": "BindingTest.Cs.EachArgument",
                      "arguments": { "ticks": 7, "offset": [1, 2, 3], "post": { "parameter": 3 } } } } }
                """);
            Entity post = AddMover(Compile(Try("\"BindingTest.Hold\"")));
            Entity mover = AddMover(program);
            Assert.That(GE_TestScene_GiveAiParameter(mover.Bits, 3, post.Bits), Is.EqualTo(0));
            AiGeneratedArguments.EachArgument.Seen.Clear();

            Step(1);

            Assert.That(AiGeneratedArguments.EachArgument.Seen, Is.Not.Empty);
            AiGeneratedArguments.EachArgument.Arguments seen = AiGeneratedArguments.EachArgument.Seen[^1];
            Assert.That(seen.Fraction, Is.EqualTo(0.25f));
            Assert.That(seen.Ticks, Is.EqualTo(7u));
            Assert.That(seen.Offset, Is.EqualTo(new Vector3(1f, 2f, 3f)));
            Assert.That(seen.Sound, Is.EqualTo(AssetGuid.Parse(kSound)));
            Assert.That(seen.Post, Is.EqualTo(post));
        }

        /// <summary>A generated task reads its arguments in Enter, Tick and Exit, and a task whose Tick leaves out the
        /// parameter still runs and completes.</summary>
        [Test]
        public void GeneratedTaskReadsItsArgumentsInEachMethod()
        {
            AiGeneratedArguments.Wait.Calls.Clear();
            AiGeneratedArguments.EnterOnly.Ticks = 0;
            Entity waiting =
                AddMover(Compile(Try("""{ "name": "BindingTest.Cs.ArgumentWait", "arguments": { "ticks": 2 } }""")));
            Entity entering =
                AddMover(Compile(Try("""{ "name": "BindingTest.Cs.ArgumentEnter", "arguments": { "ticks": 2 } }""")));

            Step(6);

            Assert.That(AiGeneratedArguments.Wait.Calls, Does.Contain("enter 2"));
            Assert.That(AiGeneratedArguments.Wait.Calls, Does.Contain("tick 2"));
            Assert.That(AiGeneratedArguments.Wait.Calls, Does.Contain("exit 2"));
            Assert.That(AiGeneratedArguments.Wait.Calls, Has.All.EndsWith(" 2"));
            Assert.That(waiting.Ai.GetActiveState(), Is.EqualTo("Done"));
            Assert.That(AiGeneratedArguments.EnterOnly.Ticks, Is.GreaterThan(0));
            Assert.That(entering.Ai.GetActiveState(), Is.EqualTo("Done"));
        }

        /// <summary>A caption and a unit with letters outside ASCII reach the registry as the class writes
        /// them.</summary>
        [Test]
        public void CaptionAndUnitReachTheRegistryAsWritten()
        {
            byte[] caption = new byte[128];
            byte[] unit = new byte[128];

            Assert.That(GE_TestScene_AiArgumentText("BindingTest.Cs.ArgumentWait", 1, 0, caption, 128, unit, 128),
                Is.EqualTo(0));

            Assert.That(TextOf(caption), Is.EqualTo("Zeit für die Wache"));
            Assert.That(TextOf(unit), Is.EqualTo("секунды"));
        }

        // The NUL-terminated UTF-8 text at the front of `bytes`.
        private static string TextOf(byte[] bytes) => Encoding.UTF8.GetString(bytes, 0, Array.IndexOf(bytes, (byte)0));

        /// <summary>The C# AiArgumentNative has the size, the field offsets and the default bytes of GE_AI_Argument of
        /// the C interface.</summary>
        [Test]
        public void ArgumentHasTheLayoutOfTheCInterface()
        {
            string[] fields = { "Name", "NameLength", "Type", "Caption", "CaptionLength", "HasDefault", "Unit",
                "UnitLength", "Default" };
            uint[] offsets = new uint[fields.Length];
            Assert.That(
                GE_TestScene_AiArgumentLayout(out uint size, offsets, (uint)fields.Length, out uint defaultBytes),
                Is.EqualTo(0));

            (int managedSize, nint[] managedOffsets) = LayoutOf("GameEngine.Scripting.AiArgumentNative", fields);
            Assert.That(managedSize, Is.EqualTo((int)size));
            for (int index = 0; index < fields.Length; index++)
                Assert.That(managedOffsets[index], Is.EqualTo((nint)offsets[index]), fields[index]);
            FieldInfo maxDefault = typeof(AiScriptNames).Assembly.GetType("GameEngine.Scripting.AiArgumentNative")!
                .GetField("MaxDefaultBytes")!;
            Assert.That((int)maxDefault.GetValue(null)!, Is.EqualTo((int)defaultBytes));
        }

        // What each read of the struct of another size gave: true when it was refused.
        private static readonly List<bool> s_WrongReadsRefused = new();
        private static bool s_WrongReaderRegistered;

        // A Tick that reads its arguments as a struct of another size than the registration's.
        private static void TickWrongSize(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                try
                {
                    // The registration's struct is one uint of 4 bytes.
                    _ = calls.Arguments<ulong>(index);
                    s_WrongReadsRefused.Add(false);
                }
                catch (InvalidOperationException)
                {
                    s_WrongReadsRefused.Add(true);
                }
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }

        /// <summary>A task read of a struct whose size is not the size of the registration throws.</summary>
        [Test]
        public void TaskReadOfAStructOfAnotherSizeIsRefused()
        {
            if (!s_WrongReaderRegistered)
            {
                s_WrongReaderRegistered = true;
                AiScriptNames.RegisterTask(typeof(AiScriptArgumentBindingTests), "BindingTest.Cs.WrongSize", 0,
                    new[] { AiArgumentType.WholeNumber }, new[] { new AiArgumentAttribute("ticks") { Default = 3u } },
                    sizeof(uint), null, TickWrongSize, null);
            }
            s_WrongReadsRefused.Clear();
            AddMover(Compile(Try("\"BindingTest.Cs.WrongSize\"")));

            Step(1);

            Assert.That(s_WrongReadsRefused, Is.Not.Empty);
            Assert.That(s_WrongReadsRefused, Has.All.True);
        }

        /// <summary>A task registered by hand with an arguments struct over the bound is refused, and the report ends
        /// with the fix.</summary>
        [Test]
        public void TaskWithAStructOverTheBoundIsRefusedWithTheFix()
        {
            // One number more than the 64 bytes of the bound hold.
            const int kCount = kMaxArgumentBytes / sizeof(float) + 1;
            var types = new AiArgumentType[kCount];
            var arguments = new AiArgumentAttribute[kCount];
            for (int index = 0; index < kCount; index++)
            {
                types[index] = AiArgumentType.Number;
                arguments[index] = new AiArgumentAttribute("value" + index) { Default = 0.0f };
            }
            TextWriter console = Console.Out;
            var report = new StringWriter();
            Console.SetOut(report);
            try
            {
                AiScriptNames.RegisterTask(typeof(AiScriptArgumentBindingTests), "BindingTest.Cs.Oversized", 0, types,
                    arguments, kCount * sizeof(float), null, TickWrongSize, null);
            }
            finally
            {
                Console.SetOut(console);
            }

            string text = report.ToString();
            Assert.That(text, Does.Contain($"its arguments struct is {kCount * sizeof(float)} bytes, and the " +
                                           $"arguments of a task or a condition take {kMaxArgumentBytes} bytes at " +
                                           "most. Use fewer arguments."));
            Assert.That(text, Does.Not.Contain("code generator"));
        }

        /// <summary>The C# side holds the bound of the engine's registry on an arguments struct.</summary>
        [Test]
        public void MaxArgumentBytesIsTheBoundOfTheRegistry()
        {
            Assert.That(GE_TestScene_AiMaxArgumentBytes(out uint bytes), Is.EqualTo(0));

            FieldInfo max = typeof(AiScriptNames).Assembly.GetType("GameEngine.Scripting.AiArgumentNative")!
                .GetField("MaxArgumentBytes")!;
            Assert.That((int)max.GetValue(null)!, Is.EqualTo((int)bytes));
        }

        /// <summary>The C# AiTaskCallNative has the size and the field offsets of GE_AI_TaskCall of the C
        /// interface.</summary>
        [Test]
        public void TaskCallHasTheLayoutOfTheCInterface()
        {
            string[] fields = { "Agents", "Memory", "Reasons", "Results", "EventRooms", "RoomOf", "Events",
                "OrderRooms", "Orders", "Arguments", "EventCapacity", "EventCount", "OrderCapacity", "OrderCount",
                "Count", "MemoryCells", "Tick", "ArgumentBytes" };
            uint[] offsets = new uint[fields.Length];
            Assert.That(GE_TestScene_AiTaskCallLayout(out uint size, offsets, (uint)fields.Length), Is.EqualTo(0));

            (int managedSize, nint[] managedOffsets) = LayoutOf("GameEngine.Scripting.AiTaskCallNative", fields);
            Assert.That(managedSize, Is.EqualTo((int)size));
            for (int index = 0; index < fields.Length; index++)
                Assert.That(managedOffsets[index], Is.EqualTo((nint)offsets[index]), fields[index]);
        }
    }
}
