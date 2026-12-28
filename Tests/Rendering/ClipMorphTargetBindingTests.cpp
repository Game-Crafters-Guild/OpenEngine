#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptsConfig.h"
#include "StagedTestPaths.h"

#include <gtest/gtest.h>

#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{

using Engine::Renderer::ClipStore;
using Engine::Renderer::SkeletonStore;

// A quad, the shape "Blink" that lifts its top edge, and a clip of two keys that hold the weight at 0.75.
constexpr const char* kFaceBuffer =
    "AAAAvwAAAAAAAAAAAAAAPwAAAAAAAAAAAAAAPwAAgD8AAAAAAAAAvwAAgD8AAAAAAAAAAAAAAAAAAIC/AAAAAAAAAAAAAIC/AAAAAAAAAAAAAIC/"
    "AAAAAAAAAAAAAIC/AAACAAEAAAADAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAD8AAAAAAAAAAAAAAD8AAAAAAAAAAAAAgD8AAEA/"
    "AABAPw==";
constexpr float kClipWeight = 0.75f;

struct FaceNode
{
    const char* Name;
    int Mesh; // 0 = "FaceQuad", 1 = "BrowsQuad"; each mesh has the shape "Blink"
};

// A glTF file with two nodes in the given order and one clip that drives the weights of node `animatedNode`. The shape
// of "BrowsQuad" is `browsShape`.
std::string FaceGltf(FaceNode first, FaceNode second, int animatedNode, const char* browsShape = "Blink")
{
    const auto node = [](FaceNode faceNode) {
        return std::string(R"({"name":")") + faceNode.Name + R"(","mesh":)" + std::to_string(faceNode.Mesh) + "}";
    };
    const auto mesh = [](const char* name, const char* shape) {
        return std::string(R"({"name":")") + name + R"(","weights":[0.0],"extras":{"targetNames":[")" + shape +
               R"("]},"primitives":[{"attributes":{"POSITION":0,"NORMAL":1},"indices":2,"targets":[{"POSITION":3}]}]})";
    };
    return std::string(R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0,1]}],"nodes":[)") + node(first) +
           "," + node(second) + R"(],"meshes":[)" + mesh("FaceQuad", "Blink") + "," + mesh("BrowsQuad", browsShape) +
           R"(],"animations":[{"name":"Blink","samplers":[{"input":4,"output":5}],"channels":[{"sampler":0,)"
           R"("target":{"node":)" + std::to_string(animatedNode) + R"(,"path":"weights"}}]}],"accessors":[)"
           R"({"bufferView":0,"componentType":5126,"count":4,"type":"VEC3","min":[-0.5,0.0,0.0],"max":[0.5,1.0,0.0]},)"
           R"({"bufferView":1,"componentType":5126,"count":4,"type":"VEC3"},)"
           R"({"bufferView":2,"componentType":5123,"count":6,"type":"SCALAR"},)"
           R"({"bufferView":3,"componentType":5126,"count":4,"type":"VEC3","min":[0.0,0.0,0.0],"max":[0.0,0.5,0.0]},)"
           R"({"bufferView":4,"componentType":5126,"count":2,"type":"SCALAR","min":[0.0],"max":[1.0]},)"
           R"({"bufferView":5,"componentType":5126,"count":2,"type":"SCALAR"}],"bufferViews":[)"
           R"({"buffer":0,"byteOffset":0,"byteLength":48},{"buffer":0,"byteOffset":48,"byteLength":48},)"
           R"({"buffer":0,"byteOffset":96,"byteLength":12},{"buffer":0,"byteOffset":108,"byteLength":48},)"
           R"({"buffer":0,"byteOffset":156,"byteLength":8},{"buffer":0,"byteOffset":164,"byteLength":8}],)"
           R"("buffers":[{"byteLength":172,"uri":"data:application/octet-stream;base64,)" +
           kFaceBuffer + R"("}]})";
}

// The base64 text of `count` copies of `value`.
std::string Base64Floats(float value, int count)
{
    constexpr const char* kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8> bytes(count * sizeof(float));
    for (int index = 0; index < count; ++index)
        std::memcpy(bytes.data() + index * sizeof(float), &value, sizeof(float));
    std::string text;
    for (size_t at = 0; at < bytes.size(); at += 3)
    {
        const uint32 group = (bytes[at] << 16) | (at + 1 < bytes.size() ? bytes[at + 1] << 8 : 0) |
                             (at + 2 < bytes.size() ? bytes[at + 2] : 0);
        for (size_t digit = 0; digit < 4; ++digit)
            text += at + digit <= bytes.size() ? kDigits[(group >> (18 - 6 * digit)) & 63] : '=';
    }
    return text;
}

