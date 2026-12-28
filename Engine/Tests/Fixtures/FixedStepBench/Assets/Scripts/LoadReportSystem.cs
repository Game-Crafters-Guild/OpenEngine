using System;
using System.Collections.Generic;
using System.Numerics;
using GameEngine;
using GameEngine.ECS;
using GameEngine.Scripting;

/// <summary>
/// Writes one line to the log in each 600 steps: the frames by their count of steps, and the walkers and the boxes that
/// move. Two runs whose lines agree did the same work.
/// </summary>
public sealed partial class LoadReportSystem : GameSystem
{
    private const ulong kReportTicks = 600;
    private const float kLeastWalkMeters = 1.0f;
    private const float kLeastBoxMetersPerSecond = 0.01f;

    // The frames since the last report that ran 0, 1, 2, 3, and 4 or more steps.
    private readonly int[] m_FramesBySteps = new int[5];
    private readonly List<WorldPosition> m_WalkerPlaces = new();
    private ulong m_NextReportTick = kReportTicks;

    public override int Order => 2;

    public override void OnUpdate(float deltaTime)
    {
        if (!LoadEntities.Found)
            return;
        if (m_WalkerPlaces.Count == 0)
            foreach (Entity walker in LoadEntities.Walkers)
                m_WalkerPlaces.Add(PlaceOf(walker));

        ++m_FramesBySteps[Math.Min(SimulationClock.GetStepsThisFrame(), m_FramesBySteps.Length - 1)];
        ulong tick = SimulationClock.GetTick();
        if (tick < m_NextReportTick)
            return;
        Console.WriteLine($"[Load] tick {tick}: frames with 0, 1, 2, 3, 4 steps: {string.Join(", ", m_FramesBySteps)}; " +
                          $"{CountWalkersThatMoved()} of {LoadEntities.Walkers.Count} walkers and " +
                          $"{CountBoxesThatMove()} of {LoadEntities.Boxes.Count} boxes move");
        Array.Clear(m_FramesBySteps);
        m_NextReportTick = tick + kReportTicks;
    }

    // The report interval is five sides of the square, so a walker is one side from its place of the last report.
    private int CountWalkersThatMoved()
    {
        int count = 0;
        for (int i = 0; i < m_WalkerPlaces.Count; ++i)
        {
            WorldPosition place = PlaceOf(LoadEntities.Walkers[i]);
            Vector3 walked = place - m_WalkerPlaces[i];
            if (walked.Length() > kLeastWalkMeters)
                ++count;
            m_WalkerPlaces[i] = place;
        }
        return count;
    }

    // A box that fell out of the tray or that sleeps does not count.
    private int CountBoxesThatMove()
    {
        int count = 0;
        foreach (Entity box in LoadEntities.Boxes)
            if (PlaceOf(box).Y > 0.0 && box.Physics.GetLinearVelocity().Length() > kLeastBoxMetersPerSecond)
                ++count;
        return count;
    }

    private WorldPosition PlaceOf(Entity entity) => ComponentType<Transform>.Get(World, entity).Position;
}
