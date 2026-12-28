#include "Assets/AuthoredLodImport.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Assets/AssetManager.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "EngineLogCapture.h"
#include "GltfTestFiles.h"
#include "TestTempDir.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Assets/HlodMeshMerge.h"
#include "Assets/MeshLODCache.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/MeshLODGenerator.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/GPUScene.h"
#include "TestDeviceHelper.h"
#include "ModelAssetFbxTestAccess.h"
#include "StagedTestPaths.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <string>
#include <string_view>
#include <vector>
#include <filesystem>
#include <fstream>
#include <limits>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace {

// Vertex and RGBA values identify both their level and their vertex. Unequal
// counts make an accidentally shared/repeated LOD0 stream observably wrong.
Mesh Level(const String& name, uint32 count, uint32 level, bool coloured = true) {
    Mesh mesh{};
    mesh.Name = name;
    mesh.MaterialIndex = coloured ? 7u : 9u;
    mesh.SourceNodeIndex = static_cast<int32>(level);
    mesh.Vertices.resize(count);
    for (uint32 i = 0; i < count; ++i) {
        auto& v = mesh.Vertices[i];
        v.Position[0] = static_cast<float>(level * 10u + i);
        v.Position[1] = static_cast<float>(i & 1u);
        v.Normal[2] = 1.0f;
        v.Tangent[0] = v.Tangent[3] = 1.0f;
        v.TexCoords[0] = 0.1f * static_cast<float>(i);
        if (coloured)
            mesh.Color0.insert(mesh.Color0.end(), {0.1f * (level + 1u),
                0.01f * (i + 1u), 0.2f, 0.3f + 0.1f * level});
    }
    mesh.Indices = {count - 1u, 1u, 0u};
    mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = -1.0f;
    mesh.MaxBounds[0] = 40.0f; mesh.MaxBounds[1] = mesh.MaxBounds[2] = 2.0f;
    return mesh;
}

// The same independent inputs enter each real assembly boundary.
Vector<Mesh> Assemble(uint32 route, Vector<Mesh> meshes) {
    if (route == 0u) {
        ConsumeLodSuffixFamilies(meshes);
    } else if (route == 1u) {
        Vector<Mesh> targets;
        for (const auto& m : meshes) if (m.SourceNodeIndex == 0) targets.push_back(m);
        for (uint32 level = 1; level <= 2; ++level) {
            Vector<Mesh> slot;
            for (const auto& m : meshes)
                if (m.SourceNodeIndex == static_cast<int32>(level)) slot.push_back(m);
            if (!slot.empty()) AppendSlotLevelByName(targets, slot, level, {}, "RGBA test");
        }
        meshes = std::move(targets);
    } else {
        Vector<int32> lower{1};
        if (std::any_of(meshes.begin(), meshes.end(), [](const Mesh& m) { return m.SourceNodeIndex == 2; }))
            lower.push_back(2);
        if (route == 2u) {
            MsftLodGroup group; group.Lod0Node = 0; group.LowerNodes = lower;
            AssembleMsftLodChains(meshes, {group}, "RGBA test");
        } else {
            FbxLodGroup group; group.Lod0Node = 0; group.LowerNodes = lower;
            group.SwitchDistances.assign(lower.size(), 0.0f); // default-table source metadata
            AssembleFbxLodGroupChains(meshes, {group}, "RGBA test");
        }
    }
    return meshes;
}

Vector<Mesh> Family() {
    return {Level("Leaves", 7, 0), Level("Bark", 6, 0, false),
            Level("Leaves_LOD1", 5, 1), Level("Bark_LOD1", 4, 1, false),
            Level("Leaves_LOD2", 3, 2), Level("Bark_LOD2", 3, 2, false)};
}

Mesh ColouredChain() { return Assemble(0, Family())[0]; }

// A skinned level whose joints and weights tell its level and vertex. `influences` is 4 or 8.
Mesh SkinnedLevel(const String& name, uint32 count, uint32 level, uint32 influences) {
    Mesh mesh = Level(name, count, level, false);
    mesh.Skinned = true;
    for (uint32 i = 0; i < count; ++i) {
        const float w = 0.01f * static_cast<float>(level * 10u + i);
        mesh.Joints0.insert(mesh.Joints0.end(), {static_cast<uint16>(100u * level + i), 1u, 2u, 3u});
        mesh.Weights0.insert(mesh.Weights0.end(), {0.5f - w, 0.25f, 0.125f, 0.125f});
        if (influences == 8u) {
            mesh.Joints1.insert(mesh.Joints1.end(), {static_cast<uint16>(200u + i), 5u, 6u, 7u});
            mesh.Weights1.insert(mesh.Weights1.end(), {w, 0.0f, 0.0f, 0.0f});
        }
    }
    return mesh;
}

// Body and its two lighter levels. The levels have four influences; the base has `baseInfluences`.
Vector<Mesh> SkinnedFamily(uint32 baseInfluences) {
    return {SkinnedLevel("Body", 7, 0, baseInfluences), SkinnedLevel("Body_LOD1", 5, 1, 4u),
            SkinnedLevel("Body_LOD2", 3, 2, 4u)};
}

// The route makes one mesh that draws all three levels, each with its own joints and weights.
void ExpectOneSkinnedChain(uint32 route) {
    const auto family = SkinnedFamily(4u);
    const auto meshes = Assemble(route, family);
    ASSERT_EQ(meshes.size(), 1u);
    EXPECT_TRUE(meshes[0].HasAuthoredLODs());
    EXPECT_EQ(meshes[0].LODCount(), 3u);
    EXPECT_EQ(ResolveMeshLODGeometry(meshes[0]).LevelCount, 3u);
    EXPECT_EQ(ResolveMeshLODGeometry(meshes[0]).Issue, MeshLODGeometryIssue::None);
    ASSERT_EQ(meshes[0].ExtraLODStreams.size(), 2u);
    for (size_t k = 0; k < 2u; ++k) {
        EXPECT_EQ(meshes[0].ExtraLODStreams[k].Joints0, family[k + 1u].Joints0);
        EXPECT_EQ(meshes[0].ExtraLODStreams[k].Weights0, family[k + 1u].Weights0);
    }
}

// A skeleton whose bones have `names` and the identity as inverse bind.
Animation::SkeletonData Bones(std::initializer_list<const char*> names) {
    Animation::SkeletonData skeleton;
    skeleton.BoneCount = static_cast<uint32>(names.size());
    skeleton.Parent.assign(names.size(), -1);
    for (const char* name : names) skeleton.BoneNames.emplace_back(name);
    for (size_t bone = 0; bone < names.size(); ++bone)
        for (size_t i = 0; i < 16u; ++i) skeleton.InverseBind.push_back(i % 5u == 0u ? 1.0f : 0.0f);
    skeleton.BuildBoneNameLookup();
    return skeleton;
}

// The mesh that keeps the name Body after the route.
const Mesh* FindBody(const Vector<Mesh>& meshes) {
    for (const Mesh& mesh : meshes)
        if (mesh.Name == "Body") return &mesh;
    return nullptr;
}

// A model's only image: one opaque BGRA texel encoded as an uncompressed 32-bit TGA.
Vector<EmbeddedImage> OneOpaqueTexel()
{
    static constexpr uint8 kTga[] = {0,0,2,0,0,0,0,0,0,0,0,0,1,0,1,0,32,8,255,255,255,255};
    Vector<EmbeddedImage> images(1);
    images[0].MimeType = "image/x-tga";
    images[0].Data = ByteBuffer::CopyOf(kTga);
    return images;
}

class AuthoredColourCache : public ::testing::Test {
protected:
    void SetUp() override {
        folder = std::filesystem::temp_directory_path() / ("ge-lod-rgba-" + GUID::Generate().ToString());
        std::filesystem::create_directories(folder);
    }
    void TearDown() override { std::error_code ec; std::filesystem::remove_all(folder, ec); }
    std::filesystem::path folder;
};

class AuthoredColourGPU : public ::testing::Test {
protected:
    void SetUp() override {
        device = CreateVulkanDeviceFast();
        if (!device) GTEST_SKIP() << "No Vulkan device available";
        scene = std::make_unique<GPUScene>(device.get());
        ASSERT_TRUE(scene->Initialize(1024u, 256u));
        registry.Initialize(device.get());
        registry.SetGPUScene(scene.get());
    }
    void TearDown() override {
        registry.Shutdown();
        if (scene) scene->Shutdown();
        scene.reset();
        if (device) device->Shutdown();
    }
    template<class T> std::vector<T> Read(BufferHandle source, size_t offset, size_t count) {
        const size_t bytes = count * sizeof(T);
        auto readback = device->CreateReadbackBuffer(bytes, "Authored RGBA readback");
        auto cmd = device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin(); cmd->CopyBuffer(source, readback, bytes, offset); cmd->End();
        std::vector<CommandList*> commands{cmd.get()};
        device->ExecuteCommandLists(commands); device->WaitForIdle();
        std::vector<T> out(count);
        const void* mapped = device->MapBuffer(readback);
        if (mapped) std::memcpy(out.data(), mapped, bytes);
        EXPECT_NE(mapped, nullptr);
        device->UnmapBuffer(readback); device->DestroyBuffer(readback);
        return out;
    }
    std::unique_ptr<IDevice> device;
    std::unique_ptr<GPUScene> scene;
    MeshGPURegistry registry;
};

} // namespace

