using System.Collections.Generic;
using GameEngine;
using GameEngine.Scripting;

/// <summary>
/// The entities of the scene that the systems of the bench move and count. LoadEntityFinder fills the lists once in each
/// Play, by the names that generate_fixture.py gives.
/// </summary>
internal static class LoadEntities
{
    private const string kWalkerPrefix = "Walker ";
    private const string kBoxPrefix = "Box ";
    private const string kTrayFloorName = "Tray Floor";

    public static readonly List<Entity> Walkers = new();
    public static readonly List<Entity> Boxes = new();
    public static Entity TrayFloor { get; private set; }

    /// <summary>True from the first frame that sees the scene. The lists do not change after it.</summary>
    public static bool Found { get; private set; }

    public static void Clear()
    {
        Walkers.Clear();
        Boxes.Clear();
        TrayFloor = Entity.None;
        Found = false;
    }

    public static void Add(Entity entity, string name)
    {
        if (name.StartsWith(kWalkerPrefix, System.StringComparison.Ordinal))
            Walkers.Add(entity);
        else if (name.StartsWith(kBoxPrefix, System.StringComparison.Ordinal))
            Boxes.Add(entity);
        else if (name == kTrayFloorName)
            TrayFloor = entity;
    }

    /// <summary>Ends the search when the finder has seen the scene. The scene appears whole, in one frame.</summary>
    public static bool EndSearch() => Found = TrayFloor.IsValid;
}
