using System;
using System.Numerics;
using GameEngine;
using GameEngine.ECS;
using GameEngine.Scripting;

namespace WASDDemo
{
    /// <summary>
    /// IEntitySystem that reads WASD input and updates Position for all entities
    /// that have Position + Velocity. Velocity.X stores the movement speed.
    /// This is source-generated: the chunk iteration, query caching, and type ID
    /// resolution are all emitted by EntitySystemGenerator.
    /// </summary>
    public partial struct WASDMovementSystem : IEntitySystem
    {
        public int Order => 10;

        public void Execute(ref Position pos, in Velocity vel, float deltaTime)
        {
            float speed = vel.X * deltaTime;

            bool w = Input.IsKeyDown(Key.W);
            bool s = Input.IsKeyDown(Key.S);
            bool a = Input.IsKeyDown(Key.A);
            bool d = Input.IsKeyDown(Key.D);
            bool space = Input.IsKeyDown(Key.Space);
            bool ctrl = Input.IsKeyDown(Key.LeftControl);

            if (w) pos.Z += speed;
            if (s) pos.Z -= speed;
            if (a) pos.X -= speed;
            if (d) pos.X += speed;
            if (space) pos.Y += speed;
            if (ctrl) pos.Y -= speed;
        }
    }

    /// <summary>
    /// Play mode lifecycle: creates a player cube on enter, syncs Position to
    /// Transform each frame (so the renderer sees movement), cleans up on exit.
    /// </summary>
    public static class WASDDemoSetup
    {
        private static Entity s_PlayerEntity;

        [PlayModeEnter]
        public static int OnEnter()
        {
            try
            {
                var world = Ecs.PrimaryWorld;

                // Create a cube as the player.
                s_PlayerEntity = world.CreatePrimitive(PrimitiveType.Cube, "Player");

                // Set initial Transform position.
                var transform = ComponentType<Transform>.Get(in world, s_PlayerEntity);
                transform.Position = new WorldPosition { X = 0.0, Y = 1.0, Z = 0.0 };
                ComponentType<Transform>.Set(in world, s_PlayerEntity, in transform);

                // Add Position component (used by WASDMovementSystem for chunk iteration).
                ComponentType<Position>.Set(in world, s_PlayerEntity, new Position(0f, 1f, 0f));

                // Add Velocity component (X = movement speed in units/sec).
                ComponentType<Velocity>.Set(in world, s_PlayerEntity, new Velocity(5f, 0f, 0f));

                Console.WriteLine("[WASDDemo] Player spawned. WASD=move, Space=up, LCtrl=down");
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine($"[WASDDemo] OnEnter failed: {ex.Message}");
            }
            return 0;
        }

        [PlayModeTick]
        public static int OnTick(float deltaTime)
        {
            if (!s_PlayerEntity.IsValid) return 0;

            try
            {
                // Sync Position → Transform so the renderer sees movement.
                var world = Ecs.PrimaryWorld;
                Position position = ComponentType<Position>.Get(in world, s_PlayerEntity);
                var transform = ComponentType<Transform>.Get(in world, s_PlayerEntity);
                transform.Position = new WorldPosition { X = position.X, Y = position.Y, Z = position.Z };
                ComponentType<Transform>.Set(in world, s_PlayerEntity, in transform);
            }
            catch { }
            return 0;
        }

        [PlayModeExit]
        public static int OnExit()
        {
            s_PlayerEntity = Entity.None;
            return 0;
        }
    }
}