TEST(AuthoredLODColours, AllFourImportRoutesPreservePerMaterialUnequalRgbaBlocks) {
    const auto original = Family();
    for (uint32 route = 0; route < 4; ++route) {
        SCOPED_TRACE(route);
        const auto meshes = Assemble(route, original);
        ASSERT_EQ(meshes.size(), 2u);
        const auto& leaves = meshes[0];
        const auto& bark = meshes[1];
        ASSERT_EQ(leaves.LODCount(), 3u);
        ASSERT_EQ(bark.LODCount(), 3u);
        ASSERT_EQ(leaves.ExtraLODColor0.size(), 2u);
        EXPECT_TRUE(leaves.HasValidLODColor0());
        EXPECT_EQ(leaves.Color0, original[0].Color0);
        EXPECT_EQ(leaves.ExtraLODColor0[0], original[2].Color0);
        EXPECT_EQ(leaves.ExtraLODColor0[1], original[4].Color0);
        EXPECT_EQ(leaves.ExtraLODVertices[0].size(), 5u);
        EXPECT_EQ(leaves.ExtraLODVertices[1].size(), 3u);
        EXPECT_EQ(leaves.ExtraLODs[1], original[4].Indices);
        EXPECT_TRUE(bark.Color0.empty());
        EXPECT_TRUE(bark.ExtraLODColor0.empty());
    }
}

TEST(AuthoredLODColours, InvalidOrMorphedMaterialChainDoesNotBlockColourlessSibling) {
    for (uint32 route = 0; route < 4; ++route) for (uint32 bad = 0; bad < 8; ++bad) {
        SCOPED_TRACE(route);
        SCOPED_TRACE(bad);
        auto family = Family(); family.resize(4); // one lower level, two materials
        Mesh& m = family[(bad & 1u) ? 2 : 0];
        switch (bad / 2u) {
        case 0: m.Color0.pop_back(); break;
        case 1: m.Color0[0] = std::numeric_limits<float>::infinity(); break;
        case 2: m.Color0.clear(); break;
        case 3: m.MorphTargets.resize(1); break;
        }
        auto out = Assemble(route, std::move(family));
        const auto leaves = std::find_if(out.begin(), out.end(), [](const Mesh& m) { return m.Name == "Leaves"; });
        const auto bark = std::find_if(out.begin(), out.end(), [](const Mesh& m) { return m.Name == "Bark"; });
        ASSERT_NE(leaves, out.end()); ASSERT_NE(bark, out.end());
        EXPECT_EQ(leaves->LODCount(), 1u);
        EXPECT_FALSE(leaves->HasAuthoredLODs());
        EXPECT_EQ(bark->LODCount(), 2u);
    }
}

TEST_F(AuthoredColourCache, AuthoredPlaceholderPreservesFreshSourceRgbaAndChecksSourceIdentity) {
    auto source = Family();
    Vector<Mesh> original{Assemble(0, source)[0]};
    const LodCacheKey key{ComputeLodSourceHash(reinterpret_cast<const uint8*>(source[2].Color0.data()),
                                             source[2].Color0.size() * sizeof(float)),
                          ComputeLodConfigHash({}, 0)};
    const auto path = folder / "authored.gelod";
    ASSERT_TRUE(WriteLodCache(path, key, ComputeGeneratedLodHash(original), original));
    auto unchanged = original;
    ASSERT_EQ(ReadLodCacheInto(path, &key, unchanged), LodCacheStatus::Hit);
    EXPECT_EQ(unchanged[0].ExtraLODColor0, original[0].ExtraLODColor0);

    source[2].Color0[3] = 0.125f; // geometry/indices unchanged; newly parsed source wins
    auto parsed = Assemble(0, source);
    parsed.resize(1);
    auto changedKey = key;
    changedKey.SourceHash = ComputeLodSourceHash(reinterpret_cast<const uint8*>(source[2].Color0.data()),
                                               source[2].Color0.size() * sizeof(float));
    EXPECT_NE(changedKey.SourceHash, key.SourceHash);
    EXPECT_EQ(ReadLodCacheInto(path, &changedKey, parsed), LodCacheStatus::KeyMismatch);
    EXPECT_FLOAT_EQ(parsed[0].ExtraLODColor0[0][3], 0.125f);
    // Player mode has no source key: authored cache data still cannot replace
    // the freshly parsed source stream with serialized or formerly white data.
    ASSERT_EQ(ReadLodCacheInto(path, nullptr, parsed), LodCacheStatus::Hit);
    EXPECT_FLOAT_EQ(parsed[0].ExtraLODColor0[0][3], 0.125f);
    EXPECT_EQ(ComputeGeneratedLodHash(parsed), ComputeGeneratedLodHash(original));
}

TEST_F(AuthoredColourCache, CachedProvenanceCannotReplaceAuthoredOrGeneratedSource) {
    Vector<Mesh> authored{ColouredChain()};
    Mesh generated = Level("Leaves", 7, 0);
    generated.ExtraLODs = {{0, 1, 2}};
    Vector<Mesh> plain{generated};
    const LodCacheKey key{1, 2};
    for (bool cachedAuthored : {false, true}) {
        const auto path = folder / (cachedAuthored ? "a.gelod" : "g.gelod");
        const auto& from = cachedAuthored ? authored : plain;
        auto to = cachedAuthored ? plain : authored;
        const auto before = to[0].ExtraLODColor0;
        ASSERT_TRUE(WriteLodCache(path, key, ComputeGeneratedLodHash(from), from));
        EXPECT_EQ(ReadLodCacheInto(path, nullptr, to), LodCacheStatus::StructureMismatch);
        EXPECT_EQ(to[0].ExtraLODColor0, before);
    }
}

TEST_F(AuthoredColourCache, GeneratedReplacementClearsPerLevelColours) {
    Mesh generated = Level("generated", 7, 0, false);
    generated.ExtraLODs = {{0, 1, 2}};
    Vector<Mesh> saved{generated};
    const LodCacheKey key{1, 2};
    const auto path = folder / "g.gelod";
    ASSERT_TRUE(WriteLodCache(path, key, ComputeGeneratedLodHash(saved), saved));
    generated.ExtraLODColor0 = {{0.25f}}; // stale scratch data is retired on replacement
    Vector<Mesh> dest{generated};
    ASSERT_EQ(ReadLodCacheInto(path, &key, dest), LodCacheStatus::Hit);
    EXPECT_TRUE(dest[0].ExtraLODColor0.empty());
    GenerateMeshLODsInto(generated);
    EXPECT_TRUE(generated.ExtraLODColor0.empty());
    generated.Skinned = true;
    generated.Joints0.assign(generated.Vertices.size() * 4u, 0u);
    generated.Weights0.assign(generated.Vertices.size() * 4u, 0.25f);
    ASSERT_TRUE(generated.IsSkinned());
    generated.ExtraLODColor0 = {{0.25f}};
    ModelAsset model(GUID::Generate(), "synthetic://skip.glb");
    model.SetMeshesForTest({generated});
    model.GenerateLODs({});
    EXPECT_TRUE(model.GetMesh(0).ExtraLODColor0.empty());
}

TEST(AuthoredLODColours, HlodBakesChosenOwnLevelRgbAndAlphaAndSharedLevelBase) {
    auto mesh = ColouredChain();
    mesh.ExtraLODs.insert(mesh.ExtraLODs.begin(), {1, 0, 2});
    mesh.ExtraLODVertices.insert(mesh.ExtraLODVertices.begin(), Vector<Vertex>{});
    mesh.ExtraLODColor0.insert(mesh.ExtraLODColor0.begin(), Vector<float>{});
    for (uint32 level = 0; level < 4; ++level) {
        SCOPED_TRACE(level);
        Hlod::MergeMember member{};
        member.Source = &mesh; member.ChosenLod = level;
        member.MaterialGuid = GUID::Derive(GUID::Null(), "leaves");
        auto result = Hlod::MergeClusterMembers(std::span(&member, 1));
        ASSERT_EQ(result.Submeshes.size(), 1u);
        EXPECT_EQ(result.Submeshes[0].Color0, level < 2 ? mesh.Color0 : mesh.ExtraLODColor0[level - 1]);
        EXPECT_EQ(result.Submeshes[0].Indices, mesh.LODIndices(level));
    }
    mesh.ExtraLODColor0[2].pop_back();
    Hlod::MergeMember bad{}; bad.Source = &mesh; bad.ChosenLod = 3;
    EXPECT_TRUE(Hlod::MergeClusterMembers(std::span(&bad, 1)).Submeshes.empty());
}

TEST(AuthoredLODColours, HlodBakesTheUv1OfAChosenOwnLevel) {
    Mesh mesh = Level("Wall", 7, 0, false);
    mesh.TexCoords1.assign(14u, 0.25f);
    const Mesh level = Level("Wall_LOD1", 5, 1, false);
    mesh.ExtraLODVertices = {level.Vertices};
    mesh.ExtraLODs = {level.Indices};
    mesh.ExtraLODStreams.resize(1u);
    mesh.ExtraLODStreams[0].TexCoords1 = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f, 0.9f, 1.0f};
    ASSERT_TRUE(mesh.OwnVertexLODStreamsSupported());
    Hlod::MergeMember member{};
    member.Source = &mesh; member.ChosenLod = 1;
    member.MaterialGuid = GUID::Derive(GUID::Null(), "wall");
    const auto result = Hlod::MergeClusterMembers(std::span(&member, 1));
    ASSERT_EQ(result.Submeshes.size(), 1u);
    EXPECT_EQ(result.Submeshes[0].TexCoords1, mesh.ExtraLODStreams[0].TexCoords1);
}

