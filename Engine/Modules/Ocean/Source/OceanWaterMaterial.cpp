#include "Ocean/OceanWaterMaterial.h"

#include "Mathematics/Interpolation.h"
#include <algorithm>
#include <numeric>
namespace GameEngine::Ocean
{
namespace
{
// Moves each material to its sorted place: order[destination] is the material's position before.
// Each cycle of the permutation moves through one held copy; a placed position marks itself done.
void ApplyMaterialOrder(std::span<OceanWaterMaterialGPU> materials, std::span<uint32> order)
{
    for (uint32 start = 0; start < order.size(); ++start)
    {
        if (order[start] == start)
            continue;
        const OceanWaterMaterialGPU held = materials[start];
        uint32 destination = start;
        while (order[destination] != start)
        {
            const uint32 source = order[destination];
            materials[destination] = materials[source];
            order[destination] = destination;
            destination = source;
        }
        materials[destination] = held;
        order[destination] = destination;
    }
}
} // namespace

void SortOceanWaterMaterials(std::span<OceanWaterMaterialGPU> materials, std::span<const ECS::EntityHandle> owners,
                             std::vector<uint32> &order)
{
    order.resize(materials.size());
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(), [materials, owners](uint32 a, uint32 b) {
        if (materials[a].Priority != materials[b].Priority)
            return materials[a].Priority < materials[b].Priority;
        if (owners[a] != owners[b])
            return owners[a] < owners[b];
        return a < b;
    });
    ApplyMaterialOrder(materials, order);
}

OceanWaterMaterialGPU BuildOceanWaterMaterial(const Components::OceanSurface &s, uint32 foamIndex, uint32 normalIndex)
{
    OceanWaterMaterialGPU m{};
    if (foamIndex != 0u)
        m.FoamTexture = foamIndex;
    if (normalIndex != 0u)
        m.NormalTexture = normalIndex;
    m.Deep = s.DeepColor;
    m.Diffuse = s.Diffuse;
    m.Grazing = s.DiffuseGrazing;
    m.Shadow = s.DiffuseShadow;
    m.Shallow = s.SubSurfaceShallowCol;
    m.Subsurface = s.SubSurfaceColour;
    m.Foam = s.FoamColor;
    m.Fog = Mathematics::Vector4(s.DepthFogDensity.r, s.DepthFogDensity.g, s.DepthFogDensity.b, s.RefractionStrength);
    m.Surface[0] = std::max(s.NormalsStrength, 0.0f);
    m.Surface[1] = std::max(s.NormalsScale, 0.001f);
    m.Surface[2] = Math::Clamp01(s.Roughness);
    m.Surface[3] = std::max(s.Specular, 0.0f);
    m.FoamDetail[0] = std::max(s.FoamAmount, 0.0f);
    m.FoamDetail[1] = std::max(s.FoamScale, 0.01f);
    m.FoamDetail[2] = std::max(s.FoamFeather, 0.001f);
    m.FoamDetail[3] = std::clamp(s.FoamNormalStrength, 0.0f, 2.0f);
    m.Bubbles[0] = Math::Clamp01(s.FoamBubbleCoverage);
    m.Bubbles[1] = std::clamp(s.FoamBubbleParallax, 0.0f, 0.5f);
    m.Bubbles[2] = std::clamp(s.FoamRoughness, 0.04f, 1.0f);
    m.Bubbles[3] = s.FresnelPower;
    m.Optics[0] = s.ReflectionStrength;
    m.Optics[1] = s.IorAir;
    m.Optics[2] = s.IorWater;
    m.Optics[3] = s.SubsurfaceStrength;
    return m;
}
} // namespace GameEngine::Ocean
