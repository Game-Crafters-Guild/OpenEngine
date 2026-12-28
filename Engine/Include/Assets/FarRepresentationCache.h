#pragma once

// The far form cache (.gefar): the baked maps of one model drawn with one combination of materials.
// Little-endian, magic and version, written through a temporary file, and read with every bound checked.

#include "AssetCore/GUID.h"
#include "Engine/Rendering/LodProjectSettings.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine
{

class AssetManager;
class AssetRegistry;
class ModelAsset;

/// Bump when the bake changes what it writes for the same inputs: the capture shape, the frame grid,
/// the finish, the encoder settings, the match check. Folded into the config hash, so every older file misses.
inline constexpr uint32 kFarBakeVersion = 8u;

/// The inputs of the match check's ladder of sizes (designs/rendering/far-representation.md, 2f). Size k is
/// SwitchSizePx * 2^(k / StepsPerOctave), from k = TopStep down to the last size at or above FloorPx.
struct FarMatchLadderSpec
{
    /// The density budget of the anchor's tier, in triangles per covered pixel (kLodDensityBudgetHigh).
    float DensityBudget = 0.0f;
    int32 TopStep = 0;
    uint32 StepsPerOctave = 0;
    float FloorPx = 0.0f;
    /// Moves when the set of directions that the check scores changes.
    uint32 DirectionSetVersion = 0;
};

/// The ladder that every bake checks: the High tier's budget, from the Low tier's size (two steps above the
/// anchor) down to 24 px, four steps per octave, the first set of 82 directions.
inline constexpr FarMatchLadderSpec kFarMatchLadder{Rendering::kLodDensityBudgetHigh, 2, 4u, 24.0f, 1u};

/// The project's level inputs that pick each part's mesh level at the switch (FarSwitchLevel): the selection mode and
/// the factors of a Game view of the LOD reference height (RenderServices::ComputeClassSseScales). The defaults are
/// those of a project with default LOD settings.
struct FarLevelReference
{
    Rendering::LodSelectionMode Mode = Rendering::LodSelectionMode::Sse;
    /// The screen-space-error factors of the default and the tight class, in coverage per threshold unit.
    float SseToCoverage =
        Rendering::LodSseThresholdToCoverage(Rendering::kLodSseFallbackViewportH, Rendering::kDefaultLodErrorBudgetPx);
    float SseToCoverageTight =
        Rendering::LodSseThresholdToCoverage(Rendering::kLodSseFallbackViewportH,
                                             Rendering::kDefaultLodErrorBudgetPx *
                                                 Rendering::kDefaultLodSkinnedBudgetScale);
    /// The view's density budget in triangles per pixel (ViewLodPolicy::EffectiveDensityBudget): the Triangle Density
    /// Limit times kDefaultLodErrorBudgetPx over the error budget. 0 is off.
    float DensityBudget = Rendering::LodProjectSettings::kDefaultLodDensityBudget;

    bool operator==(const FarLevelReference&) const = default;
};

/// The most ladder sizes a record holds.
inline constexpr uint32 kFarMatchMaxSizes = 32u;

/// The directions that the match check scores at each size (FarMatchDirections).
inline constexpr uint32 kFarMatchDirectionCount = 82u;

/// The worst scores of the match check at one ladder size, over the directions it scored. Each direction is
/// an index into the check's direction set.
struct FarMatchSizeRecord
{
    float SizePx = 0.0f;
    /// M1, the lowest tolerant coverage overlap.
    float TolerantOverlap = 1.0f;
    uint32 TolerantOverlapDirection = 0;
    /// M2, the lowest plain coverage overlap.
    float Overlap = 1.0f;
    uint32 OverlapDirection = 0;
    /// M3, the covered luminance difference of the largest magnitude, signed: negative when darker.
    float Luminance = 0.0f;
    uint32 LuminanceDirection = 0;
    /// The directions where both images cover fewer pixels than the check scores.
    uint32 Unscored = 0;
    /// The coverage density difference of the largest magnitude, signed: negative when sparser.
    float Density = 0.0f;
    uint32 DensityDirection = 0;
    /// The lowest share of the mesh's thin coverage that the far form keeps.
    float ThinPartsKept = 1.0f;
    uint32 ThinPartsKeptDirection = 0;

    bool operator==(const FarMatchSizeRecord&) const = default;
};

/// What the match check of a far form measured: its ladder, the worst scores of each size from the largest to
/// the smallest, and M4 at the anchor. An empty ladder means that the anchor is so small that every size of the
/// ladder is under the floor, so nothing was checked.
struct FarMatchRecord
{
    /// The anchor: the High tier's switch size (FarFormSwitch::SizePx).
    float SwitchSizePx = 0.0f;
    uint32 StepsPerOctave = 0;
    float FloorPx = 0.0f;
    Vector<FarMatchSizeRecord> Sizes;
    /// M4 at the ladder size of the anchor: the difference of the diffuse light share, far form minus mesh, of the
    /// largest magnitude over the four light directions, in shares of full light, and its direction.
    float NormalResponse = 0.0f;
    uint32 NormalResponseDirection = 0;

    bool operator==(const FarMatchRecord&) const = default;
};

/// The materials a far form is drawn with: per submesh of the model, in submesh order, the material
/// GUID of the part that draws it, or null where no part draws the submesh.
struct FarCombination
{
    Vector<GUID> Materials;

    bool operator==(const FarCombination&) const = default;
};

/// The frame count of the full-sphere grid, and the largest a layout may have.
inline constexpr uint32 kFarFormFrameCount = 16u;
/// The smallest and the largest frame side in texels; a frame side is a power of two between them.
inline constexpr uint32 kFarFormSmallestFrameSize = 4u;
inline constexpr uint32 kFarFormLargestFrameSize = 256u;

/// The directions whose extreme vertex a far form stores per drawn submesh: the 26 directions from the center of a
/// cube to its faces, edges and corners.
inline constexpr uint32 kFarFormReachPointCount = 26u;

/// The extreme LOD0 vertices of one drawn submesh, in the mesh's own frame: for each of the 26 directions, the vertex
/// farthest along it (MeasureFarFormPartReach). A part where the model puts it has every point inside the far form's
/// sphere, because the points are vertices that the sphere was fitted to.
struct FarFormPartReach
{
    uint32 Submesh = 0;
    std::array<Mathematics::Vector3, kFarFormReachPointCount> Points{};
};

/// The frame layout of a far form's atlas: FrameCount x FrameCount frames of FrameSize texels over the
/// full sphere of directions (octahedral_frames.glsl), each frame's chain stopping at 4 texels.
struct FarFormLayout
{
    uint32 FrameCount = kFarFormFrameCount;
    uint32 FrameSize = 128;
    uint32 MipCount = 0;
    /// The sphere that every frame is fitted to, in the model's own frame.
    Mathematics::Vector3 SphereCenter;
    float SphereRadius = 0.0f;
    /// Per drawn submesh with vertices, in submesh order, its extreme LOD0 vertices. The file stores them after the
    /// maps, so a read of the header alone leaves this empty.
    Vector<FarFormPartReach> Parts;
};

/// Levels of one frame's chain from frameSize down to 4 texels, so no BC7 block straddles two frames.
/// frameSize is a power of two >= 4.
uint32 FarFormMipCount(uint32 frameSize);

/// The bytes of atlas level `level` of a valid layout in a format of 16 bytes per block (BC7 for maps 0 and 1, BC5 for
/// map 2): FrameCount frames of (FrameSize >> level) texels on a side.
uint64 FarFormAtlasLevelBytes(const FarFormLayout& layout, uint32 level);

/// The BC4 bytes of level `level` of the transmission map (map 3) of a valid layout: half of FarFormAtlasLevelBytes.
uint64 FarFormTransmissionLevelBytes(const FarFormLayout& layout, uint32 level);

/// The smallest frame side that a far form takes from its switch size.
inline constexpr uint32 kFarFormSmallestSwitchFrameSize = 32u;

/// Where a far form takes over from its mesh at the High quality tier, and the frame side it bakes for that.
struct FarFormSwitch
{
    /// The triangles of the coarsest configured level of each drawn submesh, counted once per node that places it.
    uint64 Triangles = 0;
    /// The diameter in pixels of the projected sphere below which those triangles exceed the High tier's density
    /// budget (LodDensityDiameterPx); 0 when the combination draws no triangle.
    float SizePx = 0.0f;
    /// The next power of two at or above SizePx, from kFarFormSmallestSwitchFrameSize to kFarFormLargestFrameSize;
    /// 0 until measured.
    uint32 FrameSize = 0;
};

/// The switch of the far form of `model` drawn with `combination`. A submesh's coarsest configured level is
/// the last one before its continuation levels that its GPU chain holds (ResolveMeshLODGeometry): the density budget
/// does not reach a continuation level.
FarFormSwitch MeasureFarFormSwitch(const ModelAsset& model, const FarCombination& combination);

/// The extreme LOD0 vertices of each submesh that `combination` draws and that has vertices, in submesh order.
Vector<FarFormPartReach> MeasureFarFormPartReach(const ModelAsset& model, const FarCombination& combination);

/// The key a far form file is stored under. Each row is a 64-bit hash (3d).
struct FarFormKey
{
    uint64 Identity = 0; ///< the model and its combination (ComputeFarIdentityHash)
    uint64 Source = 0;   ///< the bytes the pixels come from (ComputeFarSourceHash)
    uint64 Shader = 0;   ///< the capture programs the bake and its check draw with (ComputeFarShaderHash)
    uint64 Config = 0;   ///< the layout, the bake version, the ladder and the model's import (ComputeFarConfigHash)

    bool operator==(const FarFormKey&) const = default;
};

/// One asset a far form's pixels depend on: its GUID, the hash of its bytes, and the hash of its
/// import settings (a texture's cook settings; 0 for an asset with none).
struct FarSourceInput
{
    GUID Asset;
    uint64 ContentHash = 0;
    uint64 SettingsHash = 0;
};

/// The Identity row: the model's GUID, the submesh count and each submesh's material GUID or null.
uint64 ComputeFarIdentityHash(const GUID& model, const FarCombination& combination);

/// The Source row: the model's source bytes and every input, in GUID order whatever order they come in.
uint64 ComputeFarSourceHash(uint64 modelSourceHash, std::span<const FarSourceInput> inputs);

/// The Shader row: the content key of each drawn submesh's capture program, in submesh order
/// (PipelineVariantCache::ComputeCaptureProgramKey), then the key of the impostor surface's capture program that
/// the match check draws the far card with, so an edit of a surface or an include it reads is a new key.
uint64 ComputeFarShaderHash(std::span<const std::string> programKeys, const std::string& impostorProgramKey);

/// The Config row: the layout's frame count and frame size, the bake version, the inputs of the match check's
/// ladder, the level inputs of the switch, the hash of the drawn submeshes' level chains (ComputeFarLevelChainHash),
/// and the model's parse-options hash when it is not 0, as the .gelod config hash folds it (ComputeLodConfigHash).
uint64 ComputeFarConfigHash(const FarFormLayout& layout, uint64 parseOptionsHash, uint64 levelChainHash,
                            const FarMatchLadderSpec& ladder, const FarLevelReference& levels);

/// The content of every submesh that `combination` draws, each level of its chain included
/// (ComputeMeshContentHash), in submesh order. The bake and the match check draw the level of the switch, and the
/// model's level settings change the levels with the same source bytes.
uint64 ComputeFarLevelChainHash(const ModelAsset& model, const FarCombination& combination);

/// The Source row's inputs: each registered material and the closure of the fresh edges of the model and
/// those materials, with each file's hash and a texture's import settings (the model's own bytes are folded
/// apart). False with `error` naming the asset when a registered input cannot be read.
bool CollectFarSourceInputs(AssetRegistry& registry, const GUID& model, const FarCombination& combination,
                            Vector<FarSourceInput>& inputs, std::string& error);

/// The baked maps: for each map, the block-compressed bytes of each atlas mip level, finest first.
struct FarFormMaps
{
    /// BC7: base color, sRGB (RGB), and coverage (A).
    Vector<Vector<uint8>> Map0;
    /// BC7: x and y of the mean normal (RG), the depth from the frame's front (B) and roughness (A). The mean normal is
    /// the unnormalized mean of the unit normals under the texel in the frame's own axes (right, up, toward the frame's
    /// eye), each component signed with 0.5 as zero; its length is Lm.
    Vector<Vector<uint8>> Map1;
    /// BC5: the material's ambient occlusion (R) and z of the mean normal (G).
    Vector<Vector<uint8>> Map2;
    /// BC4: the material's transmission share (R). Empty for a form whose materials let no light through.
    Vector<Vector<uint8>> Map3;
};

/// What a far form file holds.
struct FarFormFile
{
    GUID Model;
    FarCombination Combination;
    FarFormKey Key;
    FarFormLayout Layout;
    FarMatchRecord Match;
    FarFormMaps Maps;
};

/// The outcome of a read. Anything other than Hit means "bake again" and leaves the output untouched.
enum class FarFormStatus : uint8
{
    Hit,
    Missing,             ///< no file, or it cannot be read
    FormatMismatch,      ///< wrong magic or format version
    KeyMismatch,         ///< a row of the stored key differs from the expected key
    CombinationMismatch, ///< the stored model or combination differs from the one asked for
    Corrupt,             ///< truncated, a layout out of bounds, or a size that does not match the layout
};

/// Why a read did not hit, in words that end a sentence such as "The file does not read: <words>."
std::string_view FarFormStatusWords(FarFormStatus status);

/// Writes `file` to `path` through a temporary file and a rename. False on any failure; `path` is left as it was.
bool WriteFarFormFile(const std::filesystem::path& path, const FarFormFile& file);

/// Reads and checks a far form file. The stored model and combination must equal the ones asked for, and
/// with `expectKey` (the editor) every row of the stored key must equal it; without (a packaged Player)
/// the file's own key is trusted, as for .gelod. Every size is checked against the layout. `out` is set
/// only on Hit.
FarFormStatus ReadFarFormFile(const std::filesystem::path& path, const GUID& model, const FarCombination& combination,
                              const FarFormKey* expectKey, FarFormFile& out);

/// The checks of ReadFarFormFile on the header alone: format, model, combination, key, layout and match record.
/// Reads no map, so a cache hit costs a few hundred bytes; Hit does not prove that the maps are whole. `match` is
/// set only on Hit.
FarFormStatus ReadFarFormHeader(const std::filesystem::path& path, const GUID& model, const FarCombination& combination,
                                const FarFormKey* expectKey, FarMatchRecord& match);

/// What CheckFarFormFile found: the status, and on Hit the file's key and match record.
struct FarFormFileCheck
{
    FarFormStatus Status = FarFormStatus::Missing;
    FarFormKey Key;
    FarMatchRecord Match;
};

/// The checks of ReadFarFormHeader, and the file's size against the size that its layout gives, so a file cut after
/// its header is Corrupt. Reads no map: the check of a shipped file before a Player uses it.
FarFormFileCheck CheckFarFormFile(const std::filesystem::path& path, const GUID& model, const FarCombination& combination,
                                  const FarFormKey* expectKey);

/// The editor's file of a far form: `<cache root>/Far/<model>-<identity>-<source>-<config>.gefar`, under the
/// model's derived-artifact cache root. Empty when the model's source may not cook on a miss
/// (AssetRegistry::GetDerivedArtifactPolicy) or has no cache root.
std::optional<std::filesystem::path> EditorFarFormFile(AssetManager& assetManager, const GUID& model,
                                                       const FarFormKey& key);

/// The extension of a far form file.
inline constexpr std::string_view kFarFormFileExtension = ".gefar";

/// The start of every editor file name of the far form of `model` and `identity` (EditorFarFormFile).
std::string FarFormFilePrefix(const GUID& model, uint64 identity);

/// Removes the far form files beside `kept` that it supersedes: the .gefar files of `model` and `identity` under
/// another source or config. Files of other far forms and temporary files stay. Removes nothing when `kept` is not on
/// disk, and nothing more once `generation` differs from `keptGeneration` (a newer file of the far form became
/// current); the check runs before each removal. A file open elsewhere stays. File I/O: never on the frame thread.
void RemoveSupersededFarFormFiles(const std::filesystem::path& kept, const GUID& model, uint64 identity,
                                  const std::atomic<uint64>& generation, uint64 keptGeneration);

/// The far form of `model` drawn with `combination` in words, by file name: "tree.glb with Bark.material and
/// Leaves.material", or the model alone for no material. An asset that the registry does not hold is named by its GUID.
std::string DescribeFarForm(const AssetRegistry& registry, const GUID& model, const FarCombination& combination);

/// A packaged game's file of a far form: `<asset root>/.far/<model>-<identity>.gefar`. The build writes it, and a
/// Player checks it against the key that the list of built combinations holds (CheckFarFormFile).
std::filesystem::path PackagedFarFormFile(const std::filesystem::path& assetRoot, const GUID& model, uint64 identity);

/// What the build did with one far form of the built content.
enum class FarFormBuildState : uint8
{
    Packed,  ///< its file is in the package
    NoMatch, ///< its match check finds no size under any preset, so it never draws; its file is not packed
    NotFar,  ///< no placement of it in the built scenes can be seen below its switch size, so it is not baked or packed
};

/// One far form of the built content, as the list of built combinations holds it.
struct FarFormBuildEntry
{
    GUID Model;
    FarCombination Combination;
    /// The key of the packed file, which a Player expects when it checks the file.
    FarFormKey Key;
    /// Its placements in the built platform's scenes: the rank of the far form among its model's (3h).
    uint32 Placements = 0;
    FarFormBuildState State = FarFormBuildState::Packed;

    bool operator==(const FarFormBuildEntry&) const = default;
};

/// The list of built combinations of a packaged game: `<asset root>/.far/built.gefarlist`. The build always writes it.
std::filesystem::path FarFormBuildListFile(const std::filesystem::path& assetRoot);

/// Writes `entries` to `path` through a temporary file and a rename. False on any failure.
bool WriteFarFormBuildList(const std::filesystem::path& path, std::span<const FarFormBuildEntry> entries);

/// What ReadFarFormBuildList found.
enum class FarFormBuildListStatus : uint8
{
    Read,
    Missing, ///< no file: the editor's asset root, or content built with no list
    Damaged, ///< a file that is not a whole list of this format and version
};

/// Reads the list at `path` into `entries`; `entries` is set only on Read.
FarFormBuildListStatus ReadFarFormBuildList(const std::filesystem::path& path, Vector<FarFormBuildEntry>& entries);

} // namespace GameEngine