TEST(AuthoredLODColours, InferredMaskDemotionIncludesEveryAuthoredAlphaStream) {
    auto mesh = ColouredChain(); mesh.MaterialIndex = 0;
    // Texture coverage alone is opaque; only the selected vertex alpha can discard.
    ImportedMaterialData material{};
    material.AlphaMode = AlphaMode::Mask; material.AlphaModeInferred = true;
    material.DiffuseTexture = "__embedded:0";
    std::fill_n(material.DiffuseColor, 4, 1.0f);
    for (size_t i = 3; i < mesh.Color0.size(); i += 4) mesh.Color0[i] = 1.0f;
    for (auto& colours : mesh.ExtraLODColor0)
        for (size_t i = 3; i < colours.size(); i += 4) colours[i] = 1.0f;
    ModelAsset asset(GUID::Generate(), "synthetic://alpha.fbx");
    ModelAssetFbxTestAccess::DemoteMasks(asset, {mesh}, {material}, OneOpaqueTexel());
    ASSERT_EQ(asset.GetMaterial(0).AlphaMode, AlphaMode::Opaque) << "opaque control must actually demote";
    mesh.ExtraLODColor0[1][3] = 0.1f;
    ModelAssetFbxTestAccess::DemoteMasks(asset, {mesh}, {material}, OneOpaqueTexel());
    EXPECT_EQ(asset.GetMaterial(0).AlphaMode, AlphaMode::Mask);
    mesh.ExtraLODColor0[1].pop_back();
    ModelAssetFbxTestAccess::DemoteMasks(asset, {mesh}, {material}, OneOpaqueTexel());
    EXPECT_EQ(asset.GetMaterial(0).AlphaMode, AlphaMode::Mask) << "malformed data is not evidence of opacity";
}

TEST(AuthoredLODColours, InferredMaskDemotionSkipsVertexAlphaTheMaterialIgnores) {
    // Synty-style FBX: a zero-alpha colour layer on every level over an opaque
    // texture. The material ignores vertex colour, so only the texture decides.
    auto mesh = ColouredChain(); mesh.MaterialIndex = 0;
    ImportedMaterialData material{};
    material.AlphaMode = AlphaMode::Mask; material.AlphaModeInferred = true;
    material.IgnoresVertexColor = true;
    material.DiffuseTexture = "__embedded:0";
    std::fill_n(material.DiffuseColor, 4, 1.0f);
    for (size_t i = 3; i < mesh.Color0.size(); i += 4) mesh.Color0[i] = 0.0f;
    for (auto& colours : mesh.ExtraLODColor0)
        for (size_t i = 3; i < colours.size(); i += 4) colours[i] = 0.0f;
    ModelAsset asset(GUID::Generate(), "synthetic://synty.fbx");
    ModelAssetFbxTestAccess::DemoteMasks(asset, {mesh}, {material}, OneOpaqueTexel());
    EXPECT_EQ(asset.GetMaterial(0).AlphaMode, AlphaMode::Opaque);
}

TEST_F(AuthoredColourGPU, ActualGpuBuffersAlignUnequalOwnAndSharedLevelsAtMeshTableOffsets) {
    // Occupy the same bucket first: checking only offset zero would miss a
    // pool/allocation alignment error affecting every later draw.
    registry.RegisterSubmesh({GUID::Generate(), 0}, Level("padding", 11, 0));
    auto mesh = ColouredChain();
    mesh.ExtraLODs.insert(mesh.ExtraLODs.begin(), {1, 0, 2});
    mesh.ExtraLODVertices.insert(mesh.ExtraLODVertices.begin(), Vector<Vertex>{});
    mesh.ExtraLODColor0.insert(mesh.ExtraLODColor0.begin(), Vector<float>{});
    auto handle = registry.RegisterSubmesh({GUID::Generate(), 0}, mesh);
    ASSERT_TRUE(handle.IsValid());
    const auto* entry = registry.Find(handle);
    ASSERT_NE(entry, nullptr); ASSERT_EQ(entry->lodCount, 4u);
    const auto& row = scene->GetMeshes()[entry->gpuMeshIndex];
    EXPECT_GT(row.vertexOffset, 0u);
    EXPECT_EQ(row.lodVertexOffset[0], 0u); EXPECT_EQ(row.lodVertexOffset[1], 0u);
    EXPECT_EQ(row.lodVertexOffset[2], 7u); EXPECT_EQ(row.lodVertexOffset[3], 12u);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(registry.TryGetDrawableBindings(*entry, bindings));
    for (uint32 level = 0; level < 4; ++level) {
        SCOPED_TRACE(level);
        const auto& vertices = level < 2 ? mesh.Vertices : mesh.ExtraLODVertices[level - 1];
        const auto& colours = level < 2 ? mesh.Color0 : mesh.ExtraLODColor0[level - 1];
        const size_t start = row.vertexOffset + row.lodVertexOffset[level];
        const auto gpuColors = Read<float>(bindings.colorVB, start * 4 * sizeof(float), vertices.size() * 4);
        EXPECT_EQ(gpuColors, std::vector<float>(colours.begin(), colours.end()));
        // Production core stream is position3 + normal3 + UV2. Read the actual
        // indexed vertices and RGBA selected by the published GPU row.
        const auto core = Read<float>(bindings.coreVB, start * 8 * sizeof(float), vertices.size() * 8);
        const size_t count = row.lodIndexCount[level];
        const size_t indexStart = row.lodIndexOffset[level];
        const size_t prefix = indexStart & 1u;
        const auto packed = Read<uint16_t>(bindings.indexBuffer, (indexStart - prefix) * sizeof(uint16_t),
                                          (count + prefix + 1u) & ~size_t(1));
        ASSERT_EQ(entry->indexType, static_cast<uint32_t>(IndexType::Uint16));
        for (size_t i = 0; i < count; ++i) {
            const auto local = packed[i + prefix]; ASSERT_LT(local, vertices.size());
            EXPECT_EQ(local, mesh.LODIndices(level)[i]);
            EXPECT_FLOAT_EQ(core[local * 8], vertices[local].Position[0]);
            EXPECT_FLOAT_EQ(core[local * 8 + 6], vertices[local].TexCoords[0]);
            for (size_t c = 0; c < 4; ++c) EXPECT_FLOAT_EQ(gpuColors[local * 4 + c], colours[local * 4 + c]);
        }
    }
}

TEST_F(AuthoredColourGPU, ColourOnlyReloadChangesContentAndUploadedBytesWithoutChangingIdentity) {
    auto mesh = ColouredChain();
    const auto guid = GUID::Generate();
    ModelAsset asset(guid, "synthetic://colours.glb");
    asset.SetMeshesForTest({mesh});
    auto handles = registry.RegisterModelMeshes(guid, asset);
    ASSERT_EQ(handles.size(), 1u);
    const auto oldHash = registry.Find(handles[0])->contentHash;
    const auto oldRow = registry.Find(handles[0])->gpuMeshIndex;
    mesh.ExtraLODColor0[1][3] = 0.875f;
    asset.SetMeshesForTest({mesh});
    auto report = registry.ReloadModelMeshes(guid, asset);
    EXPECT_EQ(report.SubmeshesReuploaded, 1u); EXPECT_EQ(report.SubmeshesUnchanged, 0u);
    const auto* entry = registry.Find(handles[0]); ASSERT_NE(entry, nullptr);
    EXPECT_NE(entry->contentHash, oldHash); EXPECT_EQ(entry->gpuMeshIndex, oldRow);
    MeshGPUEntryBindings binding{}; ASSERT_TRUE(registry.TryGetDrawableBindings(*entry, binding));
    const auto rgba = Read<float>(binding.colorVB, (entry->vertexOffset + entry->lodVertexOffset[2]) * 16u, 4);
    EXPECT_FLOAT_EQ(rgba[3], 0.875f);
    report = registry.ReloadModelMeshes(guid, asset);
    EXPECT_EQ(report.SubmeshesUnchanged, 1u);
}

