#pragma once

#include "Assets/AssetRegistry.h"
#include "Scripting/ScriptsConfig.h"

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine {

// The shipped (packaged) game layout, detected as a POSITIVE signal from what
// the build pipeline stages in the content root: game.config AND the staged
// asset-identity manifest (Assets/.assetmanifest). Dev runs (repo layouts,
// --asset-root project runs) never stage both together, so they never detect
// as packaged. Detection runs in the Player BEFORE engine/script
// initialization so packaged behavior (prebuilt-only scripts, no csproj
// generation, no dotnet, index-based package mounts) is decided up front,
// never inferred mid-flight from which files happen to load.
struct PackagedGameLayout
{
    bool IsPackaged = false;

    // Directory holding game.config + Assets/: ApplicationPaths::InstallContentRootFor
    // the executable directory (the exe dir on Windows/Linux, Contents/Resources
    // inside a mac bundle).
    std::filesystem::path ContentRoot;

    // game.config scriptAssemblyPath resolved against ContentRoot, or, in a development run whose
    // game.config names none, the project's editor-built assembly when it exists. Empty: no C# scripts.
    std::filesystem::path PrebuiltScriptAssembly;
    bool PrebuiltScriptAssemblyExists = false;
};

// The project folder of a run: the folder that holds its resolved asset root, the same with and
// without a trailing separator. Its packages, native scripts and C# scripts load from there.
std::filesystem::path ProjectRootForAssetRoot(const std::filesystem::path& assetRoot);

// Detect the packaged layout rooted at `contentRoot`. `scriptAssemblyPath` is game.config's value
// verbatim (may be empty or relative); `developmentAssetRoot` is the resolved --asset-root, or empty.
// A layout that is not packaged and names no assembly takes the project's editor-built assembly.
PackagedGameLayout DetectPackagedGameLayout(const std::filesystem::path& contentRoot,
                                            const std::string& scriptAssemblyPath,
                                            const std::filesystem::path& developmentAssetRoot);

// The Player's ScriptsConfig for a detected layout: it loads only the layout's existing assembly and
// turns off every compile and project-generation path; with no such assembly the CLR stays off.
// `useNativeAOT` turns the CLR off and sets nativeAot, which keeps a ScriptManager for the main-thread queue.
ScriptsConfig BuildPlayerScriptsConfig(const PackagedGameLayout& layout, bool useNativeAOT);

// True when the Player must register ManagedSystemBridge so C# GameSystems tick
// each frame. Covers BOTH script modes: NativeAOT (CLR off, bridge loads the
// native library) and CoreCLR packaged mode (prebuilt assembly loaded, bridge
// resolves GameSystemRunnerExports). The editor never uses this — there
// PlayModeDriver owns the managed tick. Without the bridge a packaged CoreCLR
// game loads its script assembly (module initializers run) but no GameSystem
// ever receives OnCreate/OnUpdate.
bool PlayerNeedsManagedSystemBridge(const ScriptsConfig& config, bool useNativeAOT);

// The Player's 'editor' asset source for a run whose project mount roots at
// `projectAssetsRoot`, with the runtime-staged engine assets at
// `stagedAssetsRoot`, the install assets root (ApplicationPaths::GetInstallAssetsRoot).
// Three layouts:
//  - distinct staged root: a real second mount (dev --asset-root run; engine
//    shaders/defaults ship in the install assets root, project content elsewhere);
//  - same root, dev layout: an alias-only mount (no scan, no watcher) so
//    `editor:`-pinned paths keep resolving without duplicate scans;
//  - same root, packaged layout (Assets/.assetmanifest): nullopt. Build
//    staging fuses editor-owned content flat into Assets/, and the packaged
//    manifest mount rejects overlapping roots, so a same-root 'editor'
//    source would be refused at registration; callers fall back to the
//    project mount instead.
std::optional<AssetSourceDesc> BuildPlayerEditorSourceDesc(
    const std::filesystem::path& projectAssetsRoot,
    const std::filesystem::path& stagedAssetsRoot);

} // namespace GameEngine