// A glTF file whose node `faceName` draws "FaceQuad" with `shapes` shapes ("Shape0", "Shape1", ...) and whose node
// `browsName` draws "BrowsQuad" with the shape `browsShape`. Its clip drives every shape of the face at `faceWeight`
// and the shape of the brows at kClipWeight.
std::string ShapesFaceGltf(const char* faceName, int shapes, const char* browsName = "Brows",
                           const char* browsShape = "Frown", float faceWeight = kClipWeight)
{
    std::string targets, names;
    for (int shape = 0; shape < shapes; ++shape)
    {
        targets += std::string(shape ? "," : "") + R"({"POSITION":3})";
        names += std::string(shape ? "," : "") + "\"Shape" + std::to_string(shape) + "\"";
    }
    const std::string floats = std::to_string(2 * shapes); // 2 keys x `shapes` floats in the second buffer
    const std::string bytes = std::to_string(2 * shapes * sizeof(float));
    std::string file = FaceGltf({faceName, 0}, {browsName, 1}, 1, browsShape);
    const auto replace = [&file](std::string_view from, const std::string& to) {
        file.replace(file.find(from), from.size(), to);
    };
    replace(R"("weights":[0.0],"extras":{"targetNames":["Blink"]},"primitives":[{"attributes":{"POSITION":0,)"
            R"("NORMAL":1},"indices":2,"targets":[{"POSITION":3}]}])",
            R"("extras":{"targetNames":[)" + names + R"(]},"primitives":[{"attributes":{"POSITION":0,"NORMAL":1},)"
                R"("indices":2,"targets":[)" + targets + "]}]");
    replace(R"("samplers":[{"input":4,"output":5}],"channels":[)",
            R"("samplers":[{"input":4,"output":5},{"input":4,"output":6}],"channels":[)"
            R"({"sampler":1,"target":{"node":0,"path":"weights"}},)");
    replace(R"({"bufferView":5,"componentType":5126,"count":2,"type":"SCALAR"})",
            R"({"bufferView":5,"componentType":5126,"count":2,"type":"SCALAR"},)"
            R"({"bufferView":6,"componentType":5126,"count":)" + floats + R"(,"type":"SCALAR"})");
    replace(R"({"buffer":0,"byteOffset":164,"byteLength":8}])",
            R"({"buffer":0,"byteOffset":164,"byteLength":8},{"buffer":1,"byteOffset":0,"byteLength":)" + bytes + "}]");
    replace(R"("}]})", R"("},{"byteLength":)" + bytes + R"(,"uri":"data:application/octet-stream;base64,)" +
                             Base64Floats(faceWeight, 2 * shapes) + R"("}]})");
    return file;
}

std::span<const uint8> BytesOf(const std::string& text)
{
    return {reinterpret_cast<const uint8*>(text.data()), text.size()};
}

SharedPtr<ModelAsset> RegisterModel(const std::string& gltf)
{
    auto model = MakeShared<ModelAsset>(GUID::Generate(), std::filesystem::path("Synthetic") / "Face.gltf");
    EXPECT_TRUE(model->LoadFromData(BytesOf(gltf)));
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(model->GetGUID(), model);
    return model;
}

uint32 RegisterClip(const std::string& gltf)
{
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic") / "FaceClip.gltf");
    EXPECT_TRUE(clip->LoadFromData(BytesOf(gltf)));
    return ClipStore::Instance().RegisterRuntimeClip(clip->GetGUID(), clip);
}

class ClipMorphTargetBindingTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        ApplicationConfig config{};
        config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        auto& store = SkeletonStore::Instance();
        m_Rig.skeletonId = store.CreateSkeleton(1);
        auto* skeleton = store.Get(m_Rig.skeletonId);
        skeleton->Parent = {-1};
        skeleton->RestTranslation = {0, 0, 0};
        skeleton->RestRotation = {0, 0, 0, 1};
        skeleton->RestScale = {1, 1, 1};
        skeleton->InverseBind = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        skeleton->BoneNames = {"Root"};
        skeleton->BuildBoneNameLookup();
        m_Rig.runtimeId = store.CreateRuntime(m_Rig.skeletonId);
    }

    void TearDown() override
    {
        m_System.reset();
        SkeletonStore::Instance().ReleaseRuntime(m_Rig.runtimeId);
        EngineCore::GetInstance().Shutdown();
    }

    // One mesh part of `model` that plays `clipIndex`, paused at time 0.
    ECS::EntityHandle AddPart(const ModelAsset& model, uint32 meshId, uint32 clipIndex)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, m_Rig);
        Components::AnimatorRef animator{};
        animator.ClipIndex = clipIndex;
        animator.Flags = Components::AnimatorRef::kFlag_Paused;
        m_World.AddComponentImmediate(entity, animator);
        Components::MeshRenderer mesh{};
        mesh.modelAssetGuid.Set(model.GetGUID());
        mesh.meshId = meshId;
        m_World.AddComponentImmediate(entity, mesh);
        Components::MorphTargetWeights weights{};
        weights.weightCount = 1;
        m_World.AddComponentImmediate(entity, weights);
        return entity;
    }

    void Frame()
    {
        if (!m_System)
            m_System = std::make_unique<Engine::Renderer::AnimationSystem>(nullptr);
        m_System->Update(m_World, 0.0f);
    }

    float WeightOf(ECS::EntityHandle entity) const
    {
        return m_World.GetComponent<Components::MorphTargetWeights>(entity)->weights[0];
    }

    ECS::World m_World{nullptr};
    Components::SkeletonRef m_Rig{};
    std::unique_ptr<Engine::Renderer::AnimationSystem> m_System;
};

} // namespace

// A face clip from another file, whose nodes stand in another order, moves the mesh of the node with the clip's name.
TEST_F(ClipMorphTargetBindingTests, AClipFromAnotherFileMovesTheNodeOfItsName)
{
    const auto model = RegisterModel(FaceGltf({"Face", 0}, {"Brows", 1}, 0));
    const uint32 clip = RegisterClip(FaceGltf({"Brows", 1}, {"Face", 0}, 1));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight) << "the face did not blink";
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f) << "the brows took the face's channel by its node number";
}

// A clip names a node that the model does not have, and both nodes of the model have its shape: it moves no mesh, also
// not the mesh at its node number. The model says so once.
TEST_F(ClipMorphTargetBindingTests, AClipWhoseNodeTheModelDoesNotHaveMovesNoMesh)
{
    const auto model = RegisterModel(FaceGltf({"Face", 0}, {"Brows", 1}, 0));
    const uint32 clip = RegisterClip(FaceGltf({"Jaw", 0}, {"Lashes", 1}, 0));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Frame();
        Frame();
        Logger::Log::Flush();
    }
    EXPECT_FLOAT_EQ(WeightOf(face), 0.0f);
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "node 'Jaw'. Model"), 1u);
}

// The clip's file calls the face node "Face.001", and only the model's "Face" has the shape: the face moves.
TEST_F(ClipMorphTargetBindingTests, AClipFromARenamedNodeMovesTheOneNodeWithItsShapes)
{
    const auto model = RegisterModel(FaceGltf({"Face", 0}, {"Brows", 1}, 0, "Frown"));
    const uint32 clip = RegisterClip(FaceGltf({"Brows", 1}, {"Face.001", 0}, 1, "Frown"));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight) << "the renamed node's shapes found no node";
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f);
}

// The model's third node "FaceOpen" draws the face with another default weight, so the import gives it a copy of the
// face (mesh 2). The clip's file calls the face node "Face.001": the copy is no second candidate, the face moves, and
// the copy, a node of its own, binds no channel, so it keeps the weight it has: 0, as AddPart gives no defaults.
TEST_F(ClipMorphTargetBindingTests, AClipFromARenamedNodeMovesTheFaceAndNotItsCopyForOtherDefaults)
{
    std::string file = FaceGltf({"Face", 0}, {"Brows", 1}, 0, "Frown");
    const auto replace = [&file](std::string_view from, std::string_view to) {
        file.replace(file.find(from), from.size(), to);
    };
    replace(R"("nodes":[0,1]})", R"("nodes":[0,1,2]})");
    replace(R"(],"meshes":[)", R"(,{"name":"FaceOpen","mesh":0,"weights":[0.5]}],"meshes":[)");
    const auto model = RegisterModel(file);
    ASSERT_EQ(model->GetMeshCount(), 3u);
    ASSERT_EQ(model->GetMesh(2).SourceNodeName, "FaceOpen");
    const uint32 clip = RegisterClip(FaceGltf({"Brows", 1}, {"Face.001", 0}, 1, "Frown"));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    const ECS::EntityHandle faceOpen = AddPart(*model, 2, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight) << "the copy made the renamed node's shapes find two nodes";
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f);
    EXPECT_FLOAT_EQ(WeightOf(faceOpen), 0.0f) << "the channels of one node moved the copy of another node";
}

