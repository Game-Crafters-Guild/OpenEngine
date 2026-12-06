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
class ParserRegistry;
struct AssetManifest;
struct TexturePackageCookStats;
class TextureCookWorkers;

/// The build's cook of the content it staged: strips the editor-only components from the staged
/// scenes (StripEditorOnlyComponentsFromStagedScenes), bakes the staged textures from the tree's
/// `.assetmanifest` (StagePackagedTextureCooks, spread across `textureWorkers` when
/// given, the manifest parsed on `manifestParsePool` when given), then rewrites every asset whose
/// parser has a packaged form (CookStagedAssets). Returns false at the first failure, with `error`
/// naming it, and when `cancelRequested` returns true; the build then fails and publishes nothing.
bool CookStagedContent(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                       const AssetRegistry& registry, const ParserRegistry& parsers,
                       TextureCookWorkers* textureWorkers,
                       JobSystem::WorkStealingThreadPool* manifestParsePool,
                       const std::function<bool()>& cancelRequested, TexturePackageCookStats& textureStats,
                       std::string& error);

/// Rewrites every staged asset whose parser has a packaged form (AssetParser::CookForPackage)
/// in place, under `contentRoot`, the directory the manifest's output paths are relative to.
/// An asset whose parser keeps the authored form, or that no parser reads, stays as staged.
/// Returns false at the first asset that cannot cook, with `error` naming the asset and the
/// reason, and when `cancelRequested` returns true, with `error` left empty; the build then
/// fails and publishes nothing.
bool CookStagedAssets(const std::filesystem::path& contentRoot, const AssetManifest& manifest,
                      const ParserRegistry& parsers, const std::function<bool()>& cancelRequested,
                      std::string& error);

/// Packs the shader cache folder `<contentRoot>/.Cache/Shaders` and `lodCaches` (files under `contentRoot`) into
/// `<contentRoot>/Content.gepak`, each at its path under `contentRoot`, then removes the loose files. With nothing to
/// pack it writes no archive. False with `error` naming the file that could not be packed, written or removed.
bool PackStagedContent(const std::filesystem::path& contentRoot,
                       const std::vector<std::filesystem::path>& lodCaches,
                       std::string& error);
} // namespace GameEngine
