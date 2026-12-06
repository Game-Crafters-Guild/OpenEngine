#include "BenchFiles.h"

#include "Assets/AssetRegistry.h"
#include "Scene/SceneValue.h"

#include <nlohmann/json.hpp>

namespace GameEngine::ForestBench
{
namespace
{

// The ground plane reaches this far past the content on every side, in meters.
constexpr float kGroundMargin = 200.0f;
// The sun: 100,000 lux, four shadow cascades, and the default rotation (kDefaultDirectionalLightEuler*), which the
// sky overwrites before the first drawn frame.
constexpr std::string_view kSunRotation = "(0.408218, -0.23457, 0.109382, 0.875426)";
constexpr std::uint32_t kSunCascadeCount = 4;

} // namespace

std::vector<std::uint8_t> ToBytes(std::string_view text)
{
    return {text.begin(), text.end()};
}

std::string ProjectGuid(std::string_view path)
{
    return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, path).ToString();
}

std::string AssetRef(std::string_view path)
{
    return Scene::FormatAssetRef(path, ProjectGuid(path));
}

std::vector<std::uint8_t> MaterialFile(const MaterialDescription& material)
{
    nlohmann::ordered_json file;
    file["schemaVersion"] = 3;
    file["materialName"] = material.Name;
    file["lightingModel"] = "StandardPBR";
    file["surfaceShader"] = "Surfaces/standard_pbr.glsl";
    file["alphaMode"] = MaterialAlphaModeToString(material.AlphaMode);
    file["doubleSided"] = material.DoubleSided;
    const double grey = material.Grey;
    nlohmann::ordered_json properties = {
        {"baseColor", {grey, grey, grey, 1.0}}, {"metallic", 0.0}, {"roughness", material.Roughness}};
    if (material.AlphaMode == MaterialAlphaMode::Mask)
        properties["alphaCutoff"] = material.AlphaCutoff;
    if (material.Emission)
    {
        properties["emissive"] = {material.Emission->Red, material.Emission->Green, material.Emission->Blue};
        properties["emissionLuminance"] = material.Emission->LuminanceNits;
    }
    file["properties"] = properties;
    file["textures"] = nlohmann::ordered_json::object();
    if (material.AlbedoTexture)
    {
        const std::string_view texture = *material.AlbedoTexture;
        file["textures"]["albedoMap"] = {{"guid", ProjectGuid(texture)}, {"path", texture}};
    }
    return ToBytes(file.dump(2) + "\n");
}

void AppendLightingAndGround(std::string& text, float halfExtent)
{
    const float groundSide = 2.0f * (halfExtent + kGroundMargin);
    text += "\n[entity id=\"sun\"]\n";
    text += "Name.value = \"Sun\"\n";
    text += "Light.enabled = true\n";
    text += "Light.type = 0\n";
    text += "Light.intensity = 1e+05\n";
    text += "Light.intensityUnit = Lux\n";
    text += "Light.castsShadows = true\n";
    text += "Light.cascadeCount = " + std::to_string(kSunCascadeCount) + "\n";
    text += "Transform.position = (0, 30, 0)\n";
    text += "Transform.rotation = " + std::string(kSunRotation) + "\n";
    text += "\n[entity id=\"sky\"]\n";
    text += "Name.value = \"Sky\"\n";
    text += "SkyEnvironment.Enabled = true\n";
    text += "SkyEnvironment.SunLight = \"sun\"\n";
    text += "Transform.position = (0, 0, 0)\n";
    text += "\n[entity id=\"ground\"]\n";
    text += "Name.value = \"Ground\"\n";
    text += "MeshRenderer.meshPrimitive = Plane\n";
    text += "MeshRenderer.shadowCasting = Off\n";
    text += "Transform.position = (0, 0, 0)\n";
    text += "Transform.scale = " + Scene::FormatFloat3(groundSide, 1.0f, groundSide) + "\n";
}

} // namespace GameEngine::ForestBench
