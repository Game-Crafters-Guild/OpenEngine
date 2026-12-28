#pragma once

#include "Types/Types.h"

#include <string_view>

namespace GameEngine {

/**
 * @brief The asset types supported by the engine, in enum order.
 *
 * This list is the single definition of the set. The AssetType enum,
 * AssetTypeToString and AssetTypeFromString are all generated from it, so
 * adding an entry here is the only edit a new type needs to round-trip through
 * the asset database. A second, hand-written list of the same types silently
 * disagrees with this one the moment a type is added — derive from the list
 * instead.
 *
 * Each entry is the enumerator and the type's name as a user reads it, in title
 * case with no "Asset" word (AssetTypeDisplayName): the Editor's asset picker
 * reads "Search <name> assets...".
 *
 * Entry order is the persisted enum value: append new types, never insert.
 */
#define GE_ASSET_TYPE_LIST(X) \
    X(Unknown, "") \
    X(Texture, "Texture") \
    X(CubeLut, "Cube LUT") \
    X(Model, "Model") \
    X(Audio, "Audio") \
    X(Script, "Script") \
    X(Scene, "Scene") \
    X(Material, "Material") \
    X(Shader, "Shader") \
    X(RenderPipeline, "Render Pipeline") \
    X(Font, "Font") \
    X(Animation, "Animation") \
    /* Named animation entries backed by GUID references (.animlib JSON) */ \
    X(AnimationLibrary, "Animation Library") \
    /* State machine / blend tree controller (.animcontroller JSON) */ \
    X(AnimationController, "Animation Controller") \
    /* 2D frame animation set (.spriteframes JSON) */ \
    X(SpriteFrames, "Sprite Frames") \
    /* Composite multi-track timeline (.timeline JSON, references Animation by GUID) */ \
    X(Timeline, "Timeline") \
    /* Lane-based clip arrangement (.clipset JSON, references Animation by GUID) */ \
    X(ClipSet, "Clip Set") \
    /* UI layout markup (typically .uxml; some .xml classify as UILayout after sniffing) */ \
    X(UILayout, "UI Layout") \
    /* UI stylesheet (typically .css/.uss) */ \
    X(UIStyle, "Style Sheet") \
    /* Node graph (game logic / material) */ \
    X(Graph, "Graph") \
    /* Generic XML documents (not necessarily UI) */ \
    X(XML, "XML") \
    /* Media formats */ \
    X(Video, "Video") \
    /* Navigation formats */ \
    X(NavigationGrid, "Navigation Grid") \
    /* Saved world-space ocean depth grid (.oceandepth) */ \
    X(OceanDepthCache, "Ocean Depth Cache") \
    /* Asset-backed ocean wave spectrum override (.oceanspectrum) */ \
    X(OceanWaveSpectrum, "Ocean Wave Spectrum") \
    /* Periodic CPU FFT collision frames (.oceanfft) */ \
    X(OceanFFTCollision, "Ocean FFT Collision") \
    /* Typed ocean simulation settings (.oceansettings) */ \
    X(OceanSettings, "Ocean Settings") \
    /* Live-linked renderer/surface preset (.oceanpreset) */ \
    X(OceanPreset, "Ocean Preset") \
    /* Humanoid retargeting: JSON-backed assets. \
       Canonical humanoid skeleton definition (.profile.json) */ \
    X(SkeletonProfile, "Skeleton Profile") \
    /* Per-mesh retarget metadata (.humanoidrig.json) */ \
    X(HumanoidRig, "Humanoid Rig") \
    /* Source -> target retarget settings (.retargetmap.json) */ \
    X(RetargetMap, "Retarget Map") \
    /* Native C++ user-script source (.cpp/.h/.hpp). Watched + compiled into a \
       hot-reloadable user DLL by the NativeScripting module (spec phase-2). */ \
    X(NativeSource, "C++ Source") \
    /* .flareatlas JSON: texture ref + name->UV table */ \
    X(FlareAtlas, "Flare Atlas") \
    /* .lensflare JSON: globals + elements, references a FlareAtlas */ \
    X(LensFlareDefinition, "Lens Flare") \
    /* Terrain heightmap raw formats (.r16 = uint16 samples, .r32 = float32 \
       samples; square dimensions inferred from file size at decode). 16-bit \
       PNG heightmaps import as regular Texture assets and are referenced from \
       the Terrain component by GUID — textures own .png. */ \
    X(TerrainHeightmap, "Terrain Heightmap") \
    /* A single terrain sculpt/paint zone's brush-authored payload (.tzone): \
       a zone-sized R32F height-offset field or R8 weight mask plus its \
       dimensions. GUID-referenced from a TerrainSculptZone / TerrainPaintZone \
       component; authored in place by the terrain brush (edit-pipeline sec 9.3). */ \
    X(TerrainZoneData, "Terrain Zone Data") \
    /* A terrain's authored height layer (.gepage height store): the sculpt's \
       pages on a fixed 2^-14 m lattice, saved next to the scene. \
       GUID-referenced from the Terrain component's heightLayer field; written \
       by the editor's save flush. The derived page caches under .Cache use \
       the same extension and are never scanned. */ \
    X(TerrainHeightLayer, "Terrain Height Layer") \
    /* A terrain's ordered material list (.terrainmatlib JSON): the authored \
       records its surface shades with, each keyed by a stable slot ID that the \
       painted splat stores. GUID-referenced from the Terrain component, so one \
       library can back several terrains. */ \
    X(TerrainMaterialLibrary, "Terrain Material Library") \
    /* Pose graph (.animgraph JSON). Evaluated at runtime; node-graph authoring is later. */ \
    X(AnimationGraph, "Animation Graph") \
    /* A particle processor stack (.particlestack): JSON as authored, cooked binary in a \
       packaged game. GUID-referenced from ParticleEmitter3D. */ \
    X(ParticleStack, "Particle Stack") \
    /* A navigation surface's baked tiles (.navsurface), written beside the scene \
       when it is saved. GUID-referenced from NavigationSurface's BakedData. */ \
    X(NavigationSurfaceData, "Navigation Surface Data") \
    /* A Day Cycle profile (.daycycle.json): tracks keyed over the sun's elevation, \
       edited in the Day Cycle window. */ \
    X(DayCycleProfile, "Day Cycle Profile") \
    /* Reusable entity hierarchy placed in scenes (.prefab, scene text with one root) */ \
    X(Prefab, "Prefab") \
    /* An AI program's option set with its difficulty presets (.aioptions JSON). \
       Compiled into a program by AiRegistry::CompileProgram. */ \
    X(AiOptionSet, "AI Option Set") \
    /* An AI state-tree program (.scribe JSON), compiled at load into AI::StateTreeProgram. */ \
    X(AiStateTree, "AI Program") \
    /* A Particle Sheet (.particlesheet JSON): the textures that give a Lit particle its cells and \
       its directional light. GUID-referenced from ParticleRenderer. */ \
    X(ParticleSheet, "Particle Sheet")

/**
 * @brief Asset types supported by the engine
 *
 * Generated from GE_ASSET_TYPE_LIST — add types there, not here.
 */
enum class AssetType {
#define GE_ASSET_TYPE_ENUMERATOR(name, displayName) name,
    GE_ASSET_TYPE_LIST(GE_ASSET_TYPE_ENUMERATOR)
#undef GE_ASSET_TYPE_ENUMERATOR
};

/**
 * @brief Asset loading state
 */
enum class AssetState {
    Unloaded,
    Loading,
    Loaded,
    Failed
};

/**
 * @brief Asset loading priority for async operations: the order of the reads.
 * Awaited is for a load that a ready gate or a blocked caller waits on: its decode runs in the job
 * system's Awaited lane, ahead of frame work. Every other level decodes in the Background lane.
 */
enum class AssetLoadPriority {
    Low = 0,
    Normal = 1,
    High = 2,
    Awaited = 3
};

/**
 * @brief Convert asset type to string
 * @param type The asset type to convert
 * @return String representation of the asset type
 */
String AssetTypeToString(AssetType type);

/**
 * @brief The type's name as a user reads it ("Day Cycle Profile"), from GE_ASSET_TYPE_LIST
 * @param type The asset type
 * @return The name, or an empty string for Unknown and for a value outside the enum
 */
String AssetTypeDisplayName(AssetType type);

/**
 * @brief Convert a type name produced by AssetTypeToString back to its AssetType
 *
 * The exact inverse of AssetTypeToString: both are generated from
 * GE_ASSET_TYPE_LIST, so every type name the engine writes parses back.
 * Matching is case-sensitive.
 *
 * @param name The type name to convert
 * @return The corresponding asset type, or AssetType::Unknown if unrecognized
 */
AssetType AssetTypeFromString(const String& name);

/**
 * @brief Whether a value is one of the types AssetType actually declares
 *
 * Types reach the engine from disk, where a truncated write or a hand edit can
 * leave any integer in the type column; an unrecognized value is reset to
 * Unknown and re-inferred rather than trusted. Generated from
 * GE_ASSET_TYPE_LIST, because a hand-written second list silently omits the
 * types added after it was written, and every omission reads downstream as
 * "this asset has no type".
 *
 * @param type The value to check
 * @return true when the enum declares it
 */
bool IsRecognizedAssetType(AssetType type);

/**
 * @brief Whether a (type, typeId) pair carries an answer about what an asset is
 *
 * AssetType::Unknown — and the string it serializes to — mean "this registrar
 * could not classify the asset", not "the asset has no type". A write path that
 * lets one overwrite a classification another registrar supplied loses the
 * answer permanently, so every such path gates on this.
 *
 * @param type The classified type, or AssetType::Unknown when none was resolved
 * @param typeId The programmable type id, which may name a type the enum lacks
 * @return true when the pair names a type, false when it means "no answer"
 */
bool IsClassificationKnown(AssetType type, std::string_view typeId);

/**
 * @brief Get asset type from file extension
 * @param extension The file extension (including the dot)
 * @return The corresponding asset type, or AssetType::Unknown if not recognized
 */
AssetType GetAssetTypeFromExtension(const String& extension);

/**
 * @brief Get the longest registered file extension matching the path suffix.
 *
 * Some asset types use compound extensions (e.g. `.humanoidrig.json`,
 * `.profile.json`, `.retargetmap.json`). std::filesystem::path::
 * extension() only returns the final segment (`.json`), which collides with
 * other JSON-backed assets. This helper checks two-segment suffixes first
 * (e.g. `.humanoidrig.json`) and falls back to the single-segment extension
 * when no compound match exists. Lookup is case-insensitive against the
 * static extension map.
 *
 * @param path The asset path (absolute or relative; lookup uses the filename only)
 * @return The longest matching registered extension (lowercase, with leading dot),
 *         or the single-segment lowercase extension if no compound match exists.
 *         Empty string when the path has no extension.
 */
String GetCompoundExtensionFromPath(const String& path);

/**
 * @brief The asset's name: the file name without its extension, a compound extension taken off whole
 *
 * `Marsh.daycycle.json` is `Marsh` and `Hero.profile.json` is `Hero`; `Rock.png` is `Rock`.
 *
 * @param path The asset path (absolute or relative; only the filename is read)
 * @return The filename without the extension GetCompoundExtensionFromPath() returns, or the whole
 *         filename when it is all extension (`.gitignore`)
 */
String GetAssetNameFromPath(const String& path);

/**
 * @brief Convert asset state to string
 * @param state The asset state to convert
 * @return String representation of the asset state
 */
String AssetStateToString(AssetState state);

/**
 * @brief Convert asset load priority to string
 * @param priority The priority to convert
 * @return String representation of the priority
 */
String AssetLoadPriorityToString(AssetLoadPriority priority);

/**
 * @brief Check if an asset type represents a text-based format
 * @param type The asset type to check
 * @return true if the asset type is text-based (XML, CSS, scripts, etc.)
 */
bool IsTextBasedAssetType(AssetType type);

/**
 * @brief Check if an asset type represents a binary format
 * @param type The asset type to check
 * @return true if the asset type is binary (textures, models, audio, etc.)
 */
bool IsBinaryAssetType(AssetType type);

/**
 * @brief Get the default file extensions for an asset type
 * @param type The asset type
 * @return Vector of file extensions (including the dot)
 */
Vector<String> GetDefaultExtensionsForAssetType(AssetType type);

/**
 * @brief Check if a file extension is valid for an asset type
 * @param type The asset type
 * @param extension The file extension to check
 * @return true if the extension is valid for the asset type
 */
bool IsValidExtensionForAssetType(AssetType type, const String& extension);

} // namespace GameEngine
