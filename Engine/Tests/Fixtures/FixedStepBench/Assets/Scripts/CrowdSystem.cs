using System.Numerics;
using GameEngine;
using GameEngine.Scripting;

/// <summary>Walks each character around a square, one side after the other. The tick gives the side.</summary>
public sealed partial class CrowdSystem : GameSystem
{
    private const double kSideSeconds = 2.0;
    private const float kMetersPerSecond = 1.5f;

    private static readonly Vector3[] s_Sides = { Vector3.UnitX, Vector3.UnitZ, -Vector3.UnitX, -Vector3.UnitZ };

    public override void OnCreate() => LoadEntities.Clear();

    public override void OnUpdate(float deltaTime)
    {
        if (!LoadEntities.EndSearch())
            return;
        double seconds = SimulationClock.GetTick() * SimulationClock.GetFixedDeltaSeconds();
        Vector3 velocity = s_Sides[(int)(seconds / kSideSeconds) % s_Sides.Length] * kMetersPerSecond;
        foreach (Entity walker in LoadEntities.Walkers)
            walker.Physics.SetDesiredVelocity(velocity);
    }
}
