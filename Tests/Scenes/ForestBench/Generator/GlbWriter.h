#pragma once

#include "Mathematics/Geometry.h"

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine::ForestBench
{

class BenchMesh;

/// A material of a written model. The color and the roughness are doubles because the file holds them
/// as written here, and the pinned bytes of the bench depend on those decimals.
struct GlbMaterial
{
    std::string Name;
    /// Linear base color.
    double Red = 1.0;
    double Green = 1.0;
    double Blue = 1.0;
    double Roughness = 1.0;
    /// Alpha mask at a cutoff of 0.5, drawn from both sides.
    bool Masked = false;
};

/// Writes bench meshes as one binary glTF 2.0 file (.glb): the materials in the order added, then one
/// node and one mesh per added part, in the order added.
class GlbWriter
{
  public:
    /// Adds `material` and returns its index for AddMesh.
    std::uint32_t AddMaterial(const GlbMaterial& material);

    /// Copies `mesh` in as a node and a mesh both named `name`, drawn with the material at index
    /// `material`. The importer reads a mesh named `<Base>_LOD<N>` as level N of the mesh `<Base>`.
    void AddMesh(const std::string& name, const BenchMesh& mesh, std::uint32_t material);

    /// The bytes of the .glb file.
    std::vector<std::uint8_t> Finish() const;

  private:
    struct Accessor
    {
        std::uint32_t View = 0;
        std::uint32_t ComponentType = 0;
        std::uint32_t Count = 0;
        const char* Type = "";
        bool HasBounds = false;
        Mathematics::AABB Bounds;
    };

    struct View
    {
        std::uint32_t Offset = 0;
        std::uint32_t Length = 0;
        std::uint32_t Target = 0;
    };

    struct Part
    {
        std::string Name;
        std::uint32_t Positions = 0;
        std::uint32_t Normals = 0;
        std::uint32_t Uvs = 0;
        std::uint32_t Indices = 0;
        std::uint32_t Material = 0;
    };

    std::uint32_t AddView(const void* data, std::uint32_t byteCount, std::uint32_t target);

    std::vector<std::uint8_t> m_Binary;
    std::vector<View> m_Views;
    std::vector<Accessor> m_Accessors;
    std::vector<Part> m_Parts;
    std::vector<GlbMaterial> m_Materials;
};

} // namespace GameEngine::ForestBench