TEST_F(AuthoredColourGPU, ForcedIndexedLodsFetchPositionUvAndRgbaThroughRealVertexBindings) {
    auto load = [](const char* filename) {
        std::ifstream stream(TestPaths::StagedRoot() / "Shaders" / filename, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(stream), {});
    };
    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.vertexShader = load("authored_lod_color_probe.vert.spv");
    pipelineDesc.pixelShader = load("authored_lod_color_probe.frag.spv");
    ASSERT_FALSE(pipelineDesc.vertexShader.empty()); ASSERT_FALSE(pipelineDesc.pixelShader.empty());
    pipelineDesc.topology = PrimitiveTopology::PointList;
    pipelineDesc.AddDynamicState(DynamicState::Viewport); pipelineDesc.AddDynamicState(DynamicState::Scissor);
    pipelineDesc.EnableDepthTest(false);
    pipelineDesc.SetCullingMode(CullModeFlagBits::None);
    pipelineDesc.pushConstantSize = sizeof(uint32_t);
    pipelineDesc.pushConstantStagesMask = 1u; // vertex
    pipelineDesc.colorAttachmentFormats.assign(2, uint32_t(TextureFormat::R32G32B32A32_FLOAT));
    pipelineDesc.vertexBindings = {{0, 8u * sizeof(float), 0}, {1, 4u * sizeof(float), 0}};
    pipelineDesc.vertexAttributes = {{0, 0, Format::R32G32B32_FLOAT, 0},
        {2, 0, Format::R32G32_FLOAT, 6u * sizeof(float)}, {4, 1, Format::R32G32B32A32_FLOAT, 0}};
    const auto pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());
    registry.RegisterSubmesh({GUID::Generate(), 0}, Level("padding", 11, 0));
    auto mesh = ColouredChain();
    mesh.ExtraLODs.insert(mesh.ExtraLODs.begin(), {1, 0, 2});
    mesh.ExtraLODVertices.insert(mesh.ExtraLODVertices.begin(), Vector<Vertex>{});
    mesh.ExtraLODColor0.insert(mesh.ExtraLODColor0.begin(), Vector<float>{});
    auto handle = registry.RegisterSubmesh({GUID::Generate(), 0}, mesh);
    const auto* entry = registry.Find(handle); ASSERT_NE(entry, nullptr);
    ASSERT_EQ(entry->lodCount, 4u);
    const auto& row = scene->GetMeshes()[entry->gpuMeshIndex];
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(registry.TryGetDrawableBindings(*entry, bindings));
    for (uint32_t lod = 0; lod < 4; ++lod) {
        SCOPED_TRACE(lod);
        TextureDesc targetDesc{};
        targetDesc.width = 16; targetDesc.height = 1;
        targetDesc.format = uint32_t(TextureFormat::R32G32B32A32_FLOAT);
        targetDesc.usage = uint32_t(TextureUsage::RenderTarget | TextureUsage::TransferSrc);
        const auto color = device->CreateTexture(targetDesc), position = device->CreateTexture(targetDesc);
        ASSERT_TRUE(color.IsValid()); ASSERT_TRUE(position.IsValid());
        const auto colorRead = device->CreateReadbackBuffer(16 * 4 * sizeof(float));
        const auto positionRead = device->CreateReadbackBuffer(16 * 4 * sizeof(float));
        auto cmd = device->CreateCommandList(IDevice::QueueType::Graphics);
        cmd->Begin();
        for (auto texture : {color, position})
            cmd->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc pass{};
        pass.colorTargetCount = 2; pass.colorTargets[0] = color; pass.colorTargets[1] = position;
        for (int i = 0; i < 2; ++i) {
            pass.clearColor[i] = true; pass.colorStoreOp[i] = RenderPassDesc::StoreOp::Store;
            pass.clearColorValue[i] = ColorLinear(-1.0f, -1.0f, -1.0f, -1.0f);
        }
        cmd->BeginRenderPass(pass);
        cmd->SetViewport(0, 0, 16, 1); cmd->SetScissor(0, 0, 16, 1);
        cmd->SetPipeline(pipeline);
        cmd->SetVertexBuffer(bindings.coreVB, 0); cmd->SetVertexBuffer(bindings.colorVB, 1);
        cmd->SetIndexBuffer(bindings.indexBuffer, IndexType::Uint16);
        const uint32_t base = row.vertexOffset + row.lodVertexOffset[lod];
        cmd->SetPushConstants(base);
        cmd->DrawIndexed(row.lodIndexCount[lod], 1, row.lodIndexOffset[lod], static_cast<int32_t>(base));
        cmd->EndRenderPass();
        for (auto texture : {color, position})
            cmd->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::RenderTarget, ResourceState::CopySource));
        cmd->CopyTextureToBuffer(color, colorRead, 16, 1);
        cmd->CopyTextureToBuffer(position, positionRead, 16, 1);
        cmd->End(); std::vector<CommandList*> commands{cmd.get()};
        device->ExecuteCommandLists(commands); device->WaitForIdle();
        const auto* gotColor = static_cast<const float*>(device->MapBuffer(colorRead));
        const auto* gotPosition = static_cast<const float*>(device->MapBuffer(positionRead));
        ASSERT_NE(gotColor, nullptr); ASSERT_NE(gotPosition, nullptr);
        const auto& vertices = lod < 2 ? mesh.Vertices : mesh.ExtraLODVertices[lod - 1];
        const auto& colours = lod < 2 ? mesh.Color0 : mesh.ExtraLODColor0[lod - 1];
        for (uint32_t i = 0; i < 16; ++i) {
            const auto& indices = mesh.LODIndices(lod);
            if (std::find(indices.begin(), indices.end(), i) == indices.end()) {
                EXPECT_FLOAT_EQ(gotColor[i * 4], -1.0f); continue;
            }
            for (uint32_t c = 0; c < 4; ++c) EXPECT_FLOAT_EQ(gotColor[i * 4 + c], colours[i * 4 + c]);
            for (uint32_t c = 0; c < 3; ++c) EXPECT_FLOAT_EQ(gotPosition[i * 4 + c], vertices[i].Position[c]);
            EXPECT_FLOAT_EQ(gotPosition[i * 4 + 3], vertices[i].TexCoords[0]);
        }
        device->UnmapBuffer(colorRead); device->UnmapBuffer(positionRead);
        device->DestroyBuffer(colorRead); device->DestroyBuffer(positionRead);
        device->DestroyTexture(color); device->DestroyTexture(position);
    }
    device->DestroyPipeline(pipeline);
}

TEST_F(AuthoredColourGPU, InvalidRawRgbaOrMorphChainFallsBackWithoutExtraThresholds) {
    for (uint32 bad = 0; bad < 7; ++bad) {
        SCOPED_TRACE(bad);
        auto mesh = ColouredChain(); mesh.ExtraLODCoverage = {0.8f, 0.4f};
        switch (bad) {
        case 0: mesh.Color0.pop_back(); break;
        case 1: mesh.Color0[0] = std::numeric_limits<float>::quiet_NaN(); break;
        case 2: mesh.ExtraLODColor0[0].pop_back(); break;
        case 3: mesh.ExtraLODColor0[1][3] = std::numeric_limits<float>::infinity(); break;
        case 4: mesh.ExtraLODColor0.clear(); break;
        case 5: mesh.Color0.clear(); break;
        case 6: mesh.MorphTargets.resize(1); break;
        }
        const auto handle = registry.RegisterSubmesh({GUID::Generate(), 0}, mesh);
        ASSERT_TRUE(handle.IsValid());
        const auto* entry = registry.Find(handle); ASSERT_NE(entry, nullptr);
        EXPECT_EQ(entry->lodCount, 1u); EXPECT_FALSE(entry->lodAuthored);
        EXPECT_EQ(entry->lodCoverageCount, 0u);
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(registry.TryGetDrawableBindings(*entry, bindings));
        const bool validBase = bad != 0u && bad != 1u && bad != 5u;
        EXPECT_EQ(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasColor), validBase);
        EXPECT_EQ(bindings.colorVB.IsValid(), validBase);
        const auto& row = scene->GetMeshes()[entry->gpuMeshIndex];
        for (uint32 level = 1; level < 4; ++level) {
            EXPECT_EQ(row.lodIndexCount[level], 0u);
            EXPECT_EQ(row.lodVertexOffset[level], 0u);
        }
    }
}

TEST(AuthoredLODColours, OwnVertexStreamSupportIsTheSingleRuleUploadAndTheInspectorShare) {
    const auto coloured = ColouredChain();
    EXPECT_TRUE(coloured.OwnVertexLODStreamsSupported());
    // The shared resolver is what both the GPU upload and the editor's provenance
    // badge read, so a coloured chain must survive it with all levels admitted.
    EXPECT_EQ(ResolveMeshLODGeometry(coloured).LevelCount, coloured.LODCount());
    EXPECT_EQ(ResolveMeshLODGeometry(coloured).Issue, MeshLODGeometryIssue::None);

    Mesh colourless = Assemble(0, Family())[1];
    ASSERT_TRUE(colourless.Color0.empty());
    ASSERT_TRUE(colourless.HasOwnVertexLODs());
    EXPECT_TRUE(colourless.OwnVertexLODStreamsSupported());

    for (uint32 unsupported = 0; unsupported < 6u; ++unsupported) {
        SCOPED_TRACE(unsupported);
        Mesh mesh = coloured;
        switch (unsupported) {
        case 0: mesh.ExtraLODColor0[0].pop_back(); break;
        case 1: mesh.ExtraLODColor0[1][0] = std::numeric_limits<float>::infinity(); break;
        case 2: mesh.TexCoords1.assign(mesh.Vertices.size() * 2u, 0.5f); break;
        case 3:
            mesh.Skinned = true;
            mesh.Joints0.assign(mesh.Vertices.size() * 4u, 0u);
            mesh.Weights0.assign(mesh.Vertices.size() * 4u, 0.25f);
            break;
        case 4: mesh.MorphTargets.resize(1); break;
        case 5: mesh.ExtraTexCoords = {Vector<float>(mesh.Vertices.size() * 2u, 0.25f)}; break;
        }
        EXPECT_FALSE(mesh.OwnVertexLODStreamsSupported());
        EXPECT_EQ(ResolveMeshLODGeometry(mesh).LevelCount, 1u);
        EXPECT_EQ(ResolveMeshLODGeometry(mesh).Issue, MeshLODGeometryIssue::UnsupportedStreams);
    }
}

