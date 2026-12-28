using GameEngine;
using GameEngine.Scripting;

/// <summary>Gives the entities of the scene to LoadEntities, before the other systems of the frame.</summary>
public partial struct LoadEntityFinder : IEntitySystem
{
    public int Order => -1;

    public void Execute(Entity entity, in Name name, float deltaTime)
    {
        if (!LoadEntities.Found)
            LoadEntities.Add(entity, name.Value);
    }
}
