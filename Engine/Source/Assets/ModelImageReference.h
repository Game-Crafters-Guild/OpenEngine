#pragma once

// How a model importer refers to an image file: as the texture asset the AssetDatabase tracks, else as
// an image the model holds. LoadGLTF and LoadFBX share the rule; the glTF load step asks the registry only
// (FindTrackedGltfImageWithoutDisk).

#include "Assets/ModelAsset.h"

#include <filesystem>
#include <string>

namespace GameEngine::ModelImport
{
/// The GUID of the texture asset at `imagePath`. The engine's AssetManager registers a file that it
/// resolves and does not track yet. Null when there is no AssetManager or the path resolves to no asset.
/// In a package the source can be absent: the asset then loads from its cooked payload.
GUID FindTrackedImage(const std::filesystem::path& imagePath);

/// True when the AssetDatabase already tracks the file at the absolute `imagePath`. It registers
/// nothing, so a search can ask about paths that do not exist.
bool IsTrackedImage(const std::filesystem::path& imagePath);

/// A material texture reference for image `index`: the tracked asset's GUID when the image has one,
/// else "__embedded:<index>", which the texture service decodes from the model's own bytes.
std::string ImageTextureRef(const Vector<EmbeddedImage>& images, int index);
} // namespace GameEngine::ModelImport
