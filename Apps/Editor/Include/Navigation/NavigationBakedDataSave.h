#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace GameEngine
{
class AssetManager;
namespace ECS { class World; }
} // namespace GameEngine

namespace GameEngine::Editor
{

// Outcome of WriteNavigationBakedDataForSave: how many .navsurface files were written, a Markdown
// notice for the blocking dialog when any write failed (including any baking surfaces skipped in
// the same save), and a plain-text passive notice when only baking skips occurred.
struct NavigationBakedDataSaveReport
{
    uint32_t WrittenCount = 0;
    std::string FailureNoticeMarkdown;
    // The failure notice for a save that an action (a quit, a scene change) follows.
    std::string FailureNoticeBeforeActionMarkdown;
    std::string PassiveNotice;
};

// Zero-allocation fingerprint of the surface count and every mesh navigation surface's entity
// identity, bake phase, completed tile count, and total tile count.
// Display names are left out: the dialog blocks the panels, so only a script or the debug server can rename a surface while it is open.
uint64_t ComputeNavigationBakeStateDigest(ECS::World& world, std::size_t surfaceCount);

// Markdown prompt body for a save-before-action dialog when one or more mesh navigation surfaces
// that a save of `world` writes are still baking; empty when none are baking.
std::string FormatBakingNavigationPromptMarkdown(ECS::World& world, std::string_view baseMessage);

// The scene save's navigation step: writes each baked mesh surface's tiles (.navsurface) beside
// the scene and points the surface's BakedData at the file, so the saved scene loads its tiles
// instead of baking them. The file is named after the scene and the surface's scene tag. A surface
// whose BakedData names this scene's file, which no other surface writes, rewrites it, and only when
// its bytes changed; a copied surface and a scene saved under a new name get their own. A surface
// that came with a subscene is left alone: a save of its own scene writes its data. Called before
// the scene file is written, so the reference is saved with it.
NavigationBakedDataSaveReport WriteNavigationBakedDataForSave(ECS::World& world,
                                                              const std::filesystem::path& scenePath,
                                                              AssetManager& assets);

} // namespace GameEngine::Editor
