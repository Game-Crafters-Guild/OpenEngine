#pragma once

#include "Scene/SceneRaycast.h"

#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine::Mathematics { struct WorldRay; }

namespace GameEngine::Editor::Picking
{

/// The Scene View's pick: the engine's scene raycast with the editor's two host inputs
/// (Scene/SceneRaycastHost.h). A mesh the Scene View eye hides is not hit, and the meshes of the
/// registered pick providers are tested beside the renderers. A caller that measures the ground
/// the same way in every process calls Scene::RaycastScene instead.
/// `ray` is the exact pointer ray (ScenePointerEvent::Ray).
Scene::PickResult PickScene(const Mathematics::WorldRay& ray,
                            ECS::World& world,
                            const Scene::PickOptions& options = {});

/// Every hit along the ray, front to back, under the same two inputs.
void PickSceneAll(const Mathematics::WorldRay& ray,
                  ECS::World& world,
                  std::vector<Scene::PickHit>& outHits,
                  const Scene::PickOptions& options = {});

/// True when two pointer rays give the same pick: each origin axis within 1 micrometer and each direction
/// axis within 1e-6, compared in the exact frame.
bool SamePickRay(const Mathematics::WorldRay& a, const Mathematics::WorldRay& b);

} // namespace GameEngine::Editor::Picking
