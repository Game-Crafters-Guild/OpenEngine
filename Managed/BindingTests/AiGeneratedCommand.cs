using GameEngine.Scripting;

namespace GameEngine.ManagedBindingTests
{
    /// <summary>
    /// The C# commands and tasks that register through the generated code, as a game's do. Strike takes a struct of its
    /// own, which StrikeTask gives; Act takes no data and runs <see cref="Act.Action"/>, which a test sets; ActTask gives
    /// Act; Throwing writes and then throws for <see cref="Throwing.ThrowFor"/>.
    /// </summary>
    public static class AiGeneratedCommand
    {
        /// <summary>Records each order that it gets.</summary>
        [AiCommand("BindingTest.Cs.Strike")]
        public static class Strike
        {
            /// <summary>The data of an order.</summary>
            public struct Data
            {
                /// <summary>The entity that the order strikes.</summary>
                public Entity Target;
                /// <summary>How hard.</summary>
                public int Amount;
            }

            /// <summary>The agent and the data of each order, in the order of the calls.</summary>
            public static readonly List<(Entity Agent, Data Data)> Applied = new();

            /// <summary>Records the order.</summary>
            public static void Apply(Entity agent, in Data data) => Applied.Add((agent, data));
        }

        /// <summary>Strikes its own entity with 7 at each tick.</summary>
        [AiTask("BindingTest.Cs.StrikeTask")]
        public static class StrikeTask
        {
            /// <summary>What each IssueCommand returned.</summary>
            public static readonly List<bool> Given = new();

            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                Given.Add(context.IssueCommand("BindingTest.Cs.Strike",
                    new Strike.Data { Target = context.Agent, Amount = 7 }));
                return AiTaskStatus.Running;
            }
        }

        /// <summary>Runs <see cref="Action"/> for the agent of each order.</summary>
        [AiCommand("BindingTest.Cs.Act")]
        public static class Act
        {
            /// <summary>What the test lets Apply do.</summary>
            public static Action<Entity>? Action;

            /// <summary>The agents of the orders that ran, in the order of the calls.</summary>
            public static readonly List<Entity> Applied = new();

            /// <summary>Runs the action.</summary>
            public static void Apply(Entity agent)
            {
                Applied.Add(agent);
                Action?.Invoke(agent);
            }
        }

        /// <summary>Gives Act at each tick.</summary>
        [AiTask("BindingTest.Cs.ActTask")]
        public static class ActTask
        {
            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                context.IssueCommand("BindingTest.Cs.Act");
                return AiTaskStatus.Running;
            }
        }

        /// <summary>Records each order, and then throws for <see cref="ThrowFor"/>.</summary>
        [AiCommand("BindingTest.Cs.Throwing")]
        public static class Throwing
        {
            /// <summary>The agent whose order throws.</summary>
            public static Entity ThrowFor;

            /// <summary>The agents of the orders, written before the throw.</summary>
            public static readonly List<Entity> Written = new();

            /// <summary>Records the order, and throws for ThrowFor.</summary>
            public static void Apply(Entity agent)
            {
                Written.Add(agent);
                if (agent == ThrowFor)
                    throw new InvalidOperationException("the apply failed");
            }
        }

        /// <summary>Gives Throwing at each tick.</summary>
        [AiTask("BindingTest.Cs.ThrowingTask")]
        public static class ThrowingTask
        {
            /// <summary>Gives the order.</summary>
            public static AiTaskStatus Tick(in AiTaskContext context)
            {
                context.IssueCommand("BindingTest.Cs.Throwing");
                return AiTaskStatus.Running;
            }
        }
    }
}
