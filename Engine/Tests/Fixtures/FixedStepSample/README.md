# FixedStepSample: a first project with the fixed step

One project with one scene, `Assets/Scenes/Main.scene`, and one system for each way to run on the fixed step:

| System | What it shows |
|---|---|
| `WalkerSystem` (C++) | `OnFixedUpdate` ten times in a second: a character walks around a square |
| `SpinnerSystem` (C++) | An entity system in each simulation step: a cube turns by 90 degrees in a second |
| `BeaconSystem` (C#) | `OnFixedUpdate` in each third step, beside `OnUpdate` in each frame |

Work on a copy of this folder: the editor writes its caches into the project. Open the copy with
`Editor --project <copy>`, open `Scenes/Main.scene`, and press Play when the status bar shows that the C++
modules are loaded: the first opening compiles them.

## The same motion at two frame rates

Play the scene twice: once as above, and once in an editor that starts with `GE_FRAME_CAP=20` in the
environment (in PowerShell: `$env:GE_FRAME_CAP = "20"`), which gives 20 frames in a second and 3 steps in a
frame. In each 60 steps, the log gets two lines:

- `[Beacon]`: the frames change with the frame rate, for example 60 and 20. The fixed runs are always 20.
- `[Walker]`: the place of the character is the same in the same tick.
