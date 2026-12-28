# FixedStepBench: characters and bodies for the cost of the fixed step

One project with one scene, `Assets/Scenes/Load.scene`, for a paired measurement of the simulation step.
The simulation tick moves everything. The scripts read no wall clock and no random number, and have no
`OnFixedUpdate`, so the project also runs on a build from before that hook.

## What the scene holds

| Part | Count |
|---|---|
| Walking characters (`CharacterController`) | 50 |
| Dynamic boxes that never sleep, in a tray | 300 |
| Kinematic floor that slides under the boxes | 1 |
| Static bodies: the ground and the walls of the tray | 5 |
| C# systems with `OnUpdate`: `CrowdSystem`, `TrayFloorSystem`, `LoadReportSystem` | 3 |
| C# entity system that finds the bodies by name in the first frame: `LoadEntityFinder` | 1 |

In each 600 steps, `LoadReportSystem` writes a `[Load]` line to the log: the frames by their count of
steps, and the characters and boxes that move. A box can stand still for a moment against a wall. The
Monitors panel shows 301 `Physics/AwakeBodies` and 300 to 720 `Physics/ContactPairs`.

## The two poses

Work on a copy of this folder: the editor writes its caches into the project. Open the copy with
`Editor --project <copy>`, open `Scenes/Load.scene`, and press Play. For the Player, open the copy in the
editor once, which compiles the scripts, then start
`Player --config <copy>/game.config --asset-root <copy>/Assets`. One copy serves both builds.

| Pose | Editor | Player |
|---|---|---|
| 1. No vertical sync, 60 steps in a second, more than 144 frames in a second | `GE_VSYNC=0` in the environment | `--vsync off` |
| 2. 20 frames in a second, 3 steps in a frame | `GE_VSYNC=0` and `GE_FRAME_CAP=20` in the environment | `--vsync off`, and `GE_FRAME_CAP=20` in the environment |

In PowerShell, write `$env:GE_VSYNC = "0"` and `$env:GE_FRAME_CAP = "20"` before the start. A variable
stays set in that window: remove it with `Remove-Item Env:GE_FRAME_CAP` before pose 1.

The `[Load]` line tells if a run held its pose. Pose 1 has frames with 0 or 1 step, and at least 840 frames
with 0 steps in each report. Pose 2 has frames with 3 steps.

## What to read, and when

Read the same steps in each launch: from the `[Load]` line of tick 600 to the line of tick 3000. The boxes
pack closer for about three minutes, so a later reading measures more contacts.

Pose 2 waits in each frame until 50 ms are over, so do not compare its frame time. Compare the CPU time of
`PhysicsInit`, `CharacterController`, `PhysicsEvents`, `PhysicsStep`, `ManagedSimulation` and
`ManagedSystemBridge` in the CPU Profiler. A build from before the fixed step has no `ManagedSimulation`.

To check that two builds do the same work, run each with `--headless --fixed-fps 20 --unpaced --quit-after
1010`: 200 frames with 3 steps in each report.

## Changing the scene

`python generate_fixture.py` writes the scene, the prefabs and `game.config`. Do not edit those by hand.
`SceneIO.FixedStepBenchHoldsTheBodiesItsSystemsMove` (`EngineSceneIOTests`) fails when a count in the table
of bodies, or a name that the systems look for, changes.
