#pragma once

// The import's bake of the morph defaults that an entity cannot drive. The glTF and FBX loaders call it before
// they store a mesh.

#include "Types/Types.h"

#include <cstddef>
#include <filesystem>
#include <limits>
#include <string_view>

namespace GameEngine
{

struct Mesh;

// Folded into a file's parse-options hash when its import bakes default weights into a base shape, so the
// cooked LODs and far forms of the old shape are not read for it.
inline constexpr uint8 kUndrivenMorphDefaultsBakedSalt = 1u;

// Puts the default weights of the morph targets from `drivenTargetCount` on (finite: the loader reads others as
// 0) into the base vertices of `mesh`, as CreateMorphedMesh applies them, and sets those defaults to 0. An entity
// drives only the first `drivenTargetCount` targets. Returns true when the base vertices change.
bool BakeUndrivenMorphDefaults(Mesh& mesh, size_t drivenTargetCount);

// The meshes of one file with more morph targets than an entity drives (MorphTargetWeights::kMaxWeights), for
// the file's one log line.
struct UndrivenMorphTargets
{
    static constexpr size_t kNamesShown = 3u;

    size_t MeshCount = 0;
    size_t MostTargets = 0;
    String FirstNames;
    size_t NamesListed = 0;
    bool BaseShapeChanged = false;
    // The file's mesh counted last; the import walks the meshes in order.
    size_t LastCountedSourceMesh = std::numeric_limits<size_t>::max();
};

// Bakes the undriven default weights of `mesh` into its base shape and notes its undriven targets in
// `undriven`. The engine meshes made from one mesh of the file (glTF primitives, FBX material parts) share its
// targets, so file mesh `sourceMeshIndex` counts and names them once, whichever engine mesh the import keeps first.
void BakeAndNoteUndrivenMorphTargets(Mesh& mesh, size_t sourceMeshIndex, UndrivenMorphTargets& undriven);

// One warning for the file at `path` of format `format` ("glTF", "FBX") when `undriven` holds a mesh.
void ReportUndrivenMorphTargets(std::string_view format, const std::filesystem::path& path,
                                const UndrivenMorphTargets& undriven);

} // namespace GameEngine
