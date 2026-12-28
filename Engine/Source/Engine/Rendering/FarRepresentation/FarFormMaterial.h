#pragma once

// The far material of one far form (designs/rendering/far-representation.md, 2f, "How the candidate reads the
// finished maps"): a runtime material on the impostor surface (Shaders/Surfaces/impostor.glsl) whose slots hold
// the far form's maps as device textures. It is no asset: nothing saves its GUID, and the .gefar file is
// the only artifact of a far form.

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "Rendering/Core/Handle.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <memory>
#include <string>

namespace GameEngine::Rendering
{
struct MeshGPUEntry;
struct MeshGPUEntryBindings;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

class RenderServices;

/// Which far material of a far form an object is. Each has its own GUID, so the editor can check a new bake
/// of a far form while it draws the file from before.
enum class FarFormMaterialUse : uint8
{
    Draw,  ///< the material that draws the far form in a view
    Check, ///< the material that the bake's match check draws
};

/// Create and the destructor run on the thread that declares the frame's render graph. The destructor frees the
/// Material at once, so destroy a far material only after every graph that declared a draw of it has run its
/// Execute. The maps are discarded deferred, so frames in flight keep them.
class FarFormMaterial
{
  public:
    /// The argument that lets only Create construct a far material: its constructor is the class's own.
    class CreateKey
    {
        friend class FarFormMaterial;
        CreateKey() = default;
    };

    /// The slots of the impostor surface that hold maps 0 to 3. A form that lets no light through binds no map 3.
    static constexpr const char* kMap0Slot = "farMap0";
    static constexpr const char* kMap1Slot = "farMap1";
    static constexpr const char* kMap2Slot = "farMap2";
    static constexpr const char* kMap3Slot = "farMap3";
    /// The most maps a far material holds.
    static constexpr uint32 kMapCount = 4u;

    /// The far material's GUID: GUID::Derive of `model` with the derive key of `use` for the far form
    /// `identity` (ComputeFarIdentityHash).
    static GUID DeriveGuid(const GUID& model, uint64 identity, FarFormMaterialUse use);

    /// Validates `maps` against `layout` (4e; map 0 may hold one level more above the layout's chain, as an upload of
    /// FarFormTable keeps it), uploads them (two BC7 textures, one BC5, and one BC4 for a form that
    /// lets light through), registers the far material and binds the maps; a Draw far material also prewarms its
    /// draw variants. Null, with nothing left, when one step fails; `error` states the cause and a fix a user can
    /// make, and the caller names the far form.
    static std::unique_ptr<FarFormMaterial> Create(RenderServices& services, const GUID& model, uint64 identity,
                                                   FarFormMaterialUse use, const FarFormLayout& layout,
                                                   const FarFormMaps& maps, std::string& error);

    /// The content key of the capture program that the far material of `use` draws `card` with
    /// (PipelineVariantCache::ComputeCaptureProgramKey). Every far material composes the same program, so a far
    /// material with no maps, registered for the call, gives it when none is registered. False with `error` set
    /// when the program does not compose. Main thread.
    static bool ComputeCaptureProgramKey(RenderServices& services, const GUID& model, uint64 identity,
                                         FarFormMaterialUse use, const Rendering::MeshGPUEntry& card,
                                         const Rendering::MeshGPUEntryBindings& bindings, std::string& key,
                                         std::string& error);

    /// For Create: the far material that `guid` names, holding its maps; map 3's handle is not valid for a form that
    /// lets no light through.
    FarFormMaterial(CreateKey, RenderServices& services, const GUID& guid,
                    const std::array<Rendering::TextureHandle, kMapCount>& maps);

    /// Unregisters the material, then discards its maps, so no material holds the bindless index of a freed map.
    ~FarFormMaterial();
    FarFormMaterial(const FarFormMaterial&) = delete;
    FarFormMaterial& operator=(const FarFormMaterial&) = delete;

    /// The GUID that the material registry holds the far material under.
    const GUID& GetGuid() const { return m_Guid; }

    /// A device rebuild freed the maps: the far material forgets their handles, so its destructor discards nothing.
    /// A discard of a freed handle could free a texture that the new device gave the same slot.
    void ForgetMapsAfterDeviceRebuild();

  private:
    RenderServices& m_Services;
    std::weak_ptr<std::atomic<bool>> m_ServicesAlive;
    GUID m_Guid;
    std::array<Rendering::TextureHandle, kMapCount> m_Maps{};
};

} // namespace GameEngine::Engine::Renderer
