using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using GameEngine.Scripting;

namespace GameEngine.AiBenchmark
{
    /// <summary>
    /// The managed twin of the benchmark's native twin input, and of its native order task and command. Each registers
    /// through <see cref="AiScriptNames"/> with the batch that the generated code of its kind of class makes, so the
    /// benchmark calls it on the path of a game's C# input, task or command: the registry, the trampoline, the slot
    /// lookup, the batch and the method for each row.
    /// </summary>
    public static class ManagedTwin
    {
        /// <summary>The name the benchmark's program reads.</summary>
        public const string Name = "Bench.ManagedTwin";

        /// <summary>The task that gives one order at each tick.</summary>
        public const string OrderTaskName = "Bench.ManagedOrder";

        /// <summary>The command of the order, which counts it.</summary>
        public const string OrderCommandName = "Bench.ManagedCommand";

        /// <summary>The task with no arguments of the argument rows.</summary>
        public const string PlainTaskName = "Bench.ManagedPlain";

        /// <summary>The task with an arguments struct of 64 bytes of the argument rows.</summary>
        public const string ArgumentsTaskName = "Bench.ManagedArguments";

        // The arguments struct of the argument rows: 16 numbers, the largest struct that a task takes.
        [InlineArray(16)]
        private struct SixteenNumbers
        {
            private float m_First;
        }

        // The sum of the first argument that the argument task read.
        private static float s_ArgumentSum;

        // The orders that the command counted.
        private static ulong s_Orders;

        /// <summary>The value of one entity: its index times a quarter plus its version, as the native twin.</summary>
        public static float Read(Entity agent)
        {
            ulong bits = Unsafe.As<Entity, ulong>(ref Unsafe.AsRef(in agent));
            return (uint)bits * 0.25f + (uint)(bits >> 32);
        }

        /// <summary>Registers the twin in the engine's AI registry; the benchmark calls it once. Returns 0.</summary>
        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        public static int Register()
        {
            AiScriptNames.RegisterInput(typeof(ManagedTwin), Name, "", "", ReadBatch);
            AiScriptNames.RegisterTask(typeof(ManagedTwin), OrderTaskName, 0,
                Array.Empty<AiArgumentType>(), Array.Empty<AiArgumentAttribute>(), 0, null, GiveOrderBatch, null);
            AiScriptNames.RegisterCommand(typeof(ManagedTwin), OrderCommandName, null, 0, CountOrderBatch);
            AiScriptNames.RegisterTask(typeof(ManagedTwin), PlainTaskName, 0, Array.Empty<AiArgumentType>(),
                Array.Empty<AiArgumentAttribute>(), 0, null, PlainBatch, null);
            var types = new AiArgumentType[16];
            var arguments = new AiArgumentAttribute[16];
            for (int index = 0; index < arguments.Length; index++)
            {
                types[index] = AiArgumentType.Number;
                arguments[index] = new AiArgumentAttribute("n" + index) { Default = 1f };
            }
            AiScriptNames.RegisterTask(typeof(ManagedTwin), ArgumentsTaskName, 0, types, arguments,
                Unsafe.SizeOf<SixteenNumbers>(), null, ArgumentsBatch, null);
            return 0;
        }

        // The batch of a task's Tick with no arguments: Running for each call.
        private static void PlainBatch(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
                calls.SetResult(index, AiTaskStatus.Running);
        }

        // The batch of a task's Tick that reads its arguments struct: the first number for each call, and Running.
        private static void ArgumentsBatch(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                s_ArgumentSum += calls.Arguments<SixteenNumbers>(index)[0];
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }

        // The batch of a task's Tick that the generated code makes: one order for each call, and Running.
        private static void GiveOrderBatch(AiTaskCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                calls.Context(index).IssueCommand(OrderCommandName);
                calls.SetResult(index, AiTaskStatus.Running);
            }
        }

        // The batch of a command's Apply that the generated code makes: the test of the agent, then the count.
        private static void CountOrderBatch(AiCommandCalls calls)
        {
            for (int index = 0; index < calls.Count; index++)
            {
                if (calls.IsAgentAlive(index))
                    s_Orders++;
            }
        }

        // The batch that the generated code makes: Read for each entity, 0 and the report for an entity that throws.
        private static void ReadBatch(ReadOnlySpan<Entity> agents, Span<float> values)
        {
            for (int index = 0; index < agents.Length; index++)
            {
                try
                {
                    values[index] = Read(agents[index]);
                }
                catch (Exception exception)
                {
                    values[index] = 0f;
                    AiScriptNames.ReportException(typeof(ManagedTwin), "input", Name, exception);
                }
            }
        }
    }
}
