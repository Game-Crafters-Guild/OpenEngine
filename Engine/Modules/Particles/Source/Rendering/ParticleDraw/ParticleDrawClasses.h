#pragma once

#include "Engine/Rendering/SortedTransparentRuns.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Engine::Renderer
{
class Material;
}

namespace GameEngine::Particles
{

/// Groups particle materials into draw classes. The materials of one class compile to one colour pipeline for
/// each pass, and on the full shader profile each particle reads its material's values and textures through its
/// own material index, so the particles of one class and one mesh that follow each other in a view's draw order
/// draw as one instanced draw with unchanged blending.
class ParticleDrawClasses
{
  public:
    /// Forgets which class each material had, and the classes that no draw bound: a material can register again with
    /// another document between frames.
    void BeginFrame();

    /// The class of `material`, a material that has a pipeline. The number is valid until the next BeginFrame or Forget.
    uint32 ClassOf(const Engine::Renderer::Material& material);

    /// The material that a draw of `drawClass` binds, for a draw whose first record has `material`. It is the material
    /// of the first draw of the class, and it stays the same over frames, so its pipeline variants stay compiled while
    /// other materials join and leave the class.
    const Engine::Renderer::Material* Bind(uint32 drawClass, const Engine::Renderer::Material& material);

    /// Stops binding `material`, which no emitter draws with any more. The next material of its class that the
    /// frame meets binds the class's draws.
    void Forget(const Engine::Renderer::Material& material);

  private:
    struct Key
    {
        Engine::Renderer::SortedTransparentRunMaterialKey Run;
        // The base pipeline: it holds the fixed-function state, the depth test included, that Run does not.
        Rendering::GraphicsPipelineId Pipeline;

        bool operator==(const Key&) const = default;
    };

    static Key KeyOf(const Engine::Renderer::Material& material);

    // The material that the draws of each class bind, null until a draw of the class binds one. The extraction never
    // unregisters its materials, so a representative stays valid until the registry shuts down.
    std::vector<const Engine::Renderer::Material*> m_Representatives;
    // The key of each class in this frame. The keys name strings of the materials.
    std::vector<Key> m_Keys;
    FlatMap<const Engine::Renderer::Material*, uint32> m_ClassOf;
};

} // namespace GameEngine::Particles
