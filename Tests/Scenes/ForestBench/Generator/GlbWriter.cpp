#include "GlbWriter.h"

#include "BenchMesh.h"

#include "GltfTestFiles.h"

#include <cstring>

#include <nlohmann/json.hpp>

namespace GameEngine::ForestBench
{
namespace
{

using Mathematics::Vector2;
using Mathematics::Vector3;

static_assert(sizeof(Vector3) == 3 * sizeof(float) && sizeof(Vector2) == 2 * sizeof(float),
              "the vertex arrays are copied into the glTF buffer as packed floats");

// glTF 2.0 enumerations.
constexpr std::uint32_t kArrayBuffer = 34962;
constexpr std::uint32_t kElementArrayBuffer = 34963;
constexpr std::uint32_t kFloatComponent = 5126;
constexpr std::uint32_t kUnsignedIntComponent = 5125;

// Each buffer view starts on a 4-byte boundary, the alignment of its largest component. Every
// platform the engine builds for is little-endian, the byte order of glTF buffers.
constexpr std::size_t kViewAlignment = 4u;

void PadToViewAlignment(std::vector<std::uint8_t>& bytes)
{
    while (bytes.size() % kViewAlignment != 0)
        bytes.push_back(0);
}

// The alpha cutoff of a masked material.
constexpr double kMaskCutoff = 0.5;

nlohmann::ordered_json MaterialJson(const GlbMaterial& material)
{
    nlohmann::ordered_json entry;
    entry["name"] = material.Name;
    if (material.Masked)
    {
        entry["alphaMode"] = "MASK";
        entry["alphaCutoff"] = kMaskCutoff;
        entry["doubleSided"] = true;
    }
    entry["pbrMetallicRoughness"] = {{"baseColorFactor", {material.Red, material.Green, material.Blue, 1.0}},
                                     {"metallicFactor", 0.0},
                                     {"roughnessFactor", material.Roughness}};
    return entry;
}

} // namespace

std::uint32_t GlbWriter::AddMaterial(const GlbMaterial& material)
{
    m_Materials.push_back(material);
    return static_cast<std::uint32_t>(m_Materials.size() - 1);
}

std::uint32_t GlbWriter::AddView(const void* data, std::uint32_t byteCount, std::uint32_t target)
{
    PadToViewAlignment(m_Binary);
    const std::uint32_t offset = static_cast<std::uint32_t>(m_Binary.size());
    m_Binary.resize(m_Binary.size() + byteCount);
    std::memcpy(m_Binary.data() + offset, data, byteCount);
    m_Views.push_back({offset, byteCount, target});
    return static_cast<std::uint32_t>(m_Views.size() - 1);
}

void GlbWriter::AddMesh(const std::string& name, const BenchMesh& mesh, std::uint32_t material)
{
    const std::vector<Vector3>& positions = mesh.Positions();
    const auto vertexCount = static_cast<std::uint32_t>(positions.size());
    Accessor position{AddView(positions.data(), vertexCount * sizeof(Vector3), kArrayBuffer), kFloatComponent,
                      vertexCount, "VEC3"};
    position.HasBounds = true;
    position.Bounds = Mathematics::AABB::Empty();
    for (const Vector3& point : positions)
        position.Bounds.Expand(point);
    const auto first = static_cast<std::uint32_t>(m_Accessors.size());
    m_Accessors.push_back(position);
    m_Accessors.push_back({AddView(mesh.Normals().data(), vertexCount * sizeof(Vector3), kArrayBuffer),
                           kFloatComponent, vertexCount, "VEC3"});
    m_Accessors.push_back({AddView(mesh.Uvs().data(), vertexCount * sizeof(Vector2), kArrayBuffer),
                           kFloatComponent, vertexCount, "VEC2"});
    const auto indexCount = static_cast<std::uint32_t>(mesh.Indices().size());
    m_Accessors.push_back({AddView(mesh.Indices().data(), indexCount * sizeof(std::uint32_t), kElementArrayBuffer),
                           kUnsignedIntComponent, indexCount, "SCALAR"});
    m_Parts.push_back({name, first, first + 1, first + 2, first + 3, material});
}

std::vector<std::uint8_t> GlbWriter::Finish() const
{
    nlohmann::ordered_json document;
    document["asset"] = {{"version", "2.0"}, {"generator", "GameEngine ForestBench"}};
    document["scene"] = 0;
    nlohmann::ordered_json sceneNodes = nlohmann::ordered_json::array();
    nlohmann::ordered_json nodes = nlohmann::ordered_json::array();
    nlohmann::ordered_json meshes = nlohmann::ordered_json::array();
    for (std::uint32_t index = 0; index < m_Parts.size(); ++index)
    {
        const Part& part = m_Parts[index];
        sceneNodes.push_back(index);
        nodes.push_back({{"name", part.Name}, {"mesh", index}});
        nlohmann::ordered_json primitive;
        primitive["attributes"] = {{"POSITION", part.Positions}, {"NORMAL", part.Normals}, {"TEXCOORD_0", part.Uvs}};
        primitive["indices"] = part.Indices;
        primitive["material"] = part.Material;
        meshes.push_back({{"name", part.Name}, {"primitives", nlohmann::ordered_json::array({primitive})}});
    }
    document["scenes"] = nlohmann::ordered_json::array({{{"nodes", sceneNodes}}});
    document["nodes"] = nodes;
    document["meshes"] = meshes;
    nlohmann::ordered_json materials = nlohmann::ordered_json::array();
    for (const GlbMaterial& material : m_Materials)
        materials.push_back(MaterialJson(material));
    document["materials"] = materials;

    document["buffers"] = nlohmann::ordered_json::array({{{"byteLength", m_Binary.size()}}});
    nlohmann::ordered_json views = nlohmann::ordered_json::array();
    for (const View& view : m_Views)
        views.push_back({{"buffer", 0}, {"byteOffset", view.Offset}, {"byteLength", view.Length}, {"target", view.Target}});
    document["bufferViews"] = views;
    nlohmann::ordered_json accessors = nlohmann::ordered_json::array();
    for (const Accessor& accessor : m_Accessors)
    {
        nlohmann::ordered_json entry = {{"bufferView", accessor.View},
                                        {"componentType", accessor.ComponentType},
                                        {"count", accessor.Count},
                                        {"type", accessor.Type}};
        if (accessor.HasBounds)
        {
            entry["min"] = {accessor.Bounds.min.x, accessor.Bounds.min.y, accessor.Bounds.min.z};
            entry["max"] = {accessor.Bounds.max.x, accessor.Bounds.max.y, accessor.Bounds.max.z};
        }
        accessors.push_back(entry);
    }
    document["accessors"] = accessors;

    const std::string glb = TestFiles::BinaryGltf(document.dump(), std::string(m_Binary.begin(), m_Binary.end()));
    return {glb.begin(), glb.end()};
}

} // namespace GameEngine::ForestBench
