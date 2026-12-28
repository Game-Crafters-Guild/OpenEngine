#pragma once

#include "AssetCore/AssetRegistry.h"
#include "Assets/AssetRegistry.h"

#include <filesystem>

namespace GameEngine
{

// Registers the editor's asset type factory for UI layouts; the core registers graphs. A UIStyle asset comes from
// UIStyleAssetParser, which gives a UI module control sheet its cascade origin.
void RegisterEditorAssetTypes(AssetTypeRegistry& typeRegistry);

// The editor's own mount at `root`: identity derived from each path, no store, and Icons/ and UI/
// declared as interface folders, so an asset picker lists the content the engine ships and not
// the editor's icons, layouts and style sheets.
AssetSourceDesc MakeEditorAssetSource(const std::filesystem::path& root);

} // namespace GameEngine
