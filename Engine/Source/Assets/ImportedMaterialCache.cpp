#include "Assets/ImportedMaterialCache.h"

#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <system_error>

namespace GameEngine {

namespace {

// Bump when the record layout or what a field means changes; a reader rejects
// any other version and the next model load rewrites the record. Version 3
// preserves the imported material's vertex-color policy for project warm-up.
// Version 4 holds a glTF material's name decoded (DecodeGltfNames), and the texture of an image whose URI has
// escapes (ExternalGltfImageFile).
constexpr int kImportedMaterialCacheVersion = 4;
constexpr const char* kImportedMaterialCacheDirectory = "ModelMaterials";

// JSON has no NaN or infinity (a writer emits null), so a non-finite value is
// stored by name; otherwise its record could never be read back and the model's
// materials would stay unwarmed.
nlohmann::json FloatToJson(float value)
{
    if (std::isnan(value))
        return "nan";
    if (std::isinf(value))
        return value > 0.0f ? "inf" : "-inf";
    return value;
}

float FloatFromJson(const nlohmann::json& value)
{
    if (!value.is_string())
        return value.get<float>();
    const std::string name = value.get<std::string>();
    if (name == "nan")
        return std::numeric_limits<float>::quiet_NaN();
    if (name == "inf")
        return std::numeric_limits<float>::infinity();
    if (name == "-inf")
        return -std::numeric_limits<float>::infinity();
    throw std::runtime_error("imported material cache: unknown float value");
}

nlohmann::json FloatsToJson(std::span<const float> values)
{
    nlohmann::json list = nlohmann::json::array();
    for (const float value : values)
        list.push_back(FloatToJson(value));
    return list;
}

void FloatsFromJson(const nlohmann::json& value, std::span<float> out)
{
    if (!value.is_array() || value.size() != out.size())
        throw std::runtime_error("imported material cache: array length mismatch");
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = FloatFromJson(value[i]);
}

nlohmann::json ColorToJson(const Mathematics::Vector3& color)
{
    const float values[3] = {color.x, color.y, color.z};
    return FloatsToJson(values);
}

Mathematics::Vector3 ColorFromJson(const nlohmann::json& value)
{
    float values[3] = {};
    FloatsFromJson(value, values);
    return {values[0], values[1], values[2]};
}

// The glTF material extensions of `material`, one key for each it uses; empty when it uses none,
// so the record of a material without one keeps its form. Each value is an object with named keys.
nlohmann::json ExtensionsToJson(const ImportedMaterialData& material)
{
    nlohmann::json out = nlohmann::json::object();
    if (const auto& coat = material.ClearCoat)
        out["clearCoat"] = {{"factor", FloatToJson(coat->Factor)}, {"roughness", FloatToJson(coat->Roughness)}};
    if (!material.CoatNormalTexture.empty())
        out["coatNormalTexture"] = material.CoatNormalTexture;
    if (material.CoatNormalTextureTransform != ImportedMaterialData{}.CoatNormalTextureTransform)
        out["coatNormalTextureTransform"] = FloatsToJson(material.CoatNormalTextureTransform);
    if (const auto& sheen = material.Sheen)
        out["sheen"] = {{"color", ColorToJson(sheen->Color)}, {"roughness", FloatToJson(sheen->Roughness)}};
    if (material.Transmission)
        out["transmission"] = {{"factor", FloatToJson(*material.Transmission)}};
    if (const auto& volume = material.Volume)
        out["volume"] = {{"thickness", FloatToJson(volume->Thickness)},
                         {"attenuationColor", ColorToJson(volume->AttenuationColor)},
                         {"attenuationDistance", FloatToJson(volume->AttenuationDistance)}};
    if (material.Ior)
        out["ior"] = {{"ior", FloatToJson(*material.Ior)}};
    if (const auto& specular = material.Specular)
        out["specular"] = {{"factor", FloatToJson(specular->Factor)}, {"color", ColorToJson(specular->Color)}};
    if (const auto& anisotropy = material.Anisotropy)
        out["anisotropy"] = {{"strength", FloatToJson(anisotropy->Strength)},
                             {"rotation", FloatToJson(anisotropy->Rotation)}};
    if (const auto& film = material.Iridescence)
        out["iridescence"] = {{"factor", FloatToJson(film->Factor)}, {"ior", FloatToJson(film->Ior)},
                              {"thicknessMax", FloatToJson(film->ThicknessMax)}};
    return out;
}

// `value[key]` when the key is present, else `fallback`: the specification's default for a missing value.
float FloatOr(const nlohmann::json& value, const char* key, float fallback)
{
    const auto it = value.find(key);
    return it == value.end() ? fallback : FloatFromJson(*it);
}

Mathematics::Vector3 ColorOr(const nlohmann::json& value, const char* key, const Mathematics::Vector3& fallback)
{
    const auto it = value.find(key);
    return it == value.end() ? fallback : ColorFromJson(*it);
}

// Reads what ExtensionsToJson writes. A missing value takes the default of its record, the specification's.
void ExtensionsFromJson(const nlohmann::json& value, ImportedMaterialData& material)
{
    if (const auto it = value.find("clearCoat"); it != value.end())
    {
        ImportedClearCoat& coat = material.ClearCoat.emplace();
        coat.Factor = FloatOr(*it, "factor", coat.Factor);
        coat.Roughness = FloatOr(*it, "roughness", coat.Roughness);
    }
    if (value.contains("coatNormalTexture"))
        material.CoatNormalTexture = value["coatNormalTexture"].get<String>();
    if (const auto it = value.find("coatNormalTextureTransform"); it != value.end())
        FloatsFromJson(*it, material.CoatNormalTextureTransform);
    if (const auto it = value.find("sheen"); it != value.end())
    {
        ImportedSheen& sheen = material.Sheen.emplace();
        sheen.Color = ColorOr(*it, "color", sheen.Color);
        sheen.Roughness = FloatOr(*it, "roughness", sheen.Roughness);
    }
    if (const auto it = value.find("transmission"); it != value.end())
        material.Transmission = FloatOr(*it, "factor", 0.0f);
    if (const auto it = value.find("volume"); it != value.end())
    {
        ImportedVolume& volume = material.Volume.emplace();
        volume.Thickness = FloatOr(*it, "thickness", volume.Thickness);
        volume.AttenuationColor = ColorOr(*it, "attenuationColor", volume.AttenuationColor);
        volume.AttenuationDistance = FloatOr(*it, "attenuationDistance", volume.AttenuationDistance);
    }
    if (const auto it = value.find("ior"); it != value.end())
        material.Ior = FloatOr(*it, "ior", 1.5f);
    if (const auto it = value.find("specular"); it != value.end())
    {
        ImportedSpecular& specular = material.Specular.emplace();
        specular.Factor = FloatOr(*it, "factor", specular.Factor);
        specular.Color = ColorOr(*it, "color", specular.Color);
    }
    if (const auto it = value.find("anisotropy"); it != value.end())
    {
        ImportedAnisotropy& anisotropy = material.Anisotropy.emplace();
        anisotropy.Strength = FloatOr(*it, "strength", anisotropy.Strength);
        anisotropy.Rotation = FloatOr(*it, "rotation", anisotropy.Rotation);
    }
    if (const auto it = value.find("iridescence"); it != value.end())
    {
        ImportedIridescence& film = material.Iridescence.emplace();
        film.Factor = FloatOr(*it, "factor", film.Factor);
        film.Ior = FloatOr(*it, "ior", film.Ior);
        film.ThicknessMax = FloatOr(*it, "thicknessMax", film.ThicknessMax);
    }
}

nlohmann::json MaterialToJson(const ImportedMaterialData& material)
{
    nlohmann::json out = {
        {"name", material.Name},
        {"diffuseTexture", material.DiffuseTexture},
        {"normalTexture", material.NormalTexture},
        {"specularTexture", material.SpecularTexture},
        {"emissiveTexture", material.EmissiveTexture},
        {"occlusionTexture", material.OcclusionTexture},
        {"roughnessTexture", material.RoughnessTexture},
        {"metallicTexture", material.MetallicTexture},
        {"diffuseTextureTransform", FloatsToJson(material.DiffuseTextureTransform)},
        {"normalTextureTransform", FloatsToJson(material.NormalTextureTransform)},
        {"specularTextureTransform", FloatsToJson(material.SpecularTextureTransform)},
        {"emissiveTextureTransform", FloatsToJson(material.EmissiveTextureTransform)},
        {"occlusionTextureTransform", FloatsToJson(material.OcclusionTextureTransform)},
        {"roughnessTextureTransform", FloatsToJson(material.RoughnessTextureTransform)},
        {"metallicTextureTransform", FloatsToJson(material.MetallicTextureTransform)},
        {"diffuseColor", FloatsToJson(material.DiffuseColor)},
        {"specularColor", FloatsToJson(material.SpecularColor)},
        {"emissiveColor", FloatsToJson(material.EmissiveColor)},
        {"shininess", FloatToJson(material.Shininess)},
        {"metallic", FloatToJson(material.Metallic)},
        {"roughness", FloatToJson(material.Roughness)},
        {"doubleSided", material.DoubleSided},
        {"alphaMode", static_cast<uint32>(material.AlphaMode)},
        {"alphaCutoff", FloatToJson(material.AlphaCutoff)},
        {"alphaModeInferred", material.AlphaModeInferred},
        {"ignoresVertexColor", material.IgnoresVertexColor},
    };
    if (nlohmann::json extensions = ExtensionsToJson(material); !extensions.empty())
        out["extensions"] = std::move(extensions);
    return out;
}

ImportedMaterialData MaterialFromJson(const nlohmann::json& value)
{
    ImportedMaterialData material{};
    material.Name = value.at("name").get<String>();
    material.DiffuseTexture = value.at("diffuseTexture").get<String>();
    material.NormalTexture = value.at("normalTexture").get<String>();
    material.SpecularTexture = value.at("specularTexture").get<String>();
    material.EmissiveTexture = value.at("emissiveTexture").get<String>();
    material.OcclusionTexture = value.at("occlusionTexture").get<String>();
    material.RoughnessTexture = value.at("roughnessTexture").get<String>();
    material.MetallicTexture = value.at("metallicTexture").get<String>();
    FloatsFromJson(value.at("diffuseTextureTransform"), material.DiffuseTextureTransform);
    FloatsFromJson(value.at("normalTextureTransform"), material.NormalTextureTransform);
    FloatsFromJson(value.at("specularTextureTransform"), material.SpecularTextureTransform);
    FloatsFromJson(value.at("emissiveTextureTransform"), material.EmissiveTextureTransform);
    FloatsFromJson(value.at("occlusionTextureTransform"), material.OcclusionTextureTransform);
    FloatsFromJson(value.at("roughnessTextureTransform"), material.RoughnessTextureTransform);
    FloatsFromJson(value.at("metallicTextureTransform"), material.MetallicTextureTransform);
    FloatsFromJson(value.at("diffuseColor"), material.DiffuseColor);
    FloatsFromJson(value.at("specularColor"), material.SpecularColor);
    FloatsFromJson(value.at("emissiveColor"), material.EmissiveColor);
    material.Shininess = FloatFromJson(value.at("shininess"));
    material.Metallic = FloatFromJson(value.at("metallic"));
    material.Roughness = FloatFromJson(value.at("roughness"));
    material.DoubleSided = value.at("doubleSided").get<bool>();
    const uint32 alphaMode = value.at("alphaMode").get<uint32>();
    if (alphaMode > static_cast<uint32>(AlphaMode::Blend))
        throw std::runtime_error("imported material cache: unknown alpha mode");
    material.AlphaMode = static_cast<AlphaMode>(alphaMode);
    material.AlphaCutoff = FloatFromJson(value.at("alphaCutoff"));
    material.AlphaModeInferred = value.at("alphaModeInferred").get<bool>();
    material.IgnoresVertexColor = value.at("ignoresVertexColor").get<bool>();
    if (value.contains("extensions"))
        ExtensionsFromJson(value["extensions"], material);
    return material;
}

String SerializeMaterials(const Vector<ImportedMaterialData>& materials)
{
    nlohmann::json list = nlohmann::json::array();
    for (const ImportedMaterialData& material : materials)
        list.push_back(MaterialToJson(material));
    const nlohmann::json record = {
        {"version", kImportedMaterialCacheVersion},
        {"materials", std::move(list)},
    };
    return record.dump();
}

} // namespace

std::optional<std::filesystem::path> ImportedMaterialCacheFile(const AssetRegistry& registry,
                                                               const std::filesystem::path& modelPath,
                                                               const GUID& modelGuid)
{
    if (modelGuid.IsNull() || !registry.AcceptsDerivedRecords(modelPath))
        return std::nullopt;
    const std::optional<std::filesystem::path> cacheRoot = registry.TryGetCacheRoot(modelPath);
    if (!cacheRoot)
        return std::nullopt;
    return *cacheRoot / kImportedMaterialCacheDirectory / (modelGuid.ToString() + ".json");
}

ImportedMaterialCacheWrite WriteImportedMaterialCache(const std::filesystem::path& file,
                                                      const Vector<ImportedMaterialData>& materials)
{
    const String contents = SerializeMaterials(materials);
    String existing;
    if (ReadFileTextShared(file, existing) && existing == contents)
        return ImportedMaterialCacheWrite::Unchanged;

    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(file.parent_path()), ec);
    return FileSystem::ReplaceFileContents(file, contents) ? ImportedMaterialCacheWrite::Written
                                                           : ImportedMaterialCacheWrite::Failed;
}

void RemoveImportedMaterialCache(const AssetRegistry& registry, const std::filesystem::path& modelPath,
                                 const GUID& modelGuid)
{
    if (const auto file = ImportedMaterialCacheFile(registry, modelPath, modelGuid))
    {
        std::error_code ec;
        std::filesystem::remove(*file, ec);
    }
}

std::optional<Vector<ImportedMaterialData>> ReadImportedMaterialCache(const std::filesystem::path& file)
{
    String text;
    if (!ReadFileTextShared(file, text) || text.empty())
        return std::nullopt;
    try
    {
        const nlohmann::json record = nlohmann::json::parse(text);
        if (record.at("version").get<int>() != kImportedMaterialCacheVersion)
            return std::nullopt;
        Vector<ImportedMaterialData> materials;
        for (const nlohmann::json& value : record.at("materials"))
            materials.push_back(MaterialFromJson(value));
        return materials;
    }
    catch (const std::exception&)
    {
        return std::nullopt;
    }
}

} // namespace GameEngine
