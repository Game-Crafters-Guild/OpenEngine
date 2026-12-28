#pragma once

#include "ForestBenchContent.h"

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

namespace GameEngine::AnimationBench
{

/// The characters of each crowd scene.
inline constexpr std::uint32_t kCrowdCharacters = 500;

/// The bench's body: a skinned humanoid of 90 bones (the humanoid's 22 and the leaf chains of a game rig) with its own
/// walk, every bone keyed (FbxTestFiles.h). Its skeleton is the skeleton of the unit costs.
inline constexpr std::string_view kBodyModel = "Characters/Body.fbx";
/// A walk of another rig (other bone names, an A-pose, meters, a turned hip), with no mesh: the retarget source.
inline constexpr std::string_view kSourceWalkModel = "Characters/SourceWalk.fbx";
/// The three clips of the graph: each a walk of the body's own rig, with no mesh.
inline constexpr std::array<std::string_view, 3> kGraphClipModels = {"Clips/WalkA.fbx", "Clips/WalkB.fbx",
                                                                     "Clips/WalkC.fbx"};
/// The graph of S-d, in two forms that differ in one variable: Cycle false holds the first state; Cycle true moves
/// through the three states, so the character is always in a transition.
inline constexpr std::string_view kGraph = "Graphs/ThreeStates.animgraph";
inline constexpr std::string_view kCyclingGraph = "Graphs/ThreeStatesCycling.animgraph";

/// The camera of every crowd scene: its position in meters, its turn down about +X in degrees, and its vertical field of
/// view in degrees.
inline constexpr float kCameraHeight = 18.0f;
inline constexpr float kCameraBack = -24.0f;
inline constexpr float kCameraPitchDegrees = 26.0f;
inline constexpr float kCameraFovYDegrees = 60.0f;

/// The crowd scenes, below the project root.
inline constexpr std::string_view kSameRigScene = "Assets/Scenes/same_rig_clip_500.scene";
inline constexpr std::string_view kRetargetScene = "Assets/Scenes/retarget_clip_500.scene";
inline constexpr std::string_view kGraphScene = "Assets/Scenes/graph_500.scene";

/// The character models: the body, the source walk and the graph's clips. Paths are below the project root.
std::vector<ForestBench::GeneratedFile> GenerateCharacterModels();

/// The AnimationBench project: the character models, the two graphs and the three crowd scenes. The bytes depend
/// only on the generator's code.
std::vector<ForestBench::GeneratedFile> GenerateAnimationBench();

} // namespace GameEngine::AnimationBench
