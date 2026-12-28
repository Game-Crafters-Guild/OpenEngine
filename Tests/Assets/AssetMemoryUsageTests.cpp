// The memory that models, textures and clips report: assets built from known counts.

#include <gtest/gtest.h>

#include "Assets/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAsset.h"
#include "AssetCore/GUID.h"
#include "ECSModules/Rendering/ClipStore.h"

#include <memory>
#include <span>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
// Each array is made at its size and moved in, so that its capacity is its size.
TEST(AssetMemoryUsage, ModelCountsItsMeshArraysAndMorphTargets)
{
    Mesh mesh;
    mesh.Vertices = Vector<Vertex>(3);
    mesh.Indices = Vector<uint32>(6);
    MorphTarget target;
    target.VertexIndices = Vector<uint32>(2);
    target.PositionDeltas = Vector<float>(6);
    mesh.MorphTargets = Vector<MorphTarget>(1);
    mesh.MorphTargets[0] = std::move(target);
    Vector<Mesh> meshes(1);
    meshes[0] = std::move(mesh);

    ModelAsset model(GUID::Generate(), "known.glb");
    model.SetMeshesForTest(std::move(meshes));

    const size_t expected = sizeof(Mesh) + 3 * sizeof(Vertex) + 6 * sizeof(uint32) + sizeof(MorphTarget) +
                            2 * sizeof(uint32) + 6 * sizeof(float);
    EXPECT_EQ(model.GetMemoryUsage(), expected);
}

// One level with each stream: the skin pairs and UV sets a skinned level carries beside its own vertices.
TEST(AssetMemoryUsage, ModelCountsTheStreamsOfItsLevels)
{
    MeshLevelStreams level;
    level.Joints0 = Vector<uint16>(8);
    level.Weights0 = Vector<float>(8);
    level.Joints1 = Vector<uint16>(8);
    level.Weights1 = Vector<float>(8);
    level.TexCoords1 = Vector<float>(4);
    level.ExtraTexCoords = Vector<Vector<float>>(1);
    level.ExtraTexCoords[0] = Vector<float>(4);
    Mesh mesh;
    mesh.Vertices = Vector<Vertex>(3);
    mesh.ExtraLODStreams = Vector<MeshLevelStreams>(1);
    mesh.ExtraLODStreams[0] = std::move(level);
    Vector<Mesh> meshes(1);
    meshes[0] = std::move(mesh);

    ModelAsset model(GUID::Generate(), "levels.glb");
    model.SetMeshesForTest(std::move(meshes));

    const size_t streamBytes = sizeof(MeshLevelStreams) + 2 * 8 * sizeof(uint16) + 2 * 8 * sizeof(float) +
                               4 * sizeof(float) + sizeof(Vector<float>) + 4 * sizeof(float);
    EXPECT_EQ(model.GetMemoryUsage(), sizeof(Mesh) + 3 * sizeof(Vertex) + streamBytes);
}

// Bytes that no image reader decodes and that name the test placeholder: a 2 x 2 RGBA8 texture.
TEST(AssetMemoryUsage, TextureCountsItsPixelsUntilItUnloads)
{
    constexpr std::string_view kPlaceholder = "PNG_PLACEHOLDER_DATA";
    TextureAsset texture(GUID::Generate(), "known.png");
    ASSERT_TRUE(texture.LoadFromData(std::span(reinterpret_cast<const uint8*>(kPlaceholder.data()), kPlaceholder.size())));
    ASSERT_EQ(texture.GetWidth(), 2u);

    EXPECT_EQ(texture.GetMemoryUsage(), 2u * 2u * 4u);
    texture.Unload();
    EXPECT_EQ(texture.GetMemoryUsage(), 0u);
}

TEST(AssetMemoryUsage, ClipStoreCountsTheKeysOfItsClips)
{
    auto& store = Engine::Renderer::ClipStore::Instance();
    store.ClearForTest();

    std::vector<AnimChannel> channels(2);
    channels[0].keys = std::vector<AnimKeyframe>(3);
    channels[1].keys = std::vector<AnimKeyframe>(1);
    auto clip = std::make_shared<AnimationClip>(GUID::Generate(), "known.anim");
    clip->SetChannelsAndDurationForTest(channels, 1.0f);
    ASSERT_NE(store.RegisterRuntimeClip(clip->GetGUID(), clip), 0u);

    const Engine::Renderer::ClipStore::MemoryUsage usage = store.GetMemoryUsage();
    EXPECT_EQ(usage.ClipCount, 1u);
    EXPECT_EQ(usage.Bytes, 2 * sizeof(AnimChannel) + 4 * sizeof(AnimKeyframe));
    store.ClearForTest();
}
} // namespace
