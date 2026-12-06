using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Threading;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Registers the AI inputs, conditions, tasks, events and commands of C# classes in the engine's AI registry. The
    /// code that the engine generates for <see cref="AiInputAttribute"/>, <see cref="AiConditionAttribute"/>,
    /// <see cref="AiTaskAttribute"/>, <see cref="AiEventAttribute"/> and <see cref="AiCommandAttribute"/> classes calls
    /// it when their assembly loads; game code does not call it.
    /// </summary>
    /// <remarks>
    /// Each load of a script assembly registers its names as one load of the engine (GE_AI_OpenScriptNames). When the
    /// load context of the assembly unloads, the load closes: the engine removes each name that the new code of a hot
    /// reload did not register again, and keeps each name that it did. The engine calls a C# input or condition
    /// through one function of this class for all due AI entities of a program, and a method of a C# task for all its
    /// rows of an AI tick, on the main thread, while the world refuses each structural change. It calls the Apply of a
    /// C# command for all its orders of an AI tick, on the main thread, with no such refusal.
    /// </remarks>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public static class AiScriptNames
    {
        private const string kLib = "GameEngine.Native";
        private const string kChannel = "AI";

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe int GE_AI_OpenScriptNames(byte* assembly, uint assemblyLength, out ulong load);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern int GE_AI_CloseScriptNames(ulong load);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe int GE_AI_RegisterScriptInput(ulong load, byte* name, uint nameLength,
            byte* caption, uint captionLength, byte* unit, uint unitLength,
            delegate* unmanaged[Cdecl]<ulong, Entity*, uint, float*, void> function, ulong context);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe int GE_AI_RegisterScriptCondition(ulong load, byte* name, uint nameLength,
            AiArgumentNative* arguments, uint argumentCount, uint argumentBytes,
            delegate* unmanaged[Cdecl]<ulong, Entity*, uint, byte*, uint, byte*, void> function, ulong context);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe int GE_AI_RegisterScriptEvent(ulong load, byte* name, uint nameLength);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe int GE_AI_RegisterScriptTask(ulong load, byte* name, uint nameLength,
            uint memoryCells, AiArgumentNative* arguments, uint argumentCount, uint argumentBytes,
            delegate* unmanaged[Cdecl]<ulong, AiTaskCallNative*, void> enter,
            delegate* unmanaged[Cdecl]<ulong, AiTaskCallNative*, void> tick,
            delegate* unmanaged[Cdecl]<ulong, AiTaskCallNative*, void> exit, ulong context);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe ushort GE_AI_FindScriptEvent(byte* name, uint nameLength);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe int GE_AI_RegisterScriptCommand(ulong load, byte* name, uint nameLength,
            byte* dataName, uint dataNameLength, uint dataSize, uint dataKind,
            delegate* unmanaged[Cdecl]<ulong, AiCommandCallNative*, void> function, ulong context);

        [DllImport(kLib, CallingConvention = CallingConvention.Cdecl)]
        private static extern unsafe ushort GE_AI_FindScriptCommand(byte* name, uint nameLength,
            out CommandDataKind dataKind, out ulong context);

        // The id of an event type or a command that no loaded code registers.
        private const ushort kNoEventType = 0xFFFF;
        private const ushort kNoCommand = 0xFFFF;

        // The kinds of the data of a command: GE_AI_CommandDataKind.
        private enum CommandDataKind : uint
        {
            None = 0,
            OrderData = 1,
            Struct = 2,
        }

        // One registered input, condition, task or command: the batch the engine calls through its slot. For a task,
        // Batch is the batch of its Tick; for a command, DataType is the struct of its Apply, null for no data. For a
        // condition, ArgumentBytes is the size of its arguments struct.
        private sealed class Binding
        {
            public Binding(Delegate batch, Type owner, string kind, string name)
            {
                Batch = batch;
                Owner = owner;
                Kind = kind;
                Name = name;
            }

            public Delegate Batch { get; }
            public Type Owner { get; }
            public string Kind { get; }
            public string Name { get; }
            public AiTaskBatch? Enter { get; init; }
            public AiTaskBatch? Exit { get; init; }
            public Type? DataType { get; init; }
            public int ArgumentBytes { get; init; }
        }

        // A command name that a task gave: its id and the struct of its data (null for no data).
        private sealed class KeptCommand
        {
            public KeptCommand(ushort id, Type? dataType)
            {
                Id = id;
                DataType = dataType;
            }

            public ushort Id { get; }
            public Type? DataType { get; }
        }

        // The engine's load of one script assembly, and the slots of its inputs and conditions.
        private sealed class Load
        {
            public Load(Assembly assembly, AssemblyLoadContext? context, ulong id)
            {
                Assembly = assembly;
                Context = context;
                Id = id;
            }

            public Assembly Assembly { get; }
            public AssemblyLoadContext? Context { get; }
            public ulong Id { get; }
            public List<int> Slots { get; } = new();
        }

        private static readonly object s_Lock = new();
        // The engine passes the slot back as the context of each call. A slot is never used again, so a call that
        // names the slot of unloaded code finds null. Published whole, so the calls read it with no lock.
        private static Binding?[] s_Bindings = Array.Empty<Binding?>();
        private static readonly List<Load> s_Loads = new();
        // The collectible contexts whose Unloading closes their loads. Weak, so the table never keeps a context.
        private static readonly ConditionalWeakTable<AssemblyLoadContext, object> s_HookedContexts = new();
        // "<class>|<name>" of each name whose exception was reported; an unload empties it, so new code reports again.
        private static readonly HashSet<string> s_Reported = new();
        // The id of each event name that a task posted. An unload empties it, so a name whose code unloaded is looked
        // up again. Main thread only, as the task batches.
        private static readonly Dictionary<string, ushort> s_EventTypes = new(StringComparer.Ordinal);
        // The names that no loaded code registered at the AI tick s_MissTick; a post refuses them until the next tick.
        private static readonly HashSet<string> s_EventMisses = new(StringComparer.Ordinal);
        private static uint s_MissTick;
        // The id and the data of each command name that a task gave. An unload and each command registration that the
        // engine accepts empty it, because either can change the data struct of a command. Main thread only, as the
        // task batches.
        private static readonly Dictionary<string, KeptCommand> s_Commands = new(StringComparer.Ordinal);
        // The command names that no loaded code provided at the AI tick s_CommandMissTick.
        private static readonly HashSet<string> s_CommandMisses = new(StringComparer.Ordinal);
        private static uint s_CommandMissTick;

        /// <summary>Registers the input <paramref name="name"/> of the class <paramref name="owner"/>.</summary>
        public static unsafe void RegisterInput(Type owner, string name, string caption, string unit, AiInputBatch batch)
        {
            lock (s_Lock)
            {
                ulong load = LoadOf(owner);
                int slot = AddBinding(new Binding(batch, owner, "input", name), load);
                byte[] nameBytes = Encoding.UTF8.GetBytes(name);
                byte[] captionBytes = Encoding.UTF8.GetBytes(caption);
                byte[] unitBytes = Encoding.UTF8.GetBytes(unit);
                int result;
                fixed (byte* namePointer = nameBytes)
                fixed (byte* captionPointer = captionBytes)
                fixed (byte* unitPointer = unitBytes)
                {
                    result = GE_AI_RegisterScriptInput(load, namePointer, (uint)nameBytes.Length, captionPointer,
                        (uint)captionBytes.Length, unitPointer, (uint)unitBytes.Length, &ReadInput, (ulong)slot);
                }
                ReportRefusal(result, "input", name, owner);
            }
        }

        /// <summary>
        /// Registers the condition <paramref name="name"/> of the class <paramref name="owner"/>, with the arguments
        /// <paramref name="arguments"/> of the types <paramref name="argumentTypes"/>, in the order of the fields of
        /// its arguments struct of <paramref name="argumentBytes"/> bytes (empty and 0 for no arguments).
        /// </summary>
        public static unsafe void RegisterCondition(Type owner, string name, AiArgumentType[] argumentTypes,
            AiArgumentAttribute[] arguments, int argumentBytes, AiConditionBatch batch)
        {
            lock (s_Lock)
            {
                AiArgumentNativeList? list =
                    AiArgumentNativeList.Make(argumentTypes, arguments, argumentBytes, out string refusal);
                if (list == null)
                {
                    ReportArgumentRefusal("condition", name, owner, refusal);
                    return;
                }
                ulong load = LoadOf(owner);
                int slot = AddBinding(new Binding(batch, owner, "condition", name) { ArgumentBytes = argumentBytes },
                    load);
                byte[] nameBytes = Encoding.UTF8.GetBytes(name);
                int result;
                fixed (byte* namePointer = nameBytes)
                fixed (byte* texts = list.Texts)
                fixed (AiArgumentNative* natives = list.Arguments)
                {
                    list.PointAt(texts);
                    result = GE_AI_RegisterScriptCondition(load, namePointer, (uint)nameBytes.Length, natives,
                        (uint)list.Arguments.Length, (uint)argumentBytes, &TestCondition, (ulong)slot);
                }
                // A refused class keeps no slot: the engine never calls it, and the slot does not hold its class.
                if (result != 0)
                    ClearBinding(slot);
                ReportRefusal(result, "condition", name, owner);
            }
        }

        /// <summary>
        /// Registers the task <paramref name="name"/> of the class <paramref name="owner"/>, whose memory struct takes
        /// <paramref name="memoryBytes"/> bytes (0 for no memory), with its arguments as for
        /// <see cref="RegisterCondition"/> and the batches of its methods; a class with no Enter or no Exit gives null.
        /// </summary>
        public static unsafe void RegisterTask(Type owner, string name, int memoryBytes, AiArgumentType[] argumentTypes,
            AiArgumentAttribute[] arguments, int argumentBytes, AiTaskBatch? enter, AiTaskBatch tick, AiTaskBatch? exit)
        {
            lock (s_Lock)
            {
                AiArgumentNativeList? list =
                    AiArgumentNativeList.Make(argumentTypes, arguments, argumentBytes, out string refusal);
                if (list == null)
                {
                    ReportArgumentRefusal("task", name, owner, refusal);
                    return;
                }
                ulong load = LoadOf(owner);
                int slot = AddBinding(new Binding(tick, owner, "task", name) { Enter = enter, Exit = exit }, load);
                byte[] nameBytes = Encoding.UTF8.GetBytes(name);
                uint memoryCells = (uint)((memoryBytes + sizeof(uint) - 1) / sizeof(uint));
                int result;
                fixed (byte* namePointer = nameBytes)
                fixed (byte* texts = list.Texts)
                fixed (AiArgumentNative* natives = list.Arguments)
                {
                    list.PointAt(texts);
                    result = GE_AI_RegisterScriptTask(load, namePointer, (uint)nameBytes.Length, memoryCells, natives,
                        (uint)list.Arguments.Length, (uint)argumentBytes, enter != null ? &EnterTask : null, &TickTask,
                        exit != null ? &ExitTask : null, (ulong)slot);
                }
                // A refused class keeps no slot: the engine never calls it, and the slot does not hold its class.
                if (result != 0)
                    ClearBinding(slot);
                ReportRefusal(result, "task", name, owner);
            }
        }

        /// <summary>Registers the event type <paramref name="name"/> of the class <paramref name="owner"/>.</summary>
        public static unsafe void RegisterEvent(Type owner, string name)
        {
            lock (s_Lock)
            {
                ulong load = LoadOf(owner);
                byte[] nameBytes = Encoding.UTF8.GetBytes(name);
                int result;
                fixed (byte* namePointer = nameBytes)
                {
                    result = GE_AI_RegisterScriptEvent(load, namePointer, (uint)nameBytes.Length);
                }
                ReportRefusal(result, "event", name, owner);
            }
        }

        /// <summary>
        /// Registers the command <paramref name="name"/> of the class <paramref name="owner"/>, whose Apply takes
        /// <paramref name="dataType"/> of <paramref name="dataSize"/> bytes (null and 0 for no data), with the batch of
        /// its Apply.
        /// </summary>
        public static unsafe void RegisterCommand(Type owner, string name, Type? dataType, int dataSize,
            AiCommandBatch batch)
        {
            lock (s_Lock)
            {
                ulong load = LoadOf(owner);
                int slot = AddBinding(new Binding(batch, owner, "command", name) { DataType = dataType }, load);
                byte[] nameBytes = Encoding.UTF8.GetBytes(name);
                byte[] dataNameBytes = Encoding.UTF8.GetBytes(dataType != null ? TypeText(dataType) : "");
                CommandDataKind kind = dataType == null ? CommandDataKind.None
                    : dataType == typeof(AiOrderData) ? CommandDataKind.OrderData : CommandDataKind.Struct;
                int result;
                fixed (byte* namePointer = nameBytes)
                fixed (byte* dataNamePointer = dataNameBytes)
                {
                    result = GE_AI_RegisterScriptCommand(load, namePointer, (uint)nameBytes.Length, dataNamePointer,
                        (uint)dataNameBytes.Length, (uint)dataSize, (uint)kind, &RunCommand, (ulong)slot);
                }
                // A refused class keeps no slot: the engine never calls it, and the slot does not hold its class.
                if (result != 0)
                    ClearBinding(slot);
                else
                    ForgetCommands();
                ReportRefusal(result, "command", name, owner);
            }
        }

        /// <summary>
        /// Reports, once for each name, that the method of the <paramref name="kind"/> (input or condition)
        /// <paramref name="name"/> of <paramref name="owner"/> threw for one entity. The generated batch calls it and
        /// gives that entity 0 or false.
        /// </summary>
        public static void ReportException(Type owner, string kind, string name, Exception exception)
        {
            string method = owner.FullName + (kind == "input" ? ".Read" : ".Test");
            lock (s_Lock)
            {
                if (!s_Reported.Add(method + "|" + name))
                    return;
            }
            string message = exception.Message.TrimEnd();
            if (message.Length > 0 && !message.EndsWith('.'))
                message += ".";
            ConsoleDiagnostics.Report(kChannel,
                $"The {kind} '{name}' ({method}) threw {exception.GetType().FullName}: {message} The AI reads " +
                $"{(kind == "input" ? "0" : "false")} for each entity that throws, and the tick goes on. An AI input " +
                "or condition only reads: while the AI decides, a change of the world (create or destroy an entity, " +
                "add, set or remove a component, also through a deferred command) throws there. Make the change in a " +
                "system, and fix the method so that it does not throw. This message shows once for the " + kind + ".");
        }

        /// <summary>
        /// Reports, once for each method, that the method <paramref name="method"/> (Enter, Tick or Exit) of the task
        /// <paramref name="name"/> of <paramref name="owner"/> threw for one AI entity. The generated batch calls it,
        /// and fails the call of an Enter or a Tick.
        /// </summary>
        public static void ReportTaskException(Type owner, string name, string method, Exception exception)
        {
            string fullMethod = owner.FullName + "." + method;
            lock (s_Lock)
            {
                if (!s_Reported.Add(fullMethod + "|" + name))
                    return;
            }
            string message = exception.Message.TrimEnd();
            if (message.Length > 0 && !message.EndsWith('.'))
                message += ".";
            string effect = method == "Exit"
                ? "The AI exits the task as it does without the exception, and the tick goes on."
                : "The AI takes the task as failed for the entity of each call that throws, and the tick goes on.";
            ConsoleDiagnostics.Report(kChannel,
                $"The task '{name}' ({fullMethod}) threw {exception.GetType().FullName}: {message} {effect} Fix the " +
                "method so that it does not throw. This message shows once for the method.");
        }

        /// <summary>
        /// Reports, once for the class, that the Apply of the command <paramref name="name"/> of
        /// <paramref name="owner"/> threw for one order. The generated batch calls it and goes on with the next order.
        /// </summary>
        public static void ReportCommandException(Type owner, string name, Exception exception)
        {
            string method = owner.FullName + ".Apply";
            if (!TakeReport(method + "|" + name))
                return;
            ConsoleDiagnostics.Report(kChannel,
                $"The command '{name}' ({method}) threw {exception.GetType().FullName}: {MessageOf(exception)} The AI " +
                "drops the order of each call that throws, what the method wrote stays, and the tick goes on. Fix the " +
                "method so that it does not throw. This message shows once for the method.");
        }

        // The id of the command `name` for an order of a task at the AI tick `tick` with data of `dataType` (null for
        // no data): a kept id, or the engine's id of the name. A name that no loaded code provides is a miss, which is
        // kept until the AI tick changes; a miss and data of another struct log a message once.
        internal static unsafe bool TryGetCommand(string name, Type? dataType, uint tick, out ushort id)
        {
            id = kNoCommand;
            if (!s_Commands.TryGetValue(name, out KeptCommand? kept))
            {
                if (tick != s_CommandMissTick)
                {
                    s_CommandMisses.Clear();
                    s_CommandMissTick = tick;
                }
                if (s_CommandMisses.Contains(name))
                    return false;
                byte[] nameBytes = Encoding.UTF8.GetBytes(name);
                ushort found;
                CommandDataKind kind;
                ulong context;
                fixed (byte* namePointer = nameBytes)
                {
                    found = GE_AI_FindScriptCommand(namePointer, (uint)nameBytes.Length, out kind, out context);
                }
                // The struct of a C# command is the one of the class that the engine holds for the id.
                Type? structType = kind == CommandDataKind.Struct ? Find(context)?.DataType : null;
                if (found == kNoCommand || (kind == CommandDataKind.Struct && structType == null))
                {
                    s_CommandMisses.Add(name);
                    ReportMissingCommand(name);
                    return false;
                }
                kept = new KeptCommand(found, kind == CommandDataKind.None ? null :
                                              kind == CommandDataKind.OrderData ? typeof(AiOrderData) : structType);
                s_Commands.Add(name, kept);
            }
            if (kept.DataType != dataType)
            {
                ReportOtherData(name, kept.DataType, dataType);
                return false;
            }
            id = kept.Id;
            return true;
        }

        // Refuses, with one message for the struct, data of `dataType` that the record of an order cannot hold.
        internal static void RefuseLargeData(Type dataType, int size)
        {
            if (TakeReport("size|" + dataType.FullName))
                ConsoleDiagnostics.Report(kChannel,
                    $"AiTaskContext.IssueCommand: the data '{TypeText(dataType)}' is {size} bytes, and an order holds " +
                    $"{AiTaskCommandNative.MaxDataBytes} bytes at most, so the order is dropped. Give the command a " +
                    "struct of that size or smaller, or keep the rest in a component and give its entity. This message " +
                    "shows once for the struct.");
        }

        private static void ReportMissingCommand(string name)
        {
            if (!TakeReport("command|" + name))
                return;
            ConsoleDiagnostics.Report(kChannel,
                $"AiTaskContext.IssueCommand: no loaded code provides the command '{name}', so the order is dropped. " +
                $"Add a class with [AiCommand(\"{name}\")], register the command from C++ with GE_REGISTER_AI_COMMAND, " +
                "or correct the name. This message shows once for the name.");
        }

        private static void ReportOtherData(string name, Type? taken, Type? given)
        {
            if (!TakeReport("command|" + name + "|" + (given?.FullName ?? "")))
                return;
            string takes = taken != null ? $"the data '{TypeText(taken)}'" : "no data";
            string gave = given != null ? $"'{TypeText(given)}'" : "no data";
            ConsoleDiagnostics.Report(kChannel,
                $"AiTaskContext.IssueCommand: the command '{name}' takes {takes}, and the task gave {gave}, so the " +
                "order is dropped. Give the struct that the Apply of the command names. This message shows once for " +
                "the command and the struct.");
        }

        // The name of a type as its code writes it, with the classes around it: "StrikeCommand.Data".
        private static string TypeText(Type type)
        {
            string text = type.Name;
            for (Type? outer = type.DeclaringType; outer != null; outer = outer.DeclaringType)
                text = outer.Name + "." + text;
            return text;
        }

        // True the first time for `key` since the last unload.
        private static bool TakeReport(string key)
        {
            lock (s_Lock)
            {
                return s_Reported.Add(key);
            }
        }

        // The message of an exception, with a full stop at its end.
        private static string MessageOf(Exception exception)
        {
            string message = exception.Message.TrimEnd();
            if (message.Length > 0 && !message.EndsWith('.'))
                message += ".";
            return message;
        }

        // The id of the event type `name` for a post of a task at the AI tick `tick`: a kept id, or the engine's id of
        // the name. A name that no loaded code registers is a miss, which is kept until the AI tick changes.
        internal static unsafe bool TryGetEventType(string name, uint tick, out ushort type)
        {
            if (s_EventTypes.TryGetValue(name, out type))
                return true;
            if (tick != s_MissTick)
            {
                s_EventMisses.Clear();
                s_MissTick = tick;
            }
            if (s_EventMisses.Contains(name))
                return false;
            byte[] nameBytes = Encoding.UTF8.GetBytes(name);
            fixed (byte* namePointer = nameBytes)
            {
                type = GE_AI_FindScriptEvent(namePointer, (uint)nameBytes.Length);
            }
            if (type == kNoEventType)
            {
                s_EventMisses.Add(name);
                return false;
            }
            s_EventTypes.Add(name, type);
            return true;
        }

        // The engine's load of the assembly of `owner`: opened at its first name. The first load of a collectible
        // context closes when the context unloads.
        private static unsafe ulong LoadOf(Type owner)
        {
            Assembly assembly = owner.Assembly;
            foreach (Load open in s_Loads)
            {
                if (ReferenceEquals(open.Assembly, assembly))
                    return open.Id;
            }
            byte[] nameBytes = Encoding.UTF8.GetBytes(assembly.GetName().Name ?? "");
            ulong id;
            fixed (byte* namePointer = nameBytes)
            {
                if (GE_AI_OpenScriptNames(namePointer, (uint)nameBytes.Length, out id) != 0)
                    id = 0;
            }
            AssemblyLoadContext? context = AssemblyLoadContext.GetLoadContext(assembly);
            s_Loads.Add(new Load(assembly, context, id));
            if (context != null && context.IsCollectible && !s_HookedContexts.TryGetValue(context, out _))
            {
                s_HookedContexts.Add(context, string.Empty);
                context.Unloading += CloseLoadsOf;
            }
            return id;
        }

        private static int AddBinding(Binding binding, ulong load)
        {
            Binding?[] grown = new Binding?[s_Bindings.Length + 1];
            Array.Copy(s_Bindings, grown, s_Bindings.Length);
            grown[^1] = binding;
            Volatile.Write(ref s_Bindings, grown);
            int slot = grown.Length - 1;
            foreach (Load open in s_Loads)
            {
                if (open.Id == load)
                    open.Slots.Add(slot);
            }
            return slot;
        }

        // The context unloads, on the main thread between two ticks: the engine closes each of its loads first, so it
        // calls no batch of the context again, then the slots let go of the batches, so nothing keeps the context.
        private static void CloseLoadsOf(AssemblyLoadContext context)
        {
            lock (s_Lock)
            {
                Binding?[] bindings = (Binding?[])s_Bindings.Clone();
                for (int index = s_Loads.Count - 1; index >= 0; index--)
                {
                    Load load = s_Loads[index];
                    if (!ReferenceEquals(load.Context, context))
                        continue;
                    CloseLoad(load);
                    foreach (int slot in load.Slots)
                        bindings[slot] = null;
                    s_Loads.RemoveAt(index);
                }
                s_Reported.Clear();
                s_EventTypes.Clear();
                ForgetCommands();
                Volatile.Write(ref s_Bindings, bindings);
            }
        }

        // Closes the engine's load; a close that the engine refuses leaves names that read 0 or false, and is reported.
        private static void CloseLoad(Load load)
        {
            int result;
            try { result = GE_AI_CloseScriptNames(load.Id); }
            catch (Exception exception)
            {
                ConsoleDiagnostics.Report(kChannel,
                    $"The AI names of '{load.Assembly.GetName().Name}' did not close: {exception.Message}");
                return;
            }
            if (result != 0)
                ConsoleDiagnostics.Report(kChannel,
                    $"The AI names of '{load.Assembly.GetName().Name}' did not close (result {result}): they read 0 " +
                    "or false until new code registers them. The engine log names the cause.");
        }

        // Empties the kept command ids and misses, so the next order looks each name up again. A registration can give
        // the id of a name that a C++ module removed to a class with another data struct.
        private static void ForgetCommands()
        {
            s_Commands.Clear();
            s_CommandMisses.Clear();
        }

        // Empties the slot of a binding that the engine refused, for the lookups that read the slots.
        private static void ClearBinding(int slot)
        {
            Binding?[] bindings = (Binding?[])s_Bindings.Clone();
            bindings[slot] = null;
            Volatile.Write(ref s_Bindings, bindings);
        }

        private static Binding? Find(ulong slot)
        {
            Binding?[] bindings = Volatile.Read(ref s_Bindings);
            return slot < (ulong)bindings.Length ? bindings[(int)slot] : null;
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        private static unsafe void ReadInput(ulong slot, Entity* agents, uint count, float* values)
        {
            Span<float> output = new Span<float>(values, (int)count);
            Binding? binding = Find(slot);
            try
            {
                if (binding?.Batch is AiInputBatch batch)
                    batch(new ReadOnlySpan<Entity>(agents, (int)count), output);
                else
                    output.Clear();
            }
            catch (Exception exception)
            {
                output.Clear();
                if (binding != null)
                    ReportException(binding.Owner, binding.Kind, binding.Name, exception);
            }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        private static unsafe void TestCondition(ulong slot, Entity* agents, uint count, byte* arguments,
            uint argumentStride, byte* holds)
        {
            Span<bool> output = new Span<bool>(holds, (int)count);
            Binding? binding = Find(slot);
            try
            {
                if (binding?.Batch is AiConditionBatch batch)
                {
                    int argumentLength = argumentStride != 0 ? (int)(argumentStride * count) : binding.ArgumentBytes;
                    batch(new ReadOnlySpan<Entity>(agents, (int)count),
                        new ReadOnlySpan<byte>(arguments, argumentLength), (int)argumentStride, output);
                }
                else
                {
                    output.Clear();
                }
            }
            catch (Exception exception)
            {
                output.Clear();
                if (binding != null)
                    ReportException(binding.Owner, binding.Kind, binding.Name, exception);
            }
        }

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        private static unsafe void EnterTask(ulong slot, AiTaskCallNative* call) =>
            RunTask(Find(slot)?.Enter, slot, call, "Enter");

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        private static unsafe void TickTask(ulong slot, AiTaskCallNative* call) =>
            RunTask(Find(slot)?.Batch as AiTaskBatch, slot, call, "Tick");

        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        private static unsafe void ExitTask(ulong slot, AiTaskCallNative* call) =>
            RunTask(Find(slot)?.Exit, slot, call, "Exit");

        // Runs the batch of the method `method` of a task. The generated batch catches the exception of each call; an
        // exception that escapes a batch is reported for the method, and it does not reach the engine.
        private static unsafe void RunTask(AiTaskBatch? batch, ulong slot, AiTaskCallNative* call, string method)
        {
            if (batch == null)
                return;
            try
            {
                batch(new AiTaskCalls(call));
            }
            catch (Exception exception)
            {
                Binding? binding = Find(slot);
                if (binding != null)
                    ReportTaskException(binding.Owner, binding.Name, method, exception);
            }
        }

        // Runs the batch of the Apply of a command for its orders of one AI tick, when the orders are of the AI of the
        // scene's world: a C# command writes that world only. The generated batch catches the exception of each order;
        // an exception that escapes a batch is reported for the method, and it does not reach the engine.
        [UnmanagedCallersOnly(CallConvs = new[] { typeof(CallConvCdecl) })]
        private static unsafe void RunCommand(ulong slot, AiCommandCallNative* call)
        {
            Binding? binding = Find(slot);
            if (binding?.Batch is not AiCommandBatch batch)
                return;
            try
            {
                if (call->World != GameEngine.ECS.Ecs.PrimaryWorld.Handle)
                {
                    ReportOtherWorld(binding);
                    return;
                }
                batch(new AiCommandCalls(call));
            }
            catch (Exception exception)
            {
                ReportCommandException(binding.Owner, binding.Name, exception);
            }
        }

        private static void ReportOtherWorld(Binding binding)
        {
            string method = binding.Owner.FullName + ".Apply";
            if (!TakeReport("world|" + method + "|" + binding.Name))
                return;
            ConsoleDiagnostics.Report(kChannel,
                $"The command '{binding.Name}' ({method}) got orders from the AI of a world that is not the scene's " +
                "world, so no order is applied. A C# command writes the scene's world only: provide the command from " +
                "C++ for a world that a tool or a test makes. This message shows once for the command.");
        }

        // `refusal` is the reason and its fix, from AiArgumentNativeList.Make.
        private static void ReportArgumentRefusal(string kind, string name, Type owner, string refusal)
        {
            ConsoleDiagnostics.Report(kChannel,
                $"The {kind} '{name}' of {owner.FullName} is not registered: {refusal}");
        }

        private static void ReportRefusal(int result, string kind, string name, Type owner)
        {
            if (result == 0)
                return;
            ConsoleDiagnostics.Report(kChannel,
                $"The {kind} '{name}' of {owner.FullName} is not registered: the engine log names the cause and the " +
                "fix.");
        }
    }
}
