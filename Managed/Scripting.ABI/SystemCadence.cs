using System;

namespace GameEngine.Scripting
{
    /// <summary>
    /// Execution cadence for a managed system: once per frame or once per fixed SimulationClock step.
    /// </summary>
    public enum SystemCadence : byte
    {
        Frame = 0,
        Simulation = 1,
    }

    /// <summary>
    /// Clock source of a <see cref="SystemRateKind.Hz"/> rate in the frame: Gameplay time (0 while paused, scaled by the
    /// time scale) or Real unscaled wall time. A rate in fixed steps always uses the fixed step and refuses Real.
    /// </summary>
    public enum SystemTime : byte
    {
        Gameplay = 0,
        Real = 1,
    }

    /// <summary>
    /// Rate control mode for managed systems.
    /// </summary>
    public enum SystemRateKind : byte
    {
        EveryRun = 0,
        EveryNRuns = 1,
        Hz = 2,
    }

    /// <summary>
    /// Per-system execution rate matching native <c>ECS::SystemRate</c>:
    /// <list type="bullet">
    ///   <item><see cref="EveryRun"/>: each frame or fixed step. The delta is the frame time or the step.</item>
    ///   <item><see cref="EveryNRuns"/>: one frame or fixed step in n. The delta is the time of all frames since the
    ///   last run, or of n steps.</item>
    ///   <item><see cref="Hz(double, uint)"/>: a fixed number of runs per second. The delta is 1 / rateHz.</item>
    /// </list>
    /// A rate in fixed steps counts from <c>SimulationClock.GetTick()</c>: EveryNRuns(3) runs in the steps 3, 6 and 9,
    /// also after a load that restores the tick.
    /// </summary>
    public readonly struct SystemRate : IEquatable<SystemRate>
    {
        public const uint DefaultMaxCatchUp = 4u;

        public readonly SystemRateKind Kind;
        public readonly uint Divisor;
        public readonly double RateHz;
        public readonly SystemTime Time;
        public readonly uint MaxCatchUp;

        private SystemRate(SystemRateKind kind, uint divisor, double rateHz, SystemTime time, uint maxCatchUp)
        {
            Kind = kind;
            Divisor = divisor;
            RateHz = rateHz;
            Time = time;
            MaxCatchUp = maxCatchUp;
        }

        /// <summary>A run in each frame or fixed step.</summary>
        public static SystemRate EveryRun => default;

        /// <summary>
        /// A run in the first frame and then in one frame in <paramref name="n"/>, or in each fixed step whose tick
        /// divides by <paramref name="n"/>.
        /// </summary>
        /// <param name="n">The divisor, 1 or more. A rate with 0 is not valid.</param>
        public static SystemRate EveryNRuns(uint n)
        {
            return n != 1u
                ? new SystemRate(SystemRateKind.EveryNRuns, n, 0.0, SystemTime.Gameplay, DefaultMaxCatchUp)
                : EveryRun;
        }

        /// <summary>A fixed number of runs per second of gameplay time.</summary>
        /// <param name="rateHz">The runs per second, finite and more than 0.</param>
        /// <param name="maxCatchUp">The most runs in one frame or fixed step, 1 or more. The runs over it are lost, so
        /// in fixed steps keep <paramref name="rateHz"/> at or below maxCatchUp times the steps per second.</param>
        public static SystemRate Hz(double rateHz, uint maxCatchUp = DefaultMaxCatchUp)
        {
            return new SystemRate(SystemRateKind.Hz, 1u, rateHz, SystemTime.Gameplay, maxCatchUp);
        }

        /// <summary>A fixed number of runs per second of the time <paramref name="time"/>.</summary>
        /// <param name="rateHz">The runs per second, finite and more than 0.</param>
        /// <param name="time">The clock of a rate in the frame. A rate in fixed steps takes Gameplay only.</param>
        /// <param name="maxCatchUp">The most runs in one frame or fixed step, 1 or more. The runs over it are lost.</param>
        public static SystemRate Hz(double rateHz, SystemTime time, uint maxCatchUp = DefaultMaxCatchUp)
        {
            return new SystemRate(SystemRateKind.Hz, 1u, rateHz, time, maxCatchUp);
        }

        /// <summary>False for a divisor or a maxCatchUp of 0, and for a rate that is not a finite number above 0.</summary>
        public bool IsValid
        {
            get
            {
                if (Kind == SystemRateKind.EveryRun)
                    return true;
                if (Kind == SystemRateKind.EveryNRuns)
                    return Divisor >= 1u;
                if (Kind == SystemRateKind.Hz)
                {
                    if (!double.IsFinite(RateHz) || RateHz <= 0.0 || MaxCatchUp < 1u)
                        return false;
                    double period = 1.0 / RateHz;
                    float stepDelta = (float)period;
                    return double.IsFinite(period) && period > 0.0 && float.IsFinite(stepDelta) && stepDelta > 0.0f;
                }
                return false;
            }
        }

        public bool Equals(SystemRate other)
        {
            if (Kind != other.Kind)
                return false;
            if (Kind == SystemRateKind.EveryRun)
                return true;
            if (Kind == SystemRateKind.EveryNRuns)
                return Divisor == other.Divisor;
            return RateHz.Equals(other.RateHz) && Time == other.Time && MaxCatchUp == other.MaxCatchUp;
        }

        public override bool Equals(object? obj) => obj is SystemRate other && Equals(other);

        public override int GetHashCode()
        {
            if (Kind == SystemRateKind.EveryRun)
                return Kind.GetHashCode();
            if (Kind == SystemRateKind.EveryNRuns)
                return HashCode.Combine(Kind, Divisor);
            return HashCode.Combine(Kind, RateHz, Time, MaxCatchUp);
        }

        public static bool operator ==(SystemRate left, SystemRate right) => left.Equals(right);
        public static bool operator !=(SystemRate left, SystemRate right) => !left.Equals(right);
    }