// An FBX LOD group stores its levels as node children, and lod_levels only
// promises to run parallel to that child order. Real exports do write them out
// of order — some exported trees store LOD1, LOD2, LOD0 — so taking the stored
// order as the level order renders a tree that gets denser as it recedes.
TEST(AuthoredLODOrder, LevelOrderComesFromGroupDataNotChildOrder) {
    // Child order LOD1, LOD2, LOD0, as such an exported tree stores it.
    const Vector<uint32> storedOrder{0u, 1u, 2u};

    Vector<FbxLodGroupChild> byDistance(3);
    byDistance[0].SwitchDistance = 25.0f;  byDistance[0].Name = "Tree_LOD1";
    byDistance[1].SwitchDistance = 60.0f;  byDistance[1].Name = "Tree_LOD2";
    byDistance[2].SwitchDistance = 0.0f;   byDistance[2].Name = "Tree_LOD0";
    // World units: `distance` is the minimum distance at which a level shows, so
    // it rises with coarseness. Here the names agree with it, so the distances
    // stand and may seed switch coverages.
    auto world = ResolveFbxLodGroupOrder(byDistance, false);
    EXPECT_EQ(world.Levels, (Vector<uint32>{2u, 0u, 1u}));
    EXPECT_NE(world.Levels, storedOrder);
    EXPECT_TRUE(world.FromSwitchDistances);

    // Screen percentage inverts the comparison, not the meaning. Asserted on
    // children with no level names, so only the distances can decide it.
    Vector<FbxLodGroupChild> unnamed = byDistance;
    for (auto& child : unnamed) child.Name = "Tree";
    EXPECT_EQ(ResolveFbxLodGroupOrder(unnamed, false).Levels, (Vector<uint32>{2u, 0u, 1u}));
    EXPECT_EQ(ResolveFbxLodGroupOrder(unnamed, true).Levels, (Vector<uint32>{1u, 0u, 2u}));
    EXPECT_TRUE(ResolveFbxLodGroupOrder(unnamed, true).FromSwitchDistances);

    // Read as percentages the same distances contradict the names, and the names
    // win — see LevelNamesOutrankSwitchDistancesThatContradictThem.
    const auto contradicted = ResolveFbxLodGroupOrder(byDistance, true);
    EXPECT_EQ(contradicted.Levels, (Vector<uint32>{2u, 0u, 1u}));
    EXPECT_FALSE(contradicted.FromSwitchDistances);
    EXPECT_EQ(contradicted.OverriddenDistanceOrder, (Vector<uint32>{1u, 0u, 2u}));

    // Names decide when the thresholds cannot: non-finite, or all equal. The
    // distances are then not the artist's, so the caller must not consume them.
    Vector<FbxLodGroupChild> byName = byDistance;
    byName[0].SwitchDistance = std::numeric_limits<float>::quiet_NaN();
    auto named = ResolveFbxLodGroupOrder(byName, false);
    EXPECT_EQ(named.Levels, (Vector<uint32>{2u, 0u, 1u}));
    EXPECT_FALSE(named.FromSwitchDistances);
    for (auto& child : byName) child.SwitchDistance = 0.0f;
    EXPECT_EQ(ResolveFbxLodGroupOrder(byName, false).Levels, (Vector<uint32>{2u, 0u, 1u}));
    EXPECT_FALSE(ResolveFbxLodGroupOrder(byName, true).FromSwitchDistances);

    // Neither usable: the caller is told rather than handed a guess.
    Vector<FbxLodGroupChild> neither = byName;
    for (auto& child : neither) child.Name = "Tree";
    EXPECT_TRUE(ResolveFbxLodGroupOrder(neither, false).Levels.empty());
    Vector<FbxLodGroupChild> duplicateLevels = byName;
    duplicateLevels[2].Name = "Tree_LOD1";
    EXPECT_TRUE(ResolveFbxLodGroupOrder(duplicateLevels, false).Levels.empty());

    // A group already stored finest-first is left exactly as it is.
    Vector<FbxLodGroupChild> inOrder(3);
    for (uint32 i = 0; i < 3u; ++i) {
        inOrder[i].SwitchDistance = static_cast<float>(i) * 10.0f;
        inOrder[i].Name = "Tree_LOD" + std::to_string(i);
    }
    EXPECT_EQ(ResolveFbxLodGroupOrder(inOrder, false).Levels, storedOrder);
}

// ufbx synthesises lod_levels[0] (0 in world units, 100 as a screen percentage)
// and fills the rest positionally. A two-level group whose own thresholds are
// non-finite therefore offers a usable-looking 100 at child 0 that belongs to no
// level the artist wrote. Consuming it as LOD1's switch coverage of 1.0 would
// retire LOD0 at every coverage below full screen, so the names branch must
// leave the distances alone and let the default table apply.
TEST(AuthoredLODOrder, NameOrderedGroupDoesNotInheritSyntheticSwitchDistances) {
    Vector<FbxLodGroupChild> children(2);
    children[0].SwitchDistance = 100.0f; // ufbx's synthetic relative level-0 entry
    children[0].Name = "Sibling_LOD1";
    children[1].SwitchDistance = std::numeric_limits<float>::infinity(); // Thresholds|Level0
    children[1].Name = "Sibling_LOD0";

    const auto resolved = ResolveFbxLodGroupOrder(children, true);
    EXPECT_EQ(resolved.Levels, (Vector<uint32>{1u, 0u}));
    EXPECT_FALSE(resolved.FromSwitchDistances)
        << "a non-finite threshold set is not a threshold set; its neighbour is not a switch point";

    // And the assembler must survive a chain that carries no distances at all,
    // falling back to the default table rather than reading past the vector.
    Vector<Mesh> meshes{Level("Sibling", 6, 0, false), Level("Sibling_lower", 4, 1, false)};
    meshes[0].SourceNodeIndex = 0; meshes[1].SourceNodeIndex = 1;
    FbxLodGroup group; group.Lod0Node = 0; group.LowerNodes = {1};
    group.RelativeDistances = true; // SwitchDistances deliberately left empty
    AssembleFbxLodGroupChains(meshes, {group}, "synthetic distances");
    ASSERT_EQ(meshes.size(), 1u);
    EXPECT_EQ(meshes[0].LODCount(), 2u);
    EXPECT_TRUE(meshes[0].ExtraLODCoverage.empty())
        << "no authored coverage means the default threshold table, not a fabricated one";
}

// A multi-material LOD-group node names its submeshes "<node>_<part>", so when
// the node carries the level tag the tag sits in the middle. Deriving the level
// order changes WHICH child is the base, which changes that tag — and scenes
// bind these renderers by name. Scenes address these trees as "..._LOD1_<part>"
// because the file stored LOD1 first; the same submesh imports as
// "..._LOD0_<part>" and must still resolve, or every leaves entity
// silently falls back to submesh 0 and draws bark.
TEST(AuthoredLODOrder, RenamedBaseSubmeshStillResolvesForNameBoundRenderers) {
    using namespace GameEngine::Components;
    const std::string_view authored = "Tree_A_01_LOD1_1"; // as a scene stores it
    const std::string_view imported = "Tree_A_01_LOD0_1"; // as the import exposes it
    EXPECT_EQ(HashMeshName(authored), HashMeshName(imported));

    // The part index still separates bark from leaves.
    EXPECT_NE(HashMeshName(imported), HashMeshName("Tree_A_01_LOD0_0"));
    EXPECT_NE(HashMeshName(authored), HashMeshName("Tree_A_01_LOD1_0"));

    // A group already stored in order keeps binding (the Sapling case).
    EXPECT_EQ(HashMeshName("Sapling_01_LOD0_1"),
              HashMeshName("Sapling_01_LOD0_1"));

    // A TRAILING _LOD<N> is still not folded: these are distinct siblings.
    EXPECT_NE(HashMeshName("Torso"), HashMeshName("Torso_LOD1"));
    // A plain part suffix with no level tag is untouched.
    EXPECT_NE(HashMeshName("Tree_0"), HashMeshName("Tree_1"));
    EXPECT_EQ(HashMeshName("Tree_0"), HashMeshName("tree_0")); // case still folds
}

// Two tree groups of one exported file carry finite percentage thresholds 4 and
// 2 alongside the same inverted child order, so the distances are usable and
// agree with the file's mistake. A `_LOD<N>` on a node is what a person typed;
// the positional thresholds are what the exporter emitted around whatever order
// it chose. Names therefore win a disagreement, and the distances that lost must
// not seed switch coverages.
TEST(AuthoredLODOrder, LevelNamesOutrankSwitchDistancesThatContradictThem) {
    Vector<FbxLodGroupChild> young(3);
    young[0].SwitchDistance = 100.0f; young[0].Name = "Young_LOD1"; // ufbx's synthetic level-0 entry
    young[1].SwitchDistance = 4.0f;   young[1].Name = "Young_LOD2";
    young[2].SwitchDistance = 2.0f;   young[2].Name = "Young_LOD0";

    const auto resolved = ResolveFbxLodGroupOrder(young, true);
    EXPECT_EQ(resolved.Levels, (Vector<uint32>{2u, 0u, 1u}));
    EXPECT_FALSE(resolved.FromSwitchDistances);
    EXPECT_EQ(resolved.OverriddenDistanceOrder, (Vector<uint32>{0u, 1u, 2u}))
        << "the caller reports both orders, so the file's disagreement is visible";

    // Agreement leaves the distances in charge: they are the artist's switch points.
    Vector<FbxLodGroupChild> agreeing(3);
    agreeing[0].SwitchDistance = 100.0f; agreeing[0].Name = "Tree_LOD0";
    agreeing[1].SwitchDistance = 4.0f;   agreeing[1].Name = "Tree_LOD1";
    agreeing[2].SwitchDistance = 2.0f;   agreeing[2].Name = "Tree_LOD2";
    const auto kept = ResolveFbxLodGroupOrder(agreeing, true);
    EXPECT_EQ(kept.Levels, (Vector<uint32>{0u, 1u, 2u}));
    EXPECT_TRUE(kept.FromSwitchDistances);
    EXPECT_TRUE(kept.OverriddenDistanceOrder.empty());

    // Unnumbered names leave the distances in charge even when they invert.
    Vector<FbxLodGroupChild> unnamed = young;
    for (auto& child : unnamed) child.Name = "Young";
    const auto distancesOnly = ResolveFbxLodGroupOrder(unnamed, true);
    EXPECT_EQ(distancesOnly.Levels, (Vector<uint32>{0u, 1u, 2u}));
    EXPECT_TRUE(distancesOnly.FromSwitchDistances);
}

