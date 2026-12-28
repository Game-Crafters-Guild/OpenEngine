using System;
using GameEngine;
using GameEngine.ECS;
using GameEngine.Scripting;

/// <summary>Slides the kinematic floor of the tray from side to side, so the boxes on it never come to rest.</summary>
public sealed partial class TrayFloorSystem : GameSystem
{
    private const double kAmplitudeMeters = 1.5;
    private const double kPeriodSeconds = 6.0;

    public override int Order => 1;

    public override void OnUpdate(float deltaTime)
    {
        if (!LoadEntities.Found)
            return;
        double seconds = SimulationClock.GetTick() * SimulationClock.GetFixedDeltaSeconds();
        Transform place = ComponentType<Transform>.Get(World, LoadEntities.TrayFloor);
        place.Position.X = kAmplitudeMeters * Math.Sin(Math.Tau * seconds / kPeriodSeconds);
        ComponentType<Transform>.Set(World, LoadEntities.TrayFloor, place);
    }
}
