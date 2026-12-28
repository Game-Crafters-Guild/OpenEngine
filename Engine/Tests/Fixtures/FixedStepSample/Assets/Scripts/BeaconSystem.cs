using System;
using GameEngine.Scripting;

/// <summary>
/// Runs in each frame and in each third fixed step, and counts both. The count of frames in 60 steps changes with the
/// frame rate, and the count of fixed runs is always 20.
/// </summary>
public sealed partial class BeaconSystem : GameSystem
{
    private const ulong kReportTicks = 60;

    private int m_Frames;
    private int m_FixedRuns;

    public override SystemRate FixedUpdateRate => SystemRate.EveryNRuns(3);

    public override void OnUpdate(float deltaTime) => ++m_Frames;

    public override void OnFixedUpdate(float fixedDeltaTime)
    {
        ++m_FixedRuns;
        ulong tick = SimulationClock.GetTick();
        if (tick % kReportTicks != 0)
            return;
        Console.WriteLine($"[Beacon] tick {tick}: {m_FixedRuns} fixed runs, {m_Frames} frames");
        m_FixedRuns = 0;
        m_Frames = 0;
    }
}
