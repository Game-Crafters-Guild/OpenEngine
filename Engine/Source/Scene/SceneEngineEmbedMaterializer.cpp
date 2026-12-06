#include "Scene/SceneEngineEmbedMaterializer.h"

#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Logger/Logger.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialValidation.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneValue.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Scene
{
namespace
{
constexpr std::string_view kTexturePrefix = "texture.";
constexpr std::string_view kTexturesPrefix = "textures.";

// The slot that a `texture.<slot>` or `textures.<slot>` line names; nullopt for a property line. The prefix
// is case-sensitive, as a property key is.
std::optional<std::string> TextureSlotName(const std::string& key)
{
    for (const std::string_view prefix : {kTexturePrefix, kTexturesPrefix})
    {
        if (key.starts_with(prefix))
            return key.substr(prefix.size());
    }
    return std::nullopt;
}

// A number of a scene value as a float; nullopt when it is not a number or does not round to a finite float.
std::optional<float> ToFloat(const SceneValue& value)
{
    if (value.Kind == SceneValueKind::Int && std::in_range<int32_t>(value.IntValue))
        return static_cast<float>(value.IntValue);
    if (value.Kind == SceneValueKind::Float && RoundsToFiniteFloat(value.FloatValue))
        return static_cast<float>(value.FloatValue);
    return std::nullopt;
}

// A material property from a scene value: true or false, a number, or numbers in parentheses. A whole
// number stays whole, as in a .material file. Nullopt for any other value.
std::optional<MaterialValue> ToMaterialValue(const SceneValue& value)
{
    if (long long intValue = 0; TryReadIntValue(value, intValue))
    {
        if (std::in_range<int32_t>(intValue))
            return MaterialValue(static_cast<int32_t>(intValue));
        return std::nullopt;
    }
    switch (value.Kind)
    {
    case SceneValueKind::Bool:
        return MaterialValue(value.BoolValue);
    case SceneValueKind::Float:
        if (const std::optional<float> number = ToFloat(value))
            return MaterialValue(*number);
        return std::nullopt;
    case SceneValueKind::Tuple:
    {
        std::vector<float> numbers;
        numbers.reserve(value.Items.size());
        for (const SceneValue& item : value.Items)
        {
            const std::optional<float> number = ToFloat(item);
            if (!number)
                return std::nullopt;
            numbers.push_back(*number);
        }
        if (numbers.empty())
            return std::nullopt;
        return MaterialValue(std::move(numbers));
    }
    default:
        return std::nullopt;
    }
}

// The texture that a texture line names in the [path="..." guid="..."] form, read by the scene's asset reader.
// Nullopt for every other form: an id can name an embed, also the embed that is being built.
std::optional<GUID> ReadTextureReference(const SceneReadContext& ctx, const SceneValue& value)
{
    if (value.Kind != SceneValueKind::AssetRef)
        return std::nullopt;
    AssetReference reference;
    if (!TryResolveAssetReference(ctx, value, AssetType::Texture, reference) || reference.guid.IsNull())
        return std::nullopt;
    return reference.guid;
}

// The texture slots that the surface of `document` declares with `// @texture`, which registration
// routes. Nullopt when the surface does not resolve or declares none: registration then checks each
// slot (Material::ValidateDocumentTextureKey).
std::optional<std::vector<std::string>> DeclaredTextureSlots(const AssetManager& assets,
                                                             const MaterialDocument& document)
{
    Rendering::MaterialBuildContext context;
    FillMaterialSourceRoots(assets, context);
    const std::optional<Rendering::TextureSlotResolution> slots =
        Rendering::ShaderComposer::ResolveTextureSlotsOfSurface(document.surfaceShader, {}, context);
    if (!slots || !slots->HasDeclarations)
        return std::nullopt;
    std::vector<std::string> names;
    for (const auto& [name, ordinal] : slots->DeclaredSlots)
        names.push_back(name);
    return names;
}

// The names of the lines that a new material takes: its properties and the texture slots of its surface.
std::vector<std::string> EmbedLineNames(const MaterialDocument& defaults, std::span<const std::string> textureSlots)
{
    std::vector<std::string> names;
    for (const auto& [name, value] : defaults.properties)
        names.push_back(name);
    for (const std::string& slot : textureSlots)
        names.push_back(std::string(kTexturePrefix) + slot);
    return names;
}

// The embed body as a material document: a new material with the embed's lines in place of its factory
// properties. The material load fills each property that the embed does not set, so an authored base
// color alpha also gives the opacity. A key that no property or declared slot has is refused with the nearest name.
bool BuildEmbeddedMaterialDocument(const SceneReadContext& ctx,
                                   const AssetManager& assets,
                                   std::string_view embedId,
                                   const std::unordered_map<std::string, std::string>& properties,
                                   MaterialDocument& outDocument,
                                   std::string& outError)
{
    outDocument = MaterialDocument::CreateDefaultPBR(std::string(embedId));
    const std::optional<std::vector<std::string>> textureSlots = DeclaredTextureSlots(assets, outDocument);
    const std::span<const std::string> slotNames =
        textureSlots ? std::span<const std::string>(*textureSlots) : std::span<const std::string>();
    const std::vector<std::string> lineNames = EmbedLineNames(outDocument, slotNames);
    std::vector<std::string> propertyKeys;
    std::vector<std::string> unknownSlotLines;
    for (const auto& [key, text] : properties)
    {
        // The material writer accepts UTF-8 text only, and the message does not repeat the key.
        if (!IsValidUtf8(key))
        {
            outError = "a line's key is not valid UTF-8 text.";
            return false;
        }
        const std::optional<std::string> slot = TextureSlotName(key);
        if (!slot)
            propertyKeys.push_back(key);
        else if (textureSlots && std::ranges::find(slotNames, *slot) == slotNames.end())
            unknownSlotLines.push_back(Rendering::UnknownKeySentence(key, lineNames));
    }
    std::vector<std::string> unknownKeys = Rendering::UnknownKeyLines(propertyKeys, lineNames, nullptr);
    unknownKeys.insert(unknownKeys.end(), unknownSlotLines.begin(), unknownSlotLines.end());
    std::ranges::sort(unknownKeys);
    if (!unknownKeys.empty())
    {
        outError = Join(unknownKeys, " ");
        return false;
    }
    outDocument.properties.clear();
    for (const auto& [key, text] : properties)
    {
        SceneValue value;
        const bool parsed = ParseValue(text, value);
        if (const std::optional<std::string> slot = TextureSlotName(key))
        {
            const std::optional<GUID> texture = parsed ? ReadTextureReference(ctx, value) : std::nullopt;
            if (!texture)
            {
                outError = "texture '" + *slot +
                           "' is not a texture reference such as [path=\"Textures/Albedo.png\" guid=\"<texture guid>\"].";
                return false;
            }
            outDocument.textures[*slot] = texture->ToString();
            continue;
        }

        std::optional<MaterialValue> property = parsed ? ToMaterialValue(value) : std::nullopt;
        if (!property)
        {
            outError = "property '" + key + "' is not true or false, a number or numbers in parentheses such as (1, 0, 0).";
            return false;
        }
        outDocument.properties[key] = std::move(*property);
    }
    return true;
}
} // namespace

SceneEngineEmbedMaterializer::SceneEngineEmbedMaterializer(AssetManager& assets)
    : m_Assets(assets)
{
}

bool SceneEngineEmbedMaterializer::Materialize(const SceneReadContext& ctx,
                                               const GUID& embedGuid,
                                               std::string_view embedId,
                                               AssetType assetType,
                                               std::string_view embedTypeName,
                                               const std::unordered_map<std::string, std::string>& properties,
                                               AssetReference& outRef,
                                               std::string* outError)
{
    if (assetType != AssetType::Material)
    {
        if (outError)
            *outError = "Embed materializer does not support asset type '" + std::string(embedTypeName) + "'";
        return false;
    }

    // If already registered as loaded, just return a reference.
    if (m_Assets.IsAssetLoaded(embedGuid))
    {
        outRef = AssetReference(embedGuid, assetType, ("<embed:" + std::string(embedId) + ">"));
        return true;
    }

    const std::string sceneFileName = PathToUtf8(ctx.SceneFile->filename());
    // The material writer accepts UTF-8 text only, and the message does not repeat the id.
    if (!IsValidUtf8(embedId))
    {
        if (outError)
            *outError = "An embedded material in '" + sceneFileName + "' does not load: its id is not valid UTF-8 text.";
        return false;
    }
    const std::string refusalPrefix =
        "Embedded material '" + std::string(embedId) + "' in '" + sceneFileName + "' does not load: ";
    MaterialDocument document;
    std::string buildError;
    if (!BuildEmbeddedMaterialDocument(ctx, m_Assets, embedId, properties, document, buildError))
    {
        if (outError)
            *outError = refusalPrefix + buildError;
        return false;
    }

    // The editor's material writer gives the text, so the material load reads the embed as it reads a .material file.
    const std::string text = SerializeMaterialDocument(document).dump();
    auto asset = MakeShared<MaterialAsset>(embedGuid, std::filesystem::path("<embed>"));
    if (!asset->LoadFromData(std::span(reinterpret_cast<const uint8*>(text.data()), text.size())))
    {
        if (outError)
        {
            const auto& errors = asset->GetErrors();
            *outError = refusalPrefix + (errors.empty() ? std::string("the material load refused it.") : errors.front());
        }
        return false;
    }
    asset->PostLoad();

    m_Assets.RegisterLoadedAsset(embedGuid, asset);
    Logger::Log::Debug("Materialized embedded material asset {} (id='{}')", embedGuid.ToString(), std::string(embedId));

    outRef = AssetReference(embedGuid, assetType, ("<embed:" + std::string(embedId) + ">"));
    return true;
}

} // namespace GameEngine::Scene
