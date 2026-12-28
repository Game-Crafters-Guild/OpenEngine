#pragma once

// Shader-byte loaders shared by the old-arm overlay path (SceneViewController)
// and the RenderGraph overlay declarations (SceneViewOverlaysRG). Each loader memoizes
// per process; the bytes never change after first load.

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine
{

namespace Rendering
{
enum class ShaderSourceKind : uint8_t;
}

/// Loads the vertex and the fragment stage of the shader package at `path`, in the form `kind` that the device
/// ingests. False when a stage is missing; `outError` then holds the loader's reason. Not memoized.
bool LoadShaderPackageStages(const char* path, Rendering::ShaderSourceKind kind, std::vector<uint8_t>& outVs,
                             std::vector<uint8_t>& outFs, std::string& outError);

// `kind` is the form the consuming device ingests
// (IDevice::PreferredShaderSource); the memoized bytes are the ones fed to
// pipeline creation.
bool LoadEditorLinesShaderBytes(Rendering::ShaderSourceKind kind,
                                std::vector<uint8_t>& outVs,
                                std::vector<uint8_t>& outFs);
bool LoadGizmoCompositeShaderBytes(std::vector<uint8_t>& outVs, std::vector<uint8_t>& outFs);
bool LoadSelectionOutlineShaderBytes(std::vector<uint8_t>& outVs, std::vector<uint8_t>& outFs);
bool LoadSelectionMaskShaderBytes(std::vector<uint8_t>& outVs, std::vector<uint8_t>& outFs);
bool LoadSelectionMaskAlphaShaderBytes(bool hasUv1, std::vector<uint8_t>& outVs, std::vector<uint8_t>& outFs);
bool LoadSelectionMaskSkinnedVertexBytes(std::vector<uint8_t>& outVs);

} // namespace GameEngine
