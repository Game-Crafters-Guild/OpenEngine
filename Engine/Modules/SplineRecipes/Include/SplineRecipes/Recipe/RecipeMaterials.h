#pragma once

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "Components/AssetRef.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>

namespace GameEngine { class AssetFuture; }
namespace GameEngine::Engine::Renderer { class RenderServices; }

namespace GameEngine::SplineRecipes
{

/// The materials that one controller's recipes name: loads and registers each once, and never waits for a load.
///
/// A piece is bound to a material while it loads, as every other mesh is: render extraction does not draw a new
/// mesh before its material is registered, and a mesh that already drew keeps its last registered material until
/// then. A material that cannot be registered must not stay bound, since its piece keeps that state for good.
class RecipeMaterials
{
public:
    RecipeMaterials();
    ~RecipeMaterials();
    RecipeMaterials(const RecipeMaterials&) = delete;
    RecipeMaterials& operator=(const RecipeMaterials&) = delete;

    /// Registers the loads that landed and loads a material without one again when its file changed or it left the registry. Call it once an
    /// update. True when a named material landed, failed or was imported again: a recipe at rest must look again.
    bool Update(Engine::Renderer::RenderServices* renderServices);

    /// The material to bind for `authored`: itself while it is registered or loads, else `fallback`. A null
    /// material stays null, and null `renderServices` (headless) binds each material as authored.
    Components::MaterialRef Bindable(Engine::Renderer::RenderServices* renderServices,
                                     const Components::MaterialRef& authored,
                                     const GUID& fallback = GUID::Null());

    /// Rises when `material` lands, fails or is imported again. 0 for a null material and without render services.
    uint64 Revision(Engine::Renderer::RenderServices* renderServices, const Components::MaterialRef& material);

    void Clear();

private:
    enum class State : uint8
    {
        Registered,
        Loading,
        Missing,
    };

    struct NamedMaterial
    {
        State Current = State::Missing;
        uint64 Revision = 1;
        std::unique_ptr<AssetFuture> Load; // null when none runs
    };

    // The material files that changed since the last Update. The file watcher's thread adds to them.
    struct ImportedFiles;

    // Requests the load of `material` the first time.
    NamedMaterial& Follow(Engine::Renderer::RenderServices& renderServices, const GUID& material);
    static void RequestLoad(NamedMaterial& named, const GUID& material);
    void ListenForImports();
    // Registers a load that has landed. A material that another owner registers, a model's own for example, stops
    // being Missing.
    static State Advance(Engine::Renderer::RenderServices& renderServices, NamedMaterial& named, const GUID& material);
    // True when a file of a named material changed.
    bool ReadImports();

    FlatMap<GUID, NamedMaterial> m_Materials;
    // The registry's GetUnregisterRevision at the last Update: a registered material is looked up only after it rose.
    uint64 m_UnregisterRevision = 0;
    std::shared_ptr<ImportedFiles> m_Imported;
    AssetReloadInvalidator m_ImportEvents;
};

} // namespace GameEngine::SplineRecipes
