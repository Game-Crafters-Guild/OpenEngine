#pragma once

#include "Types/Types.h"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
class AssetRegistry;
class EditorOnlyComponentNames;
class ParserRegistry;
struct AssetManifest;
struct TexturePackageCookStats;
class TextureCookWorkers;

/// The build's cook of the content it staged: strips the components that `editorOnly` names from the staged
/// scenes (StripEditorOnlyComponentsFromStagedScenes), bakes the staged textures from the tree's
/// `.assetmanifest` (StagePackagedTextureCooks, spread across `textureWorkers` when
/// given, the manifest parsed on `manifestParsePool` when given), then rewrites every asset whose
/// parser has a packaged form (CookStagedAssets). Returns false at the first failure, with `error`
/// naming it, and when `cancelRequested` returns true; the build then fails and publishes nothing.
/// `replacedTextureSources` gets each staged texture source that a payload replaced, for PackStagedContent.
bool CookStagedContent(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                       const AssetRegistry& registry, const ParserRegistry& parsers,
                       const EditorOnlyComponentNames& editorOnly, TextureCookWorkers* textureWorkers,
                       JobSystem::WorkStealingThreadPool* manifestParsePool,
                       const std::function<bool()>& cancelRequested, TexturePackageCookStats& textureStats,
                       std::vector<std::filesystem::path>& replacedTextureSources, std::string& error);

/// Rewrites every staged asset whose parser has a packaged form (AssetParser::CookForPackage)
/// in place, under `contentRoot`, the directory the manifest's output paths are relative to.
/// An asset whose parser keeps the authored form, or that no parser reads, stays as staged.
/// Returns false at the first asset that cannot cook, with `error` naming the asset and the
/// reason, and when `cancelRequested` returns true, with `error` left empty; the build then
/// fails and publishes nothing.
bool CookStagedAssets(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                      const ParserRegistry& parsers, const std::function<bool()>& cancelRequested,
                      std::string& error);

/// Packs into `<contentRoot>/Content.gepak` the shader cache, `lodCaches`, the Tex folders, the cooked terrain folder,
/// the engine files a Player opens by name and the impostor folder, the manifest's Packed entries but a library, a
/// license or a file in a bundle folder (StagedAssetPlacements), and each shader file that is no Loose manifest entry;
/// then removes what it packed, the stage stamp and the folders left empty. Writes no archive when nothing packs; false
/// with `error` naming what failed.
/// An entry whose staged file is in `replacedTextureSources` (CookStagedContent) ships as its packed payload; any other
/// Packed entry with no staged file fails the pack.
bool PackStagedContent(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                       const std::vector<std::filesystem::path>& replacedTextureSources,
                       const std::vector<std::filesystem::path>& lodCaches, std::string& error);
} // namespace GameEngine