// The clip's file calls the face node "Face.001", and the face has more shapes than a mesh drives: the face moves, and
// the brows move by their name.
TEST_F(ClipMorphTargetBindingTests, AClipFromARenamedNodeWithManyShapesMovesTheNodeWithItsShapes)
{
    constexpr int kShapes = 65;
    static_assert(kShapes > static_cast<int>(Components::MorphTargetWeights::kMaxWeights));
    const auto model = RegisterModel(ShapesFaceGltf("Face", kShapes));
    const uint32 clip = RegisterClip(ShapesFaceGltf("Face.001", kShapes));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight) << "a shape past the driven count hid the renamed node";
    EXPECT_FLOAT_EQ(WeightOf(brows), kClipWeight);
}

// The clip's file calls the head "Head.001" and the lashes "Lashes.001", and the one shape of the lashes is also on the
// head: each node moves by its own channel, the lashes as the node with exactly their shapes.
TEST_F(ClipMorphTargetBindingTests, AClipFromRenamedNodesMovesTheNodeWithExactlyTheirShapes)
{
    constexpr float kHeadWeight = 0.25f;
    const auto model = RegisterModel(ShapesFaceGltf("Head", 3, "Lashes", "Shape0"));
    const uint32 clip = RegisterClip(ShapesFaceGltf("Head.001", 3, "Lashes.001", "Shape0", kHeadWeight));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle head = AddPart(*model, 0, clip);
    const ECS::EntityHandle lashes = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(head), kHeadWeight);
    EXPECT_FLOAT_EQ(WeightOf(lashes), kClipWeight) << "the lashes, whose shape the head also has, found no node";
}

// A model of hair has none of the shapes of the clip's face: it moves nothing and says nothing.
TEST_F(ClipMorphTargetBindingTests, AModelWithNoneOfTheClipsShapesSaysNothing)
{
    const auto hair = RegisterModel(ShapesFaceGltf("Hair", 2, "Fringe", "Curl"));
    const uint32 clip = RegisterClip(FaceGltf({"Face", 0}, {"Brows", 1}, 0));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle hairPart = AddPart(*hair, 0, clip);
    const ECS::EntityHandle fringe = AddPart(*hair, 1, clip);
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Frame();
        Logger::Log::Flush();
    }
    EXPECT_FLOAT_EQ(WeightOf(hairPart), 0.0f);
    EXPECT_FLOAT_EQ(WeightOf(fringe), 0.0f);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "animates the shapes"), 0u);
}

// The clip's brows find their node by name, and its lashes fit two nodes of the model. The clip moves the model, so the
// model says nothing of the lashes.
TEST_F(ClipMorphTargetBindingTests, AModelThatTheClipMovesSaysNothingOfANodeWithoutAPlace)
{
    const auto model = RegisterModel(ShapesFaceGltf("Face", 1, "Brows", "Shape0"));
    const uint32 clip = RegisterClip(ShapesFaceGltf("Lashes", 1, "Brows", "Shape0"));
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Frame();
        Logger::Log::Flush();
    }
    EXPECT_FLOAT_EQ(WeightOf(face), 0.0f);
    EXPECT_FLOAT_EQ(WeightOf(brows), kClipWeight);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "animates the shapes"), 0u);
}

