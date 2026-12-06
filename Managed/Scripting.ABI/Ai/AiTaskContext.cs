using System.Runtime.CompilerServices;

namespace GameEngine.Scripting
{
    /// <summary>
    /// What a method of an AI task (<see cref="AiTaskAttribute"/>) sees for one AI entity: the entity, the AI tick, and
    /// the events it posts and the commands it gives. A task reads the world through the script interface with
    /// <see cref="Agent"/>; it does not change the world while the AI runs, and it keeps its state in its memory struct.
    /// </summary>
    public readonly unsafe ref struct AiTaskContext
    {
        private readonly AiTaskCallNative* m_Call;
        private readonly int m_Row;

        internal AiTaskContext(AiTaskCallNative* call, int row)
        {
            m_Call = call;
            m_Row = row;
        }

        /// <summary>The AI entity that runs the task.</summary>
        public Entity Agent => m_Call->Agents[m_Row];

        /// <summary>The current AI tick: 20 ticks for each second at the default AI rate.</summary>
        public uint Tick => m_Call->Tick;

        /// <summary>
        /// Posts the event <paramref name="eventName"/> from the AI entity to <paramref name="target"/>, an AI entity or
        /// a group entity, with two values that the game gives a meaning to. The engine posts it in this AI tick, and
        /// each addressed AI entity gets it at its next decision.
        /// </summary>
        /// <returns>False, and the event is dropped, when the AI entity posted 4 events in this decision (its other
        /// tasks count too), or when no loaded code registers the name (<see cref="AiEventAttribute"/>).</returns>
        public bool PostEvent(string eventName, Entity target, uint payload0 = 0, uint payload1 = 0)
        {
            ref byte room = ref m_Call->EventRooms[m_Call->RoomOf[m_Row]];
            if (room == 0 || m_Call->EventCount >= m_Call->EventCapacity ||
                !AiScriptNames.TryGetEventType(eventName, m_Call->Tick, out ushort type))
                return false;
            ref AiTaskEventNative posted = ref m_Call->Events[m_Call->EventCount++];
            posted.Target = target;
            posted.Payload0 = payload0;
            posted.Payload1 = payload1;
            posted.Row = (uint)m_Row;
            posted.Type = type;
            room--;
            return true;
        }

        /// <summary>
        /// Gives the command <paramref name="command"/> for the AI entity with <paramref name="data"/>: the data struct
        /// that the <c>Apply</c> of an <see cref="AiCommandAttribute"/> class names, or <see cref="AiOrderData"/> for a
        /// C++ command. The engine carries out the order in this AI tick: a C++ command at the place of the AI entity
        /// among the C++ orders, a C# command after the C++ commands.
        /// </summary>
        /// <returns>False, and the order is dropped, when the AI entity gave 4 orders in this decision (its other tasks
        /// count too), when no loaded code provides the name, or when <typeparamref name="TData"/> is not the data of
        /// the command. The last two log a message once.</returns>
        public bool IssueCommand<TData>(string command, in TData data) where TData : unmanaged
        {
            if (sizeof(TData) > AiTaskCommandNative.MaxDataBytes)
            {
                AiScriptNames.RefuseLargeData(typeof(TData), sizeof(TData));
                return false;
            }
            AiTaskCommandNative* order = TakeOrder(command, typeof(TData));
            if (order == null)
                return false;
            order->Size = (ushort)sizeof(TData);
            Unsafe.WriteUnaligned(order->Data, data);
            return true;
        }

        /// <summary>Gives the command <paramref name="command"/>, whose <c>Apply</c> takes no data, for the AI entity,
        /// as <see cref="IssueCommand{TData}"/> does.</summary>
        public bool IssueCommand(string command)
        {
            AiTaskCommandNative* order = TakeOrder(command, null);
            if (order == null)
                return false;
            order->Size = 0;
            return true;
        }

        // The next record of the call for an order of `command` with data of `dataType` (null: no data), or null when
        // the decision has no room or the command refuses the data.
        private AiTaskCommandNative* TakeOrder(string command, System.Type? dataType)
        {
            ref byte room = ref m_Call->OrderRooms[m_Call->RoomOf[m_Row]];
            if (room == 0 || m_Call->OrderCount >= m_Call->OrderCapacity ||
                !AiScriptNames.TryGetCommand(command, dataType, m_Call->Tick, out ushort id))
                return null;
            AiTaskCommandNative* order = m_Call->Orders + m_Call->OrderCount++;
            order->Row = (uint)m_Row;
            order->Command = id;
            room--;
            return order;
        }
    }
}
