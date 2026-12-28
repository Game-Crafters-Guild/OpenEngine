#include "AnimationBenchContent.h"

#include "BenchFiles.h"
#include "FbxTestFiles.h"

#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Transcendental.h"
#include "Scene/SceneValue.h"

#include <nlohmann/json.hpp>

#include <string>

namespace GameEngine::AnimationBench
{
namespace
{

using Json = nlohmann::ordered_json;

// The crowd stands on a grid of kGridColumns columns, kGridSpacing meters apart, from kGridNearZ meters in front of
// the origin; the camera looks at it along +Z from behind and above.
constexpr std::uint32_t kGridColumns = 25;
constexpr float kGridSpacing = 2.0f;
constexpr float kGridNearZ = 4.0f;
// Each character plays at its own speed in this range, so the crowd's clip times differ after the first frames.
constexpr float kSlowestSpeed = 0.8f;
constexpr float kSpeedRange = 0.4f;
constexpr std::uint32_t kSpeedSteps = 20;
// The graph's transition time, and the blend space's sample positions: the parameter Speed stays at 0, between the
// first two samples, so the blend space samples two clips and blends them.
constexpr double kTransitionSeconds = 0.5;
constexpr std::array<double, 3> kBlendSpacePositions = {-1.0, 0.5, 2.0};
constexpr std::string_view kCycleVariable = "Cycle";

// The body and the clips of its rig: the target humanoid of FbxTestFiles.h with the leaf chains of a game rig (90
// bones), every bone keyed.
constexpr TestFiles::FbxHumanoid kBodyHumanoid{.Naming = TestFiles::FbxBoneNaming::Clavicle,
                                               .ArmDropDegrees = 0.0f,
                                               .MetersPerUnit = 0.01f,
                                               .HipTiltDegrees = 0.0f,
                                               .WalkKeysEveryBone = true,
                                               .GameRigLeafBones = true};
// The source walk: the source humanoid of FbxTestFiles.h with the same leaf chains, every bone keyed.
constexpr TestFiles::FbxHumanoid kSourceHumanoid{.Naming = TestFiles::FbxBoneNaming::Canonical,
                                                 .ArmDropDegrees = 45.0f,
                                                 .MetersPerUnit = 1.0f,
                                                 .HipTiltDegrees = 90.0f,
                                                 .WalkKeysEveryBone = true,
                                                 .GameRigLeafBones = true};

std::vector<std::uint8_t> FileBytes(const Vector<uint8>& bytes)
{
    return {bytes.begin(), bytes.end()};
}

std::string AssetPath(std::string_view path)
{
    return "Assets/" + std::string(path);
}

// The GUID of the first clip that the project gives the model at `path`.
std::string FirstClipGuid(std::string_view path)
{
    const GUID model = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, path);
    return ModelAsset::DeriveEmbeddedClipGuid(model, 0).ToString();
}

Json Pin(std::string_view id, std::string_view direction, std::string_view dataType, std::string_view name)
{
    return {{"id", id}, {"direction", direction}, {"dataType", dataType}, {"displayName", name}};
}

Json Node(std::string_view id, std::string_view typeId, double x, double y, Json pins)
{
    return {{"id", id}, {"typeId", typeId}, {"positionX", x}, {"positionY", y}, {"pins", std::move(pins)}};
}

Json Link(std::string_view id, std::string_view source, std::string_view sourcePin, std::string_view target,
          std::string_view targetPin)
{
    return {{"id", id}, {"sourceNodeId", source}, {"sourcePinId", sourcePin}, {"targetNodeId", target},
            {"targetPinId", targetPin}};
}

Json Model(Json nodes, Json links)
{
    return {{"kind", "animation"},
            {"viewport", {{"panX", 0.0}, {"panY", 0.0}, {"zoom", 1.0}}},
            {"nodes", std::move(nodes)},
            {"links", std::move(links)}};
}

// A pose graph of one motion node whose pose goes to the output.
std::string PoseGraph(Json motion)
{
    const std::string motionId = motion["id"];
    Json output = Node("out", "OutputPose", 420.0, 120.0, Json::array({Pin("pose", "in", "pose", "Pose")}));
    return Model(Json::array({std::move(motion), std::move(output)}),
                 Json::array({Link("l0", motionId, "poseOut", "out", "pose")}))
        .dump();
}

Json ClipPlayer(std::string_view clipGuid)
{
    Json node = Node("clip", "ClipPlayer", 80.0, 120.0, Json::array({Pin("poseOut", "out", "pose", "Pose")}));
    node["parameters"] = {{"clipGuid", clipGuid}, {"speed", 1.0}, {"looping", true}};
    return node;
}

Json BlendSpace(const std::array<std::string, 3>& clipGuids)
{
    Json node = Node("bs", "BlendSpace1D", 80.0, 120.0, Json::array({Pin("poseOut", "out", "pose", "Pose")}));
    node["parameters"] = {{"parameter", "Speed"}};
    Json samples = Json::array();
    for (std::size_t sample = 0; sample < clipGuids.size(); ++sample)
        samples.push_back({{"position", kBlendSpacePositions[sample]}, {"clipGuid", clipGuids[sample]}});
    node["extensions"] = {{"blendSpace1D", {{"samples", std::move(samples)}}}};
    return node;
}

Json State(std::string_view id, std::string_view title, double y, std::string poseGraph)
{
    Json node = Node(id, "State", 280.0, y,
                     Json::array({Pin("in", "in", "transition", "In"), Pin("out", "out", "transition", "Out")}));
    node["parameters"] = {{"title", title}};
    node["extensions"] = {{"subgraph", std::move(poseGraph)}};
    return node;
}

Json Transition(std::string_view id, std::string_view from, std::string_view to)
{
    Json link = Link(id, from, "out", to, "in");
    link["duration"] = kTransitionSeconds;
    link["conditions"] = Json::array({{{"param", kCycleVariable}, {"op", "equals"}, {"value", true}}});
    return link;
}

// A state machine of three states: the first plays a blend space of the three clips, the other two play one clip
// each. Each state moves to the next while the variable Cycle is true.
std::vector<std::uint8_t> GraphFile(bool cycle)
{
    std::array<std::string, 3> clips;
    for (std::size_t clip = 0; clip < clips.size(); ++clip)
        clips[clip] = FirstClipGuid(kGraphClipModels[clip]);
    Json entry = Node("entry", "Entry", 40.0, 160.0, Json::array({Pin("out", "out", "transition", "Out")}));
    entry["parameters"] = {{"title", "Entry"}};
    const Json states = Json::array({std::move(entry), State("blend", "Blend", 80.0, PoseGraph(BlendSpace(clips))),
                                     State("walkA", "WalkA", 240.0, PoseGraph(ClipPlayer(clips[0]))),
                                     State("walkB", "WalkB", 400.0, PoseGraph(ClipPlayer(clips[1])))});
    const Json transitions = Json::array({Link("e0", "entry", "out", "blend", "in"), Transition("t0", "blend", "walkA"),
                                          Transition("t1", "walkA", "walkB"), Transition("t2", "walkB", "blend")});
    Json machine = Node("sm", "StateMachine", 80.0, 140.0, Json::array({Pin("poseOut", "out", "pose", "Pose")}));
    machine["extensions"] = {{"subgraph", Model(states, transitions).dump()}};
    Json output = Node("out", "OutputPose", 420.0, 140.0, Json::array({Pin("pose", "in", "pose", "Pose")}));
    Json graph = Model(Json::array({std::move(machine), std::move(output)}),
                       Json::array({Link("l0", "sm", "poseOut", "out", "pose")}));
    graph["variables"] =
        Json::array({{{"name", kCycleVariable}, {"type", "bool"}, {"value", cycle ? "true" : "false"}}});
    return ForestBench::ToBytes(graph.dump(2) + "\n");
}

// The sun, the sky, the ground and the camera that every crowd scene shares. The camera is the scene's own, so play
// mode draws through it.
std::string SceneStart(std::string_view name)
{
    std::string text = "[scene name=" + Scene::FormatQuoted(name) + " version=1]\n";
    const float halfExtent = 0.5f * kGridSpacing * static_cast<float>(kGridColumns);
    ForestBench::AppendLightingAndGround(text, halfExtent);
    const float halfPitch = 0.5f * Mathematics::ToRadians(kCameraPitchDegrees);
    text += "\n[entity id=\"camera\"]\n";
    text += "Name.value = \"Main Camera\"\n";
    text += "Camera.fovY = " + Scene::FormatFloat(kCameraFovYDegrees) + "\n";
    text += "Transform.position = " + Scene::FormatFloat3(0.0f, kCameraHeight, kCameraBack) + "\n";
    text += "Transform.rotation = " + Scene::FormatFloat4(Math::Sin(halfPitch), 0.0f, 0.0f, Math::Cos(halfPitch)) + "\n";
    return text;
}

// The lines that every character shares: its name, its place on the grid, the body and an Animator that plays in
// Play at its own speed. The caller adds the Animator's source.
void AppendCharacter(std::string& text, std::uint32_t character)
{
    const std::uint32_t column = character % kGridColumns;
    const std::uint32_t row = character / kGridColumns;
    const float x = (static_cast<float>(column) - 0.5f * static_cast<float>(kGridColumns - 1)) * kGridSpacing;
    const float z = kGridNearZ + static_cast<float>(row) * kGridSpacing;
    const float speed = kSlowestSpeed + kSpeedRange * static_cast<float>((character * 7u) % kSpeedSteps) /
                                            static_cast<float>(kSpeedSteps - 1);
    text += "\n[entity id=\"c" + std::to_string(character) + "\"]\n";
    text += "Name.value = \"Character" + std::to_string(character) + "\"\n";
    text += "Transform.position = " + Scene::FormatFloat3(x, 0.0f, z) + "\n";
    text += "MeshRenderer.meshAsset = " + ForestBench::AssetRef(kBodyModel) + "\n";
    text += "Animator.active = true\n";
    text += "Animator.loop = true\n";
    text += "Animator.autoPlayOnEnterPlayMode = true\n";
    text += "Animator.speedScale = " + Scene::FormatFloat(speed) + "\n";
}

std::vector<std::uint8_t> SameRigScene()
{
    std::string text = SceneStart("same_rig_clip_500");
    for (std::uint32_t character = 0; character < kCrowdCharacters; ++character)
    {
        AppendCharacter(text, character);
        text += "Animator.source = Clip\n";
        text += "Animator.assignedAnimation = \"Walk\"\n";
    }
    return ForestBench::ToBytes(text);
}

std::vector<std::uint8_t> RetargetScene()
{
    std::string text = SceneStart("retarget_clip_500");
    for (std::uint32_t character = 0; character < kCrowdCharacters; ++character)
    {
        AppendCharacter(text, character);
        text += "Animator.source = Clip\n";
        text += "Animator.clipSourceModelGuid = " + ForestBench::AssetRef(kSourceWalkModel) + "\n";
        text += "Animator.clipSourceAnimationIndex = 0\n";
    }
    return ForestBench::ToBytes(text);
}

// Every third character plays the cycling graph, so a third of the crowd is in a transition in every frame. A graph
// binds its clips by GUID from the clip store, which holds an embedded clip only after its model loads; so the scene
// holds one entity of each clip model, which loads it.
std::vector<std::uint8_t> GraphScene()
{
    std::string text = SceneStart("graph_500");
    for (std::size_t clip = 0; clip < kGraphClipModels.size(); ++clip)
    {
        text += "\n[entity id=\"clipModel" + std::to_string(clip) + "\"]\n";
        text += "Name.value = \"Clip model " + std::to_string(clip) + "\"\n";
        text += "Transform.position = (0, 0, 0)\n";
        text += "MeshRenderer.meshAsset = " + ForestBench::AssetRef(kGraphClipModels[clip]) + "\n";
    }
    for (std::uint32_t character = 0; character < kCrowdCharacters; ++character)
    {
        AppendCharacter(text, character);
        text += "Animator.source = Graph\n";
        text += "Animator.graphGuid = " + ForestBench::AssetRef(character % 3 == 0 ? kCyclingGraph : kGraph) + "\n";
    }
    return ForestBench::ToBytes(text);
}

} // namespace

std::vector<ForestBench::GeneratedFile> GenerateCharacterModels()
{
    std::vector<ForestBench::GeneratedFile> files;
    files.push_back({AssetPath(kBodyModel), FileBytes(TestFiles::SkinnedWalkingHumanoidFbx(kBodyHumanoid))});
    files.push_back({AssetPath(kSourceWalkModel), FileBytes(TestFiles::WalkingHumanoidFbx(kSourceHumanoid))});
    for (const std::string_view clip : kGraphClipModels)
        files.push_back({AssetPath(clip), FileBytes(TestFiles::WalkingHumanoidFbx(kBodyHumanoid))});
    return files;
}

std::vector<ForestBench::GeneratedFile> GenerateAnimationBench()
{
    std::vector<ForestBench::GeneratedFile> files = GenerateCharacterModels();
    files.push_back({AssetPath(kGraph), GraphFile(false)});
    files.push_back({AssetPath(kCyclingGraph), GraphFile(true)});
    files.push_back({std::string(kSameRigScene), SameRigScene()});
    files.push_back({std::string(kRetargetScene), RetargetScene()});
    files.push_back({std::string(kGraphScene), GraphScene()});
    return files;
}

} // namespace GameEngine::AnimationBench
