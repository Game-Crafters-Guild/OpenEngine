#pragma once

// The far forms that a view can draw (designs/rendering/far-representation.md, 3i): the far form table, one draw
// far material per resident far form, and its far quad row. FarPlacementSystem names the admitted far forms of its
// world and updates the feature once per frame, before extraction; the host gives the files (SetFileLocator).

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Mathematics/Vector3.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::Engine::Renderer
{

class FarDrawGroups;
class FarFormMaterial;
class FarFormTable;
struct FarSwitchRadius;
class Material;
class MaterialSystem;
struct FarPlacementResult;

/// Every call runs on the thread that owns the material system.
class FarFormRenderFeature final : public IRenderFeature
{
  public:
    /// The current file of the far form of `model` drawn with `combination`; none while it is not baked.
    using FileLocator =
        std::function<std::optional<std::filesystem::path>(const GUID& model, const FarCombination& combination)>;

    /// Reads far form files on jobs of `jobs`; the Log names a far form by the file names that `registry` holds.
    FarFormRenderFeature(const AssetRegistry& registry, JobSystem::WorkStealingThreadPool& jobs);
    ~FarFormRenderFeature() override;

    /// The host's files: in the editor, the bake service's current files. An empty locator gives no file.
    void SetFileLocator(FileLocator locator);

    /// The host's files changed: the next Update locates every far form again.
    void FilesChanged();

    /// The far forms that the admitted placements of world `world` name now (FarPlacementResults::All).
    void SetNamedFarForms(uint64 world, std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results);

    /// World `world` draws no more.
    void ForgetWorld(uint64 world);

    /// Once per frame, before extraction: reads the files of named far forms on jobs, uploads the levels that their
    /// switch can show, registers their draw far materials and warms their variants, writes the far quad rows of the
    /// resident far forms, and releases the far materials of far forms that no world names. A far material leaves in
    /// the update before the frame's extraction, so no graph declared after it draws it.
    void Update(RenderServices& services);

    /// Where the rows of the resident far form `identity` (ComputeFarIdentityHash) switch to its quad in a camera view
    /// whose density budget is `viewDensityBudget` (ViewSseScales::DensityBudget), at an LOD bias of 0, read from the
    /// far terms that its rows carry. None while it is not resident.
    std::optional<FarSwitchRadius> SwitchRadiusPx(uint64 identity, float viewDensityBudget) const;

    /// The rebuild freed every map: the far materials forget their maps, and the next Update releases them and makes
    /// them again from their files. It calls nothing of the material system.
    void OnDeviceRebuilt(::GameEngine::Rendering::IDevice* device) override;

  private:
    friend class FarDrawGroups;
    friend struct FarRepresentationTestAccess;

    // What a view draws a resident far form with.
    struct Draw
    {
        // The draw far material: registered, its maps bound, its draw variants built.
        const Material* DrawMaterial = nullptr;
        // The far quad row: the two-triangle quad with the far form's sphere, its far terms and the far quad bit.
        Rendering::MeshGPUHandle QuadRow;
        // The sphere that the far form's frames are fitted to, in the model's frame.
        Mathematics::Vector3 SphereCenter;
        float SphereRadius = 0.0f;
        // GPUMesh::farTerms of every row of the far form (FarFormTable::FarTerms).
        uint32 FarTerms = 0u;
        // Per drawn submesh, its extreme LOD0 vertices in the mesh's frame (FarFormLayout::Parts).
        Vector<FarFormPartReach> Parts;
    };

    // A registered far material whose variants are not warm yet, and the draw it starts: its quad row is held from
    // the upload, so the scene warm builds the row's variants while the far material warms.
    struct Warming
    {
        uint64 Identity = 0;
        uint64 Bytes = 0;
        Draw Pending;
    };

    // The draw of the resident far form `identity`; null while it is not resident.
    const Draw* FindDraw(uint64 identity) const;
    // Moves each time a far form starts or stops drawing or its far terms change.
    uint64 GetDrawVersion() const { return m_DrawVersion; }


    // Marks the far form of `warming` resident when its far material is warm, and starts its draw; true then.
    bool BecameResident(RenderServices& services, const Warming& warming);
    // Stops the draw of `identity` and releases its far quad row.
    void StopDraw(Rendering::MeshGPURegistry& meshes, uint64 identity);
    // Drops the warming far material of `identity` and releases the quad row it holds.
    void StopWarming(Rendering::MeshGPURegistry& meshes, uint64 identity);
    // Writes the far quad row of each draw again whose far terms changed (the preset, a new file).
    void FollowFarTerms(Rendering::MeshGPURegistry& meshes);
    // The two-triangle quad that every far quad row derives from.
    Rendering::MeshGPUHandle Quad(Rendering::MeshGPURegistry& meshes);

    std::unique_ptr<FarFormTable> m_Table;
    FlatMap<uint64, std::unique_ptr<FarFormMaterial>> m_Materials;
    Vector<Warming> m_Warming;
    FlatMap<uint64, Draw> m_Draws;
    Rendering::MeshGPUHandle m_Quad;
    uint64 m_DrawVersion = 0;
};

} // namespace GameEngine::Engine::Renderer