TEST(AuthoredSkinnedLevels, TheNamesRouteKeepsASkinnedChainInOneMesh) { ExpectOneSkinnedChain(0u); }

TEST(AuthoredSkinnedLevels, TheSlotsRouteKeepsASkinnedChainInOneMesh) { ExpectOneSkinnedChain(1u); }

TEST(AuthoredSkinnedLevels, TheMsftLodRouteKeepsASkinnedChainInOneMesh) { ExpectOneSkinnedChain(2u); }

TEST(AuthoredSkinnedLevels, TheFbxLodGroupRouteKeepsASkinnedChainInOneMesh) { ExpectOneSkinnedChain(3u); }

TEST(AuthoredSkinnedLevels, ALevelWithFourInfluencesJoinsABaseWithEight) {
    const auto meshes = Assemble(0u, SkinnedFamily(8u));
    ASSERT_EQ(meshes.size(), 1u);
    EXPECT_TRUE(meshes[0].HasSkinning1());
    EXPECT_EQ(ResolveMeshLODGeometry(meshes[0]).LevelCount, 3u);
    ASSERT_EQ(meshes[0].ExtraLODStreams.size(), 2u);
    EXPECT_EQ(meshes[0].ExtraLODStreams[0].Joints1, Vector<uint16>(20u, uint16(0)));
    EXPECT_EQ(meshes[0].ExtraLODStreams[0].Weights1, Vector<float>(20u, 0.0f));
}

TEST(AuthoredSkinnedLevels, ASlotLevelsJointsMoveToTheModelsBonesByName) {
    const auto model = Bones({"Hips", "Spine", "Head"});
    Mesh level = SkinnedLevel("Body", 2, 1, 4u);
    level.Joints0 = {0, 1, 2, 3, 2, 0, 1, 3}; // joint 3 has weight 0 on both vertices
    level.Weights0 = {0.5f, 0.25f, 0.25f, 0.0f, 0.5f, 0.25f, 0.25f, 0.0f};
    ASSERT_TRUE(MapJointsByName(level, Bones({"Head", "Hips", "Spine", "Tail"}), model));
    EXPECT_EQ(level.Joints0, (Vector<uint16>{2, 0, 1, 0, 1, 2, 0, 0}));

    Mesh unknown = SkinnedLevel("Body", 1, 1, 4u);
    unknown.Joints0 = {3, 0, 0, 0};
    EXPECT_FALSE(MapJointsByName(unknown, Bones({"Head", "Hips", "Spine", "Tail"}), model));

    auto otherBind = Bones({"Hips", "Spine", "Head"});
    otherBind.InverseBind[12] = 0.5f; // Hips bound one half unit away
    Mesh moved = SkinnedLevel("Body", 1, 1, 4u);
    moved.Joints0 = {0, 1, 2, 2};
    EXPECT_FALSE(MapJointsByName(moved, otherBind, model));

    auto otherFrame = Bones({"Hips", "Spine", "Head"});
    otherFrame.MeshRootWorld.Data()[12] = 0.5f; // the slot file's mesh node sits one half unit away
    Mesh elsewhere = SkinnedLevel("Body", 1, 1, 4u);
    elsewhere.Joints0 = {0, 1, 2, 2};
    EXPECT_FALSE(MapJointsByName(elsewhere, otherFrame, model)) << "equal binds in another frame draw elsewhere";
}

// A glTF skeleton: a bone per node of `nodes`, and a skin that lists the nodes `joints`. A vertex's joint indexes
// `joints`, and the palette reads that node (PoseToSkinMatrices).
Animation::SkeletonData SkinOf(std::initializer_list<const char*> nodes, std::initializer_list<uint32> joints) {
    auto skeleton = Bones(nodes);
    skeleton.JointNodes.assign(joints);
    skeleton.SkinJointCount = static_cast<uint32>(skeleton.JointNodes.size());
    return skeleton;
}

TEST(AuthoredSkinnedLevels, ASlotLevelsJointsNameTheSameBonesThroughBothJointTables) {
    const auto model = SkinOf({"Mesh", "Hips", "Spine", "Head"}, {1u, 2u, 3u});  // joints Hips, Spine, Head
    const auto slot = SkinOf({"Head", "Spine", "Hips", "Mesh"}, {1u, 0u, 2u, 3u}); // joints Spine, Head, Hips, Mesh
    Mesh level = SkinnedLevel("Body", 1, 1, 4u);
    level.Joints0 = {0, 1, 2, 3}; // the Mesh joint has weight 0
    level.Weights0 = {0.5f, 0.25f, 0.25f, 0.0f};
    const Vector<uint16> before = level.Joints0;
    ASSERT_TRUE(MapJointsByName(level, slot, model));
    for (size_t i = 0; i < 3u; ++i)
        EXPECT_EQ(model.BoneNames[model.JointNodes[level.Joints0[i]]], slot.BoneNames[slot.JointNodes[before[i]]]);

    Mesh weighted = SkinnedLevel("Body", 1, 1, 4u);
    weighted.Joints0 = {3, 0, 0, 0}; // the Mesh node is a bone of the model but no joint of its skin
    EXPECT_FALSE(MapJointsByName(weighted, slot, model));
}

namespace {

// One skinned triangle of a binary glTF: its mesh name, its node, and the joint of the one influence of each vertex.
struct SkinnedTriangle {
    std::string_view Name;
    size_t Node = 0;
    std::array<uint16, 3> VertexJoints{};
};

// A binary glTF with one skinned triangle on each node of `meshes`. One skin lists the nodes `joints`, and a last node
// "Armature" is their common root. Every node stands at the origin and the skin has no inverse binds, so each bone
// binds at the identity in every file.
std::string SkinnedTrianglesGlb(std::initializer_list<std::string_view> nodes, std::initializer_list<uint32> joints,
                                std::initializer_list<SkinnedTriangle> meshes) {
    std::string bin;
    for (const Mathematics::Vector3& position : {Mathematics::Vector3(0.0f, 0.0f, 0.0f),
                                                 Mathematics::Vector3(1.0f, 0.0f, 0.0f),
                                                 Mathematics::Vector3(0.0f, 1.0f, 0.0f)})
        TestFiles::AppendVector3Bytes(bin, position);
    for (size_t vertex = 0; vertex < 3u; ++vertex)
        for (const float weight : {1.0f, 0.0f, 0.0f, 0.0f})
            bin.append(reinterpret_cast<const char*>(&weight), sizeof(weight));
    for (const uint16 index : {uint16{0}, uint16{1}, uint16{2}, uint16{0}}) // the last index pads to 4 bytes
        TestFiles::AppendUint16Bytes(bin, index);
    for (const SkinnedTriangle& mesh : meshes)
        for (const uint16 joint : mesh.VertexJoints)
            for (const uint16 value : {joint, uint16{0}, uint16{0}, uint16{0}})
                TestFiles::AppendUint16Bytes(bin, value);

    // Positions 36 bytes, weights 48, indices 6 (and 2 of padding), then the joints of each mesh, 24 bytes each.
    std::string nodeList, sceneList, jointList, meshList, accessorList, viewList;
    for (size_t node = 0; node < nodes.size(); ++node) {
        std::string drawn;
        for (size_t mesh = 0; mesh < meshes.size(); ++mesh)
            if (meshes.begin()[mesh].Node == node)
                drawn = std::format(R"(,"mesh":{},"skin":0)", mesh);
        nodeList += std::format(R"({{"name":"{}"{}}},)", nodes.begin()[node], drawn);
        if (std::ranges::find(joints, static_cast<uint32>(node)) == joints.end())
            sceneList += std::format("{},", node);
    }
    for (const uint32 joint : joints)
        jointList += std::format("{}{}", jointList.empty() ? "" : ",", joint);
    nodeList += std::format(R"({{"name":"Armature","children":[{}]}})", jointList);
    sceneList += std::format("{}", nodes.size());
    for (size_t mesh = 0; mesh < meshes.size(); ++mesh) {
        const std::string_view separator = mesh == 0 ? "" : ",";
        meshList += std::format(R"({}{{"name":"{}","primitives":[{{"attributes":)"
                                R"({{"POSITION":0,"WEIGHTS_0":1,"JOINTS_0":{}}},"indices":2}}]}})",
                                separator, meshes.begin()[mesh].Name, 3u + mesh);
        accessorList += std::format(R"(,{{"bufferView":{},"componentType":5123,"count":3,"type":"VEC4"}})", 3u + mesh);
        viewList += std::format(R"(,{{"buffer":0,"byteOffset":{},"byteLength":24}})", 92u + 24u * mesh);
    }
    return TestFiles::BinaryGltf(std::format(
        R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[{}]}}],"nodes":[{}],)"
        R"("skins":[{{"joints":[{}]}}],"meshes":[{}],"accessors":[)"
        R"({{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}},)"
        R"({{"bufferView":1,"componentType":5126,"count":3,"type":"VEC4"}},)"
        R"({{"bufferView":2,"componentType":5123,"count":3,"type":"SCALAR"}}{}],"bufferViews":[)"
        R"({{"buffer":0,"byteOffset":0,"byteLength":36}},{{"buffer":0,"byteOffset":36,"byteLength":48}},)"
        R"({{"buffer":0,"byteOffset":84,"byteLength":6}}{}],"buffers":[{{"byteLength":{}}}]}})",
        sceneList, nodeList, jointList, meshList, accessorList, viewList, bin.size()), bin);
}

