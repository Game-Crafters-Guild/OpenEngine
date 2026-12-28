#pragma once

// The texture files that an FBX model's materials read, as LoadFBX finds them. The model parser records each one
// as a reference of the model, and the package cook ships its payload or its source, so both agree with the load
// on each file and slot.

#include "Types/Types.h"

#include <filesystem>
#include <string>

struct ufbx_blend_channel;

namespace GameEngine::FbxImport
{
/// The name LoadFBX and the FBX clip path give the blend shape of `channel`, the channel at `channelIndex` among
/// the channels of its mesh (from 0, every channel of each blend deformer in order): the channel's name, else
/// its shape's name, else "morph_<channelIndex>".
String BlendShapeName(const ufbx_blend_channel& channel, size_t channelIndex);

/// A texture file that an FBX material reads, as LoadFBX finds it.
struct TextureFileUse
{
    uint32 MaterialIndex = 0;    // The material's index in the model file.
    std::string Map;             // The material map that names the file: a material slot (albedoMap, normalMap, ...), opacity or specularColor.
    bool FillsSlot = false;      // Map is a material slot. LoadFBX merges an opacity map into the albedo's alpha, and the bridge binds no specularColor.
    std::filesystem::path Path;  // The file that LoadFBX finds, or with OutsideProject the file outside the project that it does not read.
    bool ReadsSource = false;    // The source must ship: LoadFBX decodes the file (an alpha merge input) or finds it only by a folder search.
    bool OutsideProject = false; // Path is outside the project. The registry refuses it as a reference, and its warning names the fix.
};

/// The external texture files of an FBX model's materials. A tracked file loads as its TextureAsset unless it is an
/// alpha merge input. A file outside the project is in the list with OutsideProject set; embedded textures and files
/// that the search does not find are not. Empty for a file that is not an FBX or that does not parse.
Vector<TextureFileUse> ListTextureFileUses(const std::filesystem::path& modelPath);
} // namespace GameEngine::FbxImport
