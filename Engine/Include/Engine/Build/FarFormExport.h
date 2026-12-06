#pragma once

// The far forms that a build ships (designs/rendering/far-representation.md, 3f). The editor bakes them before the
// build and gives the cook step the current file of each; the cook step packs them beside the asset manifest, with the
// list of built combinations that a Player reads.

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{

/// One far form of the built content, as the editor resolved it before the build.
struct FarFormBuildInput
{
    GUID Model;
    FarCombination Combination;
    /// Its placements in the built platform's scenes, which rank it among its model's far forms (3h).
    uint32 Placements = 0;
    /// The model and its materials by file name, as an error names the far form.
    std::string Name;
    /// Its current file in the editor's cache; empty when its bake failed.
    std::filesystem::path File;
    /// Why its bake failed; empty when it baked.
    std::string Failure;
    /// No placement of it in the built content can be seen below its switch size: it has no file and is not baked.
    bool NotFar = false;
};

/// What ExportFarForms packed.
struct FarFormExportResult
{
    uint32 Packed = 0;
    uint32 NoMatch = 0;
    uint32 NotFar = 0;
    uint64 Bytes = 0;
    /// One line per far form that fails the build: its bake failed, or its file does not read.
    std::vector<std::string> Errors;
    /// One line per far form that the build does not bake because no placement can get far (NotFar), with the fix.
    std::vector<std::string> Warnings;
};

/// Packs `farForms` into `<contentRoot>/Assets/.far/` and writes the list of built combinations, also an empty one. It
/// lists a far form with no match as NoMatch and one that cannot get far as NotFar with a warning, and packs neither; a
/// failed bake or a file that does not read adds an error. Once `cancel` is set, it packs nothing more and writes no list.
FarFormExportResult ExportFarForms(const std::filesystem::path& contentRoot, std::span<const FarFormBuildInput> farForms,
                                   const std::atomic<bool>* cancel);

} // namespace GameEngine