// A binary glTF with one skinned triangle "Body" on node `meshNode` of `nodes`.
std::string SkinnedTriangleGlb(std::initializer_list<std::string_view> nodes, size_t meshNode,
                               std::initializer_list<uint32> joints, const std::array<uint16, 3>& vertexJoints) {
    return SkinnedTrianglesGlb(nodes, joints, {{"Body", meshNode, vertexJoints}});
}

void WriteBytes(const std::filesystem::path& path, const std::string& bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// The name of the bone that joint `joint` of `skeleton`'s skin reads, or "" when the skin has no such joint.
std::string BoneOfSkinJoint(const Animation::SkeletonData& skeleton, uint16 joint) {
    if (joint >= skeleton.JointNodes.size() || skeleton.JointNodes[joint] >= skeleton.BoneNames.size())
        return {};
    return skeleton.BoneNames[skeleton.JointNodes[joint]];
}

size_t LinesWith(const std::vector<std::string>& lines, std::string_view text) {
    return static_cast<size_t>(std::ranges::count_if(
        lines, [text](const std::string& line) { return line.find(text) != std::string::npos; }));
}

} // namespace

// Through the model's load: a skinned slot file lists the same bones in another node order and another joint order,
// and the level's vertices are weighted to the same bones by name as the base's. A slot file weighted to a bone that
// the model lacks is left out with one warning, and the model loads without it.
TEST(AuthoredSkinnedLevels, ALoadedModelsSlotLevelNamesTheSameBonesAsItsBase) {
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("skinned_lod_slot")};
    const fs::path root = temporary.Path() / "Assets";
    // Model: joints Root, Arm, Tip. Each vertex reads one bone: (0,0,0) Root, (1,0,0) Arm, (0,1,0) Tip.
    const std::string model = SkinnedTriangleGlb({"Body", "Root", "Arm", "Tip"}, 0, {1, 2, 3}, {0, 1, 2});
    WriteBytes(root / "Models/Hero.glb", model);
    WriteBytes(root / "Models/Tailed.glb", model);
    // Slot: nodes Tip, Arm, Root, Body; joints Arm, Tip, Root; the same bone for each vertex.
    WriteBytes(root / "Models/HeroLow.glb", SkinnedTriangleGlb({"Tip", "Arm", "Root", "Body"}, 3, {1, 0, 2}, {2, 0, 1}));
    // Slot: the third vertex reads Tail, which the model has not.
    WriteBytes(root / "Models/TailedLow.glb", SkinnedTriangleGlb({"Root", "Arm", "Tail", "Body"}, 3, {0, 1, 2}, {0, 1, 2}));

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root, nullptr, temporary.Path() / "UserData/AssetDatabase.assetdb",
                                  temporary.Path() / "UserData/.Cache/AssetDatabase"));
    assets.WaitForStartupScan();
    AssetRegistry& registry = assets.GetRegistry();
    ASSERT_TRUE(SaveLodSlotRef(registry, root / "Models/Hero.glb", 1,
                               registry.GetAssetGUID(root / "Models/HeroLow.glb"), "Models/HeroLow.glb"));
    ASSERT_TRUE(SaveLodSlotRef(registry, root / "Models/Tailed.glb", 1,
                               registry.GetAssetGUID(root / "Models/TailedLow.glb"), "Models/TailedLow.glb"));
    std::vector<std::string> lines;
    {
        AssetManager::ScopedThreadAssetManager context(&assets);
        ModelAsset hero(registry.GetAssetGUID(root / "Models/Hero.glb"), root / "Models/Hero.glb");
        ASSERT_TRUE(hero.Load());
        hero.PostLoad();
        ASSERT_EQ(hero.GetMeshes().size(), 1u);
        const Mesh& body = hero.GetMeshes()[0];
        ASSERT_TRUE(body.IsSkinned());
        ASSERT_EQ(body.ExtraLODs.size(), 1u) << "the slot level is taken";
        ASSERT_EQ(body.ExtraLODStreams.size(), 1u);
        ASSERT_EQ(body.ExtraLODVertices[0].size(), 3u);
        const MeshLevelStreams& level = body.ExtraLODStreams[0];
        ASSERT_EQ(level.Joints0.size(), 12u);
        const Animation::SkeletonData* skeleton =
            Engine::Renderer::SkeletonStore::Instance().Get(hero.GetSkeletonId());
        ASSERT_NE(skeleton, nullptr);
        for (size_t vertex = 0; vertex < 3u; ++vertex) {
            SCOPED_TRACE(vertex);
            const Vertex& point = body.ExtraLODVertices[0][vertex];
            const auto same = std::ranges::find_if(body.Vertices, [&point](const Vertex& base) {
                return std::memcmp(base.Position, point.Position, sizeof(point.Position)) == 0;
            });
            ASSERT_NE(same, body.Vertices.end());
            const size_t base = static_cast<size_t>(same - body.Vertices.begin());
            ASSERT_EQ(level.Weights0[vertex * 4u], 1.0f);
            ASSERT_EQ(body.Weights0[base * 4u], 1.0f);
            const std::string bone = BoneOfSkinJoint(*skeleton, level.Joints0[vertex * 4u]);
            EXPECT_FALSE(bone.empty()) << "joint " << level.Joints0[vertex * 4u] << " is no joint of the model's skin";
            EXPECT_EQ(bone, BoneOfSkinJoint(*skeleton, body.Joints0[base * 4u]));
        }

        TestLog::ScopedEngineLogCapture capture(&lines);
        Logger::Log::Info("capture is live");
        ModelAsset tailed(registry.GetAssetGUID(root / "Models/Tailed.glb"), root / "Models/Tailed.glb");
        ASSERT_TRUE(tailed.Load());
        tailed.PostLoad();
        Logger::Log::Flush();
        ASSERT_EQ(tailed.GetMeshes().size(), 1u);
        EXPECT_TRUE(tailed.GetMeshes()[0].IsSkinned());
        EXPECT_TRUE(tailed.GetMeshes()[0].ExtraLODs.empty()) << "the slot level is left out";
    }
    assets.Shutdown();
    EXPECT_EQ(LinesWith(lines, "capture is live"), 1u);
    EXPECT_EQ(LinesWith(lines, "AuthoredLOD[Tailed.glb]"), 1u) << testing::PrintToString(lines);
    EXPECT_EQ(LinesWith(lines, "AuthoredLOD[Tailed.glb]: LOD1 slot mesh 'Body'"), 1u) << testing::PrintToString(lines);
}

namespace {

// A model file loaded with its LOD1 slot file: the model's meshes, the slot file's own mesh count, and the log lines
// of the model's load.
struct LoadedWithSlot {
    Vector<Mesh> Meshes;
    size_t SlotFileMeshes = 0;
    std::vector<std::string> Lines;
};

// Writes `model` as Models/Model.glb and `slot` as its LOD1 slot file Models/ModelLow.glb, then loads the model.
void LoadWithLodSlot(const std::string& model, const std::string& slot, LoadedWithSlot& out) {
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("skinned_lod_slot_meshes")};
    const fs::path root = temporary.Path() / "Assets";
    WriteBytes(root / "Models/Model.glb", model);
    WriteBytes(root / "Models/ModelLow.glb", slot);
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root, nullptr, temporary.Path() / "UserData/AssetDatabase.assetdb",
                                  temporary.Path() / "UserData/.Cache/AssetDatabase"));
    assets.WaitForStartupScan();
    AssetRegistry& registry = assets.GetRegistry();
    ASSERT_TRUE(SaveLodSlotRef(registry, root / "Models/Model.glb", 1,
                               registry.GetAssetGUID(root / "Models/ModelLow.glb"), "Models/ModelLow.glb"));
    {
        AssetManager::ScopedThreadAssetManager context(&assets);
        ModelAsset low(registry.GetAssetGUID(root / "Models/ModelLow.glb"), root / "Models/ModelLow.glb");
        ASSERT_TRUE(low.Load());
        out.SlotFileMeshes = low.GetMeshes().size();
        TestLog::ScopedEngineLogCapture capture(&out.Lines);
        ModelAsset loaded(registry.GetAssetGUID(root / "Models/Model.glb"), root / "Models/Model.glb");
        ASSERT_TRUE(loaded.Load());
        loaded.PostLoad();
        Logger::Log::Flush();
        out.Meshes = loaded.GetMeshes();
    }
    assets.Shutdown();
}

