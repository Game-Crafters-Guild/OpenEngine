#pragma once

#include "AssetCore/GUID.h"
#include "Assets/PackagedTexturePayload.h"
#include "Assets/TextureCook.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

// What a texture load decodes and cooks: the plan its steps (TextureAssetLoadStep.cpp) resolve and its decode
// (TextureAsset.cpp) takes.
namespace GameEngine
{

// How LoadFromData decodes a texture's bytes. Only a Source decode goes through the import
// cook (TryLoadViaCook), so only it has cooked artifacts for the reader to read first.
enum class TextureBytesDecoder
{
    Ktx,
    Svg,
    Source,
};

// A cooked artifact a load adopts, and the normal-variance companion it adopts it with
// (HasNormalVarianceCompanion); the companion path is empty when it has none.
struct TextureCookArtifact
{
    std::filesystem::path Path;
    std::filesystem::path VarianceCompanion;
};

enum class TextureCookResolution
{
    NotRegistered,          // the registry has no path for the GUID: raw decode
    InvalidCoverage,        // the alpha coverage policy does not parse: no raw fallback
    RawDecode,              // the cook is disabled, unavailable, or would change nothing
    NoCacheRoot,            // no derived-cache root to cook into: raw decode
    PackagedWithoutPayload, // a package's texture that carries no payload: raw decode
    SourceUnreadable,       // the source cannot be read for its content hash: raw decode
    Cook,                   // adopt one of Artifacts, or cook on a miss
};

// What a cooking load of one source adopts and cooks.
struct TextureCookPlan
{
    TextureCookInputs Inputs;
    std::string CoverageError;
    // The artifacts a load adopts, in order; on a miss it cooks MissOutput into the last.
    Vector<TextureCookArtifact> Artifacts;
    TextureCookOutput MissOutput = TextureCookOutput::Uncompressed;
    bool CooksOnMiss = false;
};

// A cook plan and how it resolved: the plan a decode takes from its load's steps.
struct ResolvedTextureCookPlan
{
    TextureCookResolution Resolution = TextureCookResolution::NotRegistered;
    TextureCookPlan Plan;
};

// How LoadFromData decodes the bytes of a texture with the lowercase extension `extensionLower`.
TextureBytesDecoder TextureBytesDecoderFor(const String& extensionLower);

// True when the settings of the texture `guid` call for a normal-variance companion beside
// a BC5 payload.
bool SettingsCallForVarianceCompanion(const TextureMetaLookup& meta, const GUID& guid);

// `sourceHash` gives the source's content hash; it runs only when the plan names artifacts.
TextureCookResolution ResolveTextureCookPlan(const TextureMetaLookup& meta, const GUID& guid,
                                             const String& extensionLower,
                                             [[maybe_unused]] FunctionRef<std::optional<uint64>()> sourceHash,
                                             TextureCookPlan& plan);

// The plan of the image that the model `modelGuid` embeds, whose artifacts `artifactGuid` names. A package
// does not cook: the plan names the payload that its export wrote (StagePackagedTextureCooks).
TextureCookResolution ResolveEmbeddedTextureCookPlan(const AssetRegistry& registry, const GUID& artifactGuid,
                                                     const String& extensionLower, const GUID& modelGuid,
                                                     uint64 contentHash, const TextureCookInputs& inputs,
                                                     TextureCookPlan& plan);

} // namespace GameEngine
