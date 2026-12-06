#pragma once

// Phase 0b shim: AnimationClip moved to GameEngine::Animation. The legacy
// `GameEngine::AnimationClip` (and the supporting enums + structs) remain
// reachable via using-aliases below so existing callsites compile unchanged.
// New code should use the GameEngine::Animation namespace directly.

#include "Animation/AnimationClip.h"

namespace GameEngine
{

using AnimPath          = ::GameEngine::Animation::AnimPath;
using AnimInterp        = ::GameEngine::Animation::AnimInterp;
using AnimTangentType   = ::GameEngine::Animation::AnimTangentType;
using AnimExtrapolation = ::GameEngine::Animation::AnimExtrapolation;
using AnimKeyframe      = ::GameEngine::Animation::AnimKeyframe;
using AnimChannel       = ::GameEngine::Animation::AnimChannel;
using AnimationClip     = ::GameEngine::Animation::AnimationClip;

namespace Scene
{
class ISceneAssetResolver;
}

/// Finds the model the clip was made for: the GUID first, then the path through the mounts. It only looks up: it
/// gives no GUID to an unknown file and writes nothing. A clip that names no model gives the file the clip is in.
/// When no model asset of this build answers a named model, the GUID is null and the path is the path the clip gives,
/// empty when the clip names its model by GUID alone.
AssetReference ResolveClipSourceModel(const Scene::ISceneAssetResolver& assets, const AnimationClip& clip);

class AssetRegistry;

/// The source of a clip opened from a model file: the registry's GUID and path when the registry lists the file, else
/// a null GUID and the file's path, so that an edited copy of the clip still names its model.
AssetReference ClipSourceOfModelFile(const AssetRegistry& registry, const std::filesystem::path& modelFile);

} // namespace GameEngine