// A slot file with two skinned meshes: "Body" is weighted to Tail, which the models have not, so it is left out;
// "Cape" is weighted to Root and Arm.
std::string BodyAndCapeSlotGlb() {
    return SkinnedTrianglesGlb({"Root", "Arm", "Tail", "Body", "Cape"}, {0, 1, 2},
                               {{"Body", 3, {0, 1, 2}}, {"Cape", 4, {0, 1, 0}}});
}

} // namespace

// The level of a lone mesh is never the other mesh of a slot file whose match was left out.
TEST(AuthoredSkinnedLevels, ALoneMeshWhoseSlotMatchIsLeftOutGetsNoLevel) {
    LoadedWithSlot loaded;
    ASSERT_NO_FATAL_FAILURE(LoadWithLodSlot(
        SkinnedTriangleGlb({"Body", "Root", "Arm", "Tip"}, 0, {1, 2, 3}, {0, 1, 2}), BodyAndCapeSlotGlb(), loaded));
    ASSERT_EQ(loaded.SlotFileMeshes, 2u) << "the slot file keeps two meshes";
    ASSERT_EQ(loaded.Meshes.size(), 1u);
    EXPECT_TRUE(loaded.Meshes[0].ExtraLODs.empty()) << "Cape became the level of Body";
    EXPECT_EQ(LinesWith(loaded.Lines, "AuthoredLOD[Model.glb]"), 1u) << testing::PrintToString(loaded.Lines);
    EXPECT_EQ(LinesWith(loaded.Lines, "AuthoredLOD[Model.glb]: LOD1 slot mesh 'Body'"), 1u);
}

// A slot mesh that is left out gives one warning, not a second "no name match" for the mesh it would serve.
TEST(AuthoredSkinnedLevels, ASlotMeshLeftOutGivesOneWarningAndItsSiblingKeepsItsLevel) {
    LoadedWithSlot loaded;
    ASSERT_NO_FATAL_FAILURE(LoadWithLodSlot(
        SkinnedTrianglesGlb({"Body", "Cape", "Root", "Arm", "Tip"}, {2, 3, 4},
                            {{"Body", 0, {0, 1, 2}}, {"Cape", 1, {0, 1, 0}}}),
        BodyAndCapeSlotGlb(), loaded));
    ASSERT_EQ(loaded.Meshes.size(), 2u);
    for (const Mesh& mesh : loaded.Meshes)
        EXPECT_EQ(mesh.ExtraLODs.size(), mesh.Name == "Cape" ? 1u : 0u) << mesh.Name;
    EXPECT_EQ(LinesWith(loaded.Lines, "AuthoredLOD[Model.glb]"), 1u) << testing::PrintToString(loaded.Lines);
}

// A slot file of one mesh is the level of a model of one mesh, whatever their names.
TEST(AuthoredSkinnedLevels, ALoneSlotMeshOfAnotherNameIsTheLevelOfALoneMesh) {
    LoadedWithSlot loaded;
    ASSERT_NO_FATAL_FAILURE(LoadWithLodSlot(
        SkinnedTriangleGlb({"Body", "Root", "Arm", "Tip"}, 0, {1, 2, 3}, {0, 1, 2}),
        SkinnedTrianglesGlb({"Root", "Arm", "Tip", "BodyLow"}, {0, 1, 2}, {{"BodyLow", 3, {0, 1, 2}}}), loaded));
    ASSERT_EQ(loaded.SlotFileMeshes, 1u);
    ASSERT_EQ(loaded.Meshes.size(), 1u);
    EXPECT_EQ(loaded.Meshes[0].ExtraLODs.size(), 1u);
    EXPECT_EQ(LinesWith(loaded.Lines, "AuthoredLOD[Model.glb]"), 0u) << testing::PrintToString(loaded.Lines);
}

TEST(AuthoredSkinnedLevels, TheRayTracingPoseSkinsTheVerticesOfLevelZeroOnly) {
    MeshGPUEntry entry;
    entry.coreSubAlloc.Size = 15u * 32u;
    entry.lodCount = 4u;
    EXPECT_EQ(entry.LevelZeroVertexCount(32u), 15u); // index-only levels share LOD0's block
    entry.lodVertexOffset[2] = 7u;
    entry.lodVertexOffset[3] = 12u;
    EXPECT_EQ(entry.LevelZeroVertexCount(32u), 7u);
}

// Stays green before and after the change: a level without the base's streams does not join its chain.
TEST(AuthoredSkinnedLevels, ALevelWithoutTheBasesInfluencesIsRefused) {
    for (uint32 route = 0; route < 4u; ++route) for (uint32 bad = 0; bad < 2u; ++bad) {
        SCOPED_TRACE(route);
        SCOPED_TRACE(bad);
        auto family = SkinnedFamily(4u);
        if (bad == 0u)
            family[1] = Level("Body_LOD1", 5, 1, false); // no skin under a skinned base
        else
            family[1] = SkinnedLevel("Body_LOD1", 5, 1, 8u); // eight influences under four
        const auto meshes = Assemble(route, std::move(family));
        const Mesh* body = FindBody(meshes);
        ASSERT_NE(body, nullptr);
        EXPECT_EQ(body->LODCount(), 1u);
        EXPECT_FALSE(body->HasAuthoredLODs());
    }
}

TEST(AuthoredSkinnedLevels, TheContentHashCoversTheJointsOfALevel) {
    auto family = SkinnedFamily(4u);
    const auto first = Assemble(0u, family);
    family[1].Joints0[0] = 42u;
    const auto second = Assemble(0u, family);
    ASSERT_EQ(first.size(), 1u);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_NE(ComputeMeshContentHash(first[0]), ComputeMeshContentHash(second[0]));
}

// Skinned meshes get generated levels by default. A chain from the file wins: no level replaces it or goes below it.
TEST(AuthoredSkinnedLevels, ASkinnedChainFromTheFileGetsNoGeneratedLevel) {
    auto meshes = Assemble(0u, SkinnedFamily(4u));
    ASSERT_EQ(meshes.size(), 1u);
    const Mesh assembled = meshes[0];
    ModelAsset model(GUID::Generate(), "synthetic://character.glb");
    model.SetMeshesForTest(std::move(meshes));
    model.GenerateLODs(MeshLODConfig{});
    const Mesh& chain = model.GetMesh(0);
    EXPECT_TRUE(chain.HasAuthoredLODs());
    EXPECT_EQ(chain.LODCount(), 3u);
    EXPECT_EQ(chain.ContinuationLODCount, 0u);
    EXPECT_EQ(chain.ConfiguredLODCount(), 3u);
    ASSERT_EQ(chain.ExtraLODStreams.size(), 2u);
    for (size_t k = 0; k < 2u; ++k) {
        EXPECT_EQ(chain.ExtraLODs[k].size(), assembled.ExtraLODs[k].size());
        EXPECT_EQ(chain.ExtraLODStreams[k].Joints0, assembled.ExtraLODStreams[k].Joints0);
    }
}

TEST_F(AuthoredColourGPU, ASkinnedChainUploadsTheJointsAndWeightsOfEachLevelAtItsOffset) {
    // A mesh before and after the chain: a stream sized from LOD0 reads the next mesh's values.
    registry.RegisterSubmesh({GUID::Generate(), 0}, SkinnedLevel("before", 11, 3, 8u));
    const auto family = SkinnedFamily(8u);
    const auto meshes = Assemble(0u, family);
    ASSERT_EQ(meshes.size(), 1u);
    const auto handle = registry.RegisterSubmesh({GUID::Generate(), 0}, meshes[0]);
    registry.RegisterSubmesh({GUID::Generate(), 0}, SkinnedLevel("after", 13, 4, 8u));
    ASSERT_TRUE(handle.IsValid());
    const auto* entry = registry.Find(handle);
    ASSERT_NE(entry, nullptr);
    ASSERT_EQ(entry->lodCount, 3u);
    const auto& row = scene->GetMeshes()[entry->gpuMeshIndex];
    EXPECT_GT(row.vertexOffset, 0u);
    EXPECT_EQ(row.lodVertexOffset[1], 7u);
    EXPECT_EQ(row.lodVertexOffset[2], 12u);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(registry.TryGetDrawableBindings(*entry, bindings));
    ASSERT_TRUE(bindings.jointsVB.IsValid() && bindings.weightsVB.IsValid());
    ASSERT_TRUE(bindings.joints1VB.IsValid() && bindings.weights1VB.IsValid());
    for (uint32 level = 0; level < 3u; ++level) {
        SCOPED_TRACE(level);
        const Mesh& source = family[level];
        const size_t start = row.vertexOffset + row.lodVertexOffset[level];
        const size_t count = source.Vertices.size() * 4u;
        EXPECT_EQ(Read<uint16_t>(bindings.jointsVB, start * 4u * sizeof(uint16_t), count),
                  std::vector<uint16_t>(source.Joints0.begin(), source.Joints0.end()));
        EXPECT_EQ(Read<float>(bindings.weightsVB, start * 4u * sizeof(float), count),
                  std::vector<float>(source.Weights0.begin(), source.Weights0.end()));
        // The levels have four influences: their second set has weight 0.
        const auto weights1 = Read<float>(bindings.weights1VB, start * 4u * sizeof(float), count);
        if (level == 0u)
            EXPECT_EQ(weights1, std::vector<float>(source.Weights1.begin(), source.Weights1.end()));
        else
            EXPECT_EQ(weights1, std::vector<float>(count, 0.0f));
    }
}