// A clip saved as .anim keeps its node's name and finds its mesh by it; a file without the name saves none.
TEST_F(ClipMorphTargetBindingTests, AClipSavedAsAnimKeepsItsNodeName)
{
    const auto model = RegisterModel(FaceGltf({"Face", 0}, {"Brows", 1}, 0));
    AnimationClip imported(GUID::Generate(), std::filesystem::path("Synthetic") / "FaceClip.gltf");
    ASSERT_TRUE(imported.LoadFromData(BytesOf(FaceGltf({"Brows", 1}, {"Face", 0}, 1))));
    Vector<uint8> saved;
    ASSERT_TRUE(imported.SaveToData(saved));
    auto loaded = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic") / "Face.anim");
    ASSERT_TRUE(loaded->LoadFromData(saved));
    ASSERT_EQ(loaded->GetChannels().size(), 1u);
    EXPECT_EQ(loaded->GetChannels()[0].nodeName, "Face");
    const uint32 clip = ClipStore::Instance().RegisterRuntimeClip(loaded->GetGUID(), loaded);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight);
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f);

    std::string text(saved.begin(), saved.end());
    const size_t key = text.find(R"("nodeName")");
    ASSERT_NE(key, std::string::npos);
    text.replace(key, std::string_view(R"("nodeName")").size(), R"("unknownKey")");
    AnimationClip old(GUID::Generate(), std::filesystem::path("Synthetic") / "Old.anim");
    ASSERT_TRUE(old.LoadFromData(BytesOf(text)));
    EXPECT_TRUE(old.GetChannels()[0].nodeName.empty());
    Vector<uint8> resaved;
    ASSERT_TRUE(old.SaveToData(resaved));
    EXPECT_EQ(std::string(resaved.begin(), resaved.end()).find(R"("nodeName")"), std::string::npos);
}

// The clip drives two nodes with one name: each channel moves the mesh of its node number.
TEST_F(ClipMorphTargetBindingTests, AClipWithTwoNodesOfOneNameBindsByTheNodeNumber)
{
    const auto model = RegisterModel(FaceGltf({"Face", 0}, {"Brows", 1}, 0));
    std::string clipFile = FaceGltf({"Face", 0}, {"Face", 1}, 1);
    const std::string_view lastChannel = R"("path":"weights"}}])";
    clipFile.replace(clipFile.find(lastChannel), lastChannel.size(),
                     R"("path":"weights"}},{"sampler":0,"target":{"node":0,"path":"weights"}}])");
    const uint32 clip = RegisterClip(clipFile);
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight);
    EXPECT_FLOAT_EQ(WeightOf(brows), kClipWeight) << "both channels took the node of the name \"Face\"";
}

// Two nodes with one name: the clip from the model's own file moves the mesh of its node number only.
TEST_F(ClipMorphTargetBindingTests, TwoNodesWithOneNameBindByTheNodeNumber)
{
    const std::string file = FaceGltf({"Face", 1}, {"Face", 0}, 1);
    const auto model = RegisterModel(file);
    const uint32 clip = RegisterClip(file);
    ASSERT_NE(clip, 0u);
    const ECS::EntityHandle face = AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(face), kClipWeight);
    EXPECT_FLOAT_EQ(WeightOf(brows), 0.0f);
}

// The second frame reads the targets bound in the first. New meshes bind them again.
TEST_F(ClipMorphTargetBindingTests, TheTargetsAreBoundOnceAndAgainForNewMeshes)
{
    const auto model = RegisterModel(FaceGltf({"Face", 0}, {"Brows", 1}, 0));
    const uint32 clip = RegisterClip(FaceGltf({"Brows", 1}, {"Face", 0}, 1));
    ASSERT_NE(clip, 0u);
    AddPart(*model, 0, clip);
    const ECS::EntityHandle brows = AddPart(*model, 1, clip);
    Frame();
    const auto* bound = m_System->MorphTargetsForTest(model->GetGUID(), 0, clip);
    ASSERT_NE(bound, nullptr);
    const auto* firstTargets = bound->Targets.data();
    Frame();
    EXPECT_EQ(m_System->MorphTargetsForTest(model->GetGUID(), 0, clip)->Targets.data(), firstTargets)
        << "the second frame bound the targets again";

    // The node named "Face" now draws the second mesh.
    ModelAsset swapped(GUID::Generate(), std::filesystem::path("Synthetic") / "Swapped.gltf");
    ASSERT_TRUE(swapped.LoadFromData(BytesOf(FaceGltf({"Brows", 0}, {"Face", 1}, 0))));
    model->SetMeshesForTest({swapped.GetMesh(0), swapped.GetMesh(1)});
    Frame();
    EXPECT_FLOAT_EQ(WeightOf(brows), kClipWeight) << "the clip kept the targets of the old meshes";
}

} // namespace GameEngine
