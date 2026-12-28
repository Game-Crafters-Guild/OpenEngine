#pragma once

// ECS::SystemBase — an empty, OPTIONAL tag base for the no-boilerplate user-system path.
// Inheriting it (IN A HEADER) marks a struct as a user C++ system for the build-time
// scanner, which then generates its registration (no macro, mirroring ECS::ComponentBase
// for components):
//
//     #include <GameSDK/System.h>
//     struct SpinnerSystem : ECS::SystemBase {
//         void OnUpdate(ECS::World& w, float dt) {
//             w.Query<ECS::Read<Demo::Spinner>, ECS::Write<Transform>>().Each(
//                 [dt](const Demo::Spinner& s, Transform& xf){
//                     xf.RotationEuler.Y += s.Speed * dt;   // (fields illustrative)
//                 });
//         }
//     };
//
// Access is declared explicitly (D-SDK): Read<T>/Write<T> qualifiers plus
// concrete const-correct parameter types. Generic auto& parameters on
// unqualified component types are a compile error.
//
// LIFECYCLE METHODS are detected by name (all optional), invoked by the engine's user-system
// bridge during PLAY MODE:
//   * void OnStart(ECS::World&)            — once when play begins
//   * void OnUpdate(ECS::World&, float dt) — every play-mode frame
//   * void OnFixedUpdate(ECS::World&, float dt) — for each fixed step of the world's clock, before the character
//     controller and the physics step; `static constexpr ECS::SystemRate FixedUpdateRate` gives it a rate
//   * void OnPostSimulation(ECS::World&, float dt) — every play-mode frame, after movement and before extraction
//   * void OnDestroy(ECS::World&)          — once when play ends, always before the destructor
// They are duck-typed (matched via `requires` in UserSystemAdapter), not virtual overrides, so
// a system can declare only the ones it needs. The module's build fails on a hook with a wrong
// parameter list and on a near miss of a hook's name that takes the world. It warns about a system
// with no hook and no constructor.
//
// ORDER: every hook visits the user systems in ascending `static constexpr int Order` (0 when
// the struct declares none); systems of equal order run by qualified name in character order
// (capital letters before lowercase), then by module name.
//
// Unlike ComponentBase, a system is NOT a POD: it may hold member state (caches, handles). Each
// world that starts to play makes an object of its own and destroys it when play ends, so members
// start fresh at each Play and no state survives a Stop or a hot-reload. Keep state in members and
// not in statics, which worlds share. Durable world state lives in components (which
// hot-reload-migrate) or in entities the system manages.
//
// Must be in a header (.h/.hpp): the scanner reflects headers (the generated TU #includes them).

namespace GameEngine
{
namespace ECS
{
struct SystemBase
{
};
} // namespace ECS
} // namespace GameEngine