    /// <summary>
    /// Marks an <see cref="IEntitySystem"/> struct to run once per fixed step, before the character
    /// controller and the physics step.
    /// </summary>
    [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
    public sealed class SimulationSystemAttribute : Attribute
    {
    }

    /// <summary>
    /// Runs an <see cref="IEntitySystem"/> in one frame in <see cref="Divisor"/>, with the time of all frames since its
    /// last run; or, with <see cref="SimulationSystemAttribute"/>, in each fixed step whose tick divides by it, with the
    /// time of that many steps.
    /// </summary>
    [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
    public sealed class UpdateEveryNRunsAttribute : Attribute
    {
        public uint Divisor { get; }

        /// <param name="everyNRuns">The divisor, 1 or more.</param>
        public UpdateEveryNRunsAttribute(uint everyNRuns)
        {
            Divisor = everyNRuns;
        }
    }

    /// <summary>
    /// Runs an <see cref="IEntitySystem"/> <see cref="RateHz"/> times per second, with 1 / RateHz as the delta and at
    /// most <see cref="MaxCatchUp"/> runs in one frame or fixed step. The runs over it are lost.
    /// </summary>
    [AttributeUsage(AttributeTargets.Struct, AllowMultiple = false, Inherited = false)]
    public sealed class UpdateRateHzAttribute : Attribute
    {
        public double RateHz { get; }
        public SystemTime Time { get; }
        public uint MaxCatchUp { get; }

        /// <param name="rateHz">The runs per second, finite and more than 0.</param>
        /// <param name="maxCatchUp">The most runs in one frame or fixed step, 1 or more.</param>
        public UpdateRateHzAttribute(double rateHz, uint maxCatchUp = SystemRate.DefaultMaxCatchUp)
        {
            RateHz = rateHz;
            Time = SystemTime.Gameplay;
            MaxCatchUp = maxCatchUp;
        }

        /// <param name="rateHz">The runs per second, finite and more than 0.</param>
        /// <param name="time">The clock of the rate. A <see cref="SimulationSystemAttribute"/> system takes Gameplay only.</param>
        /// <param name="maxCatchUp">The most runs in one frame or fixed step, 1 or more.</param>
        public UpdateRateHzAttribute(double rateHz, SystemTime time, uint maxCatchUp = SystemRate.DefaultMaxCatchUp)
        {
            RateHz = rateHz;
            Time = time;
            MaxCatchUp = maxCatchUp;
        }
    }
}
