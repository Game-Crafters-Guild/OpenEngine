// GPU compute skinning against the CPU sampler, up to the kernel's bone and level limits, on the
// desktop and compat kernels, and for crowds up to and past the most instance records of a frame.
// The store refuses what the kernel cannot hold without a device, and its per-frame marks and
// instance flushes ask for no memory once warm. A frame writes only the skeletons and clips that are new,
// and every pose stays right while the buffers grow.

#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Common/Utils.h"
#include "Engine/Rendering/AnimationComputePass.h"
#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Assets/AnimationClip.h"
#include "Assets/ModelAsset.h"
#include "GltfTestFiles.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "StagedTestPaths.h"

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
#include "BufferWriteCountingDevice.h"
#include "TestEnvVar.h"
#include "RecordingVulkanDevice.h"
#endif

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <ostream>
#include <string>
#include <tuple>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
namespace RG = GameEngine::Rendering::RenderGraph;

namespace
{
constexpr uint32 kChainJointCount = 3;
constexpr float kMatrixTolerance = 1e-4f;
constexpr uint32 kUploadRingFramesInFlight = 2;
constexpr uint64_t kUploadRingSlotBytes = 64 * 1024;

struct FramePools
{
    RG::RGResourcePool Persistent;
    RG::RGTransientPool Transient;
    RG::RGUploadRing Upload;
    explicit FramePools(IDevice* device)
        : Persistent(device), Transient(device),
          Upload(device, kUploadRingFramesInFlight, kUploadRingSlotBytes) {}
};

// Three-bone chain 0 -> 1 -> 2; bones 1 and 2 sit one unit up +Y from their parent.
// Bind pose equals rest pose, so every inverse bind is identity.
uint32 CreateTestSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(kChainJointCount);
    auto* skeleton = store.Get(skeletonId);
    skeleton->BoneCount = kChainJointCount;
    skeleton->SkinJointCount = kChainJointCount;
    skeleton->Parent = {-1, 0, 1};
    skeleton->JointNodes = {0, 1, 2};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0, 0, 1, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, 1, 1, 1};

    const glm::mat4 identity(1.0f);
    skeleton->RestLocalMatrix.resize(kChainJointCount * 16);
    skeleton->InverseBind.resize(kChainJointCount * 16);
    for (uint32 i = 0; i < kChainJointCount; ++i)
    {
        glm::mat4 local(1.0f);
        if (i > 0)
            local = glm::translate(local, glm::vec3(0.0f, 1.0f, 0.0f));
        std::memcpy(&skeleton->RestLocalMatrix[i * 16], glm::value_ptr(local), sizeof(glm::mat4));
        std::memcpy(&skeleton->InverseBind[i * 16], glm::value_ptr(identity), sizeof(glm::mat4));
    }
    skeleton->MeshRootWorld = Mathematics::Matrix4x4::Identity();
    skeleton->SkeletonRootWorld = Mathematics::Matrix4x4::Identity();
    skeleton->ComputeTopologicalSort();
    return skeletonId;
}

AnimKeyframe TranslationKey(float time, float x)
{
    AnimKeyframe key{};
    key.time = time;
    key.translation[0] = x;
    key.rotation[3] = 1.0f;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    return key;
}

AnimKeyframe RotationKey(float time, const glm::quat& rotation)
{
    AnimKeyframe key{};
    key.time = time;
    key.rotation[0] = rotation.x;
    key.rotation[1] = rotation.y;
    key.rotation[2] = rotation.z;
    key.rotation[3] = rotation.w;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    return key;
}

// `node` translates linearly from X = 0 at t = 0 to X = endX at t = 1.
AnimChannel TranslationChannel(uint32 node, float endX)
{
    AnimChannel channel{};
    channel.boneIndex = node;
    channel.path = AnimPath::Translation;
    channel.interp = AnimInterp::Linear;
    channel.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(1.0f, endX)};
    return channel;
}

// `node` turns from identity at t = 0 to 0.6 rad at t = 1, about an axis that changes with the node.
AnimChannel RotationChannel(uint32 node)
{
    const glm::vec3 axis(static_cast<float>(node % 2), 1.0f, static_cast<float>(node % 5) * 0.2f);
    AnimChannel channel{};
    channel.boneIndex = node;
    channel.path = AnimPath::Rotation;
    channel.interp = AnimInterp::Linear;
    channel.keys = {RotationKey(0.0f, glm::quat(1.0f, 0.0f, 0.0f, 0.0f)),
                    RotationKey(1.0f, glm::angleAxis(0.6f, glm::normalize(axis)))};
    return channel;
}

uint32 RegisterClip(std::vector<AnimChannel> channels)
{
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://GPUTest"));
    clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
    return ClipStore::Instance().RegisterRuntimeClip(clipGuid, std::move(clip));
}

// The clip at ClipStore index `clipIndex`. The store keeps it alive.
AnimationClip& StoredClip(uint32 clipIndex)
{
    return *ClipStore::Instance().Get(clipIndex);
}

// A skeleton and a clip registered in the stores, and the number of skin joints the skeleton writes.
struct Rig
{
    uint32 SkeletonId = 0;
    uint32 ClipIndex = 0;
    uint32 JointCount = 0;
};

// The three-bone chain; bone 0 translates from X = 0 at t = 0 to X = 2 at t = 1.
Rig CreateChainRig()
{
    return {CreateTestSkeleton(), RegisterClip({TranslationChannel(0, 2.0f)}), kChainJointCount};
}

// Every node sits 0.1 up +Y from its parent, turned 0.05 rad about an axis that changes with the
// node, so the hierarchy composes rotations as well as offsets. Inverse binds are distinct
// translations, so a joint that reads another joint's inverse bind shows in its palette entry.
void FillRigSkeleton(SkeletonData* skeleton, const std::vector<int32>& parent, const std::vector<uint32>& jointNodes)
{
    const uint32 nodeCount = static_cast<uint32>(parent.size());
    skeleton->BoneCount = nodeCount;
    skeleton->Parent = parent;
    skeleton->SkinJointCount = static_cast<uint32>(jointNodes.size());
    skeleton->JointNodes = jointNodes;
    skeleton->RestTranslation.assign(nodeCount * 3, 0.0f);
    skeleton->RestRotation.assign(nodeCount * 4, 0.0f);
    skeleton->RestScale.assign(nodeCount * 3, 1.0f);
    skeleton->RestLocalMatrix.resize(nodeCount * 16);
    skeleton->InverseBind.resize(nodeCount * 16);
    for (uint32 node = 0; node < nodeCount; ++node)
    {
        const glm::vec3 translation(0.0f, 0.1f, 0.0f);
        const glm::vec3 axis(1.0f, static_cast<float>(node % 3), static_cast<float>(node % 7) * 0.1f + 0.1f);
        const glm::quat rotation = glm::angleAxis(0.05f, glm::normalize(axis));
        skeleton->RestTranslation[node * 3 + 1] = translation.y;
        skeleton->RestRotation[node * 4 + 0] = rotation.x;
        skeleton->RestRotation[node * 4 + 1] = rotation.y;
        skeleton->RestRotation[node * 4 + 2] = rotation.z;
        skeleton->RestRotation[node * 4 + 3] = rotation.w;
        const glm::mat4 local = glm::translate(glm::mat4(1.0f), translation) * glm::mat4_cast(rotation);
        const glm::vec3 inverseBindOffset(-0.01f * static_cast<float>(node), -0.02f * static_cast<float>(node % 5), 0.03f);
        const glm::mat4 inverseBind = glm::translate(glm::mat4(1.0f), inverseBindOffset);
        std::memcpy(&skeleton->RestLocalMatrix[node * 16], glm::value_ptr(local), sizeof(glm::mat4));
        std::memcpy(&skeleton->InverseBind[node * 16], glm::value_ptr(inverseBind), sizeof(glm::mat4));
    }
    skeleton->ComputeTopologicalSort();
}

uint32 CreateRigSkeleton(const std::vector<int32>& parent, const std::vector<uint32>& jointNodes)
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(static_cast<uint32>(parent.size()));
    FillRigSkeleton(store.Get(skeletonId), parent, jointNodes);
    return skeletonId;
}

// Node 0 is the root of every other node.
std::vector<int32> FlatParents(uint32 nodeCount)
{
    std::vector<int32> parent(nodeCount, 0);
    parent[0] = -1;
    return parent;
}

// Node n hangs off node n - 1: one hierarchy level per node.
std::vector<int32> ChainParents(uint32 nodeCount)
{
    std::vector<int32> parent(nodeCount);
    for (uint32 node = 0; node < nodeCount; ++node)
        parent[node] = static_cast<int32>(node) - 1;
    return parent;
}

// A skin whose joint j is node j.
std::vector<uint32> EveryNodeAJoint(uint32 nodeCount)
{
    std::vector<uint32> jointNodes(nodeCount);
    for (uint32 node = 0; node < nodeCount; ++node)
        jointNodes[node] = node;
    return jointNodes;
}

// `jointCount` joints in a hand-like tree: joints 0-15 form a spine chain and every further joint
// belongs to a five-joint finger whose first joint hangs off a spine joint, so 256 joints stand
// 21 levels deep. Joint 0 translates and every fourth joint turns.
Rig CreateFingerRig(uint32 jointCount)
{
    constexpr uint32 kSpineJoints = 16;
    constexpr uint32 kFingerJoints = 5;
    std::vector<int32> parent(jointCount, -1);
    std::vector<uint32> jointNodes(jointCount);
    std::vector<AnimChannel> channels = {TranslationChannel(0, 1.0f)};
    for (uint32 joint = 1; joint < jointCount; ++joint)
    {
        const bool fingerRoot = joint >= kSpineJoints && (joint - kSpineJoints) % kFingerJoints == 0;
        parent[joint] = fingerRoot ? static_cast<int32>(((joint - kSpineJoints) / kFingerJoints) % kSpineJoints)
                                   : static_cast<int32>(joint - 1);
        if (joint % 4 == 3)
            channels.push_back(RotationChannel(joint));
    }
    for (uint32 joint = 0; joint < jointCount; ++joint)
        jointNodes[joint] = joint;
    return {CreateRigSkeleton(parent, jointNodes), RegisterClip(std::move(channels)), jointCount};
}

// The three-bone chain on a clip that moves no bone, as a clip with only morph weights.
Rig CreateRigOnAClipWithNoTransformChannel() { return {CreateTestSkeleton(), RegisterClip({}), kChainJointCount}; }

// A key whose handles are flat and a third of the segment long, so the cubic paths of CPU and GPU see one curve.
AnimKeyframe CubicKey(AnimKeyframe key)
{
    for (uint32 component = 0; component < 4; ++component)
        key.inWeight[component] = key.outWeight[component] = 1.0f / 3.0f;
    return key;
}

// Six joints in one chain, with keys of other kinds at times among 0, 0.25, 0.5 and 1 s: joint 0 a stepped channel;
// joint 1 a linear channel whose key at 0.25 s steps and that jumps at 0.5 s (two keys); joint 2 a cubic rotation
// whose keys are twice unit length; joint 3 a linear rotation whose first key steps; joint 4 a stepped scale.
Rig CreateMixedKeysRig()
{
    AnimChannel stepped = TranslationChannel(0, 1.0f);
    stepped.interp = AnimInterp::Step;
    stepped.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(0.25f, 0.5f), TranslationKey(0.5f, 1.0f),
                    TranslationKey(1.0f, 1.5f)};

    AnimChannel keyStep = TranslationChannel(1, 1.0f);
    keyStep.keys = {TranslationKey(0.0f, 0.0f), TranslationKey(0.25f, 0.2f), TranslationKey(0.5f, 0.4f),
                    TranslationKey(0.5f, 0.8f), TranslationKey(1.0f, 1.0f)};
    keyStep.keys[1].hasSegmentInterpOverride = true;
    keyStep.keys[1].segmentInterp = AnimInterp::Step;

    AnimChannel cubic = RotationChannel(2);
    cubic.interp = AnimInterp::CubicSpline;
    for (AnimKeyframe& key : cubic.keys)
        key = CubicKey(key);
    cubic.keys.insert(cubic.keys.begin() + 1, CubicKey(RotationKey(0.25f, glm::angleAxis(0.3f, glm::vec3(0, 1, 0)))));
    cubic.keys.insert(cubic.keys.begin() + 2, CubicKey(RotationKey(0.5f, glm::angleAxis(0.4f, glm::vec3(1, 0, 0)))));
    for (AnimKeyframe& key : cubic.keys)
        for (float& component : key.rotation)
            component *= 2.0f;

    AnimChannel turn = RotationChannel(3);
    turn.keys[0].hasSegmentInterpOverride = true;
    turn.keys[0].segmentInterp = AnimInterp::Step;

    AnimChannel scale{};
    scale.boneIndex = 4;
    scale.path = AnimPath::Scale;
    scale.interp = AnimInterp::Step;
    for (const auto& [time, value] : {std::pair{0.0f, 1.0f}, std::pair{0.5f, 1.5f}, std::pair{1.0f, 2.0f}})
    {
        AnimKeyframe key = TranslationKey(time, 0.0f);
        key.scale[0] = key.scale[1] = key.scale[2] = value;
        scale.keys.push_back(key);
    }
    return {CreateRigSkeleton(ChainParents(6), EveryNodeAJoint(6)),
            RegisterClip({stepped, keyStep, cubic, turn, scale}), 6};
}

Rig CreateTwoHundredJointRig() { return CreateFingerRig(200); }

Rig CreateTwoHundredFiftySixJointRig() { return CreateFingerRig(256); }

// 300 nodes, 100 of them joints. Node 0 is the armature: no joint, every joint's ancestor, and it
// translates. Joint k is node 1 + 3k; joint 0 hangs off the armature and the other 99 off joint 0,
// one hierarchy level wider than a workgroup. Node 2 + 3k is a socket under joint k and node 3 + 3k
// a root of its own; neither is in the joint closure, and the clip turns socket 2 and moves root 3.
// The skin lists the joints in reverse node order.
Rig CreateDecoratedRig()
{
    constexpr uint32 kNodeCount = 300;
    constexpr uint32 kJointCount = 100;
    std::vector<int32> parent(kNodeCount, -1);
    std::vector<uint32> jointNodes(kJointCount);
    std::vector<AnimChannel> channels = {TranslationChannel(0, 1.0f), RotationChannel(2), TranslationChannel(3, 2.0f)};
    for (uint32 joint = 0; joint < kJointCount; ++joint)
    {
        const uint32 node = 1 + 3 * joint;
        parent[node] = (joint == 0) ? 0 : 1;
        parent[node + 1] = static_cast<int32>(node);
        jointNodes[kJointCount - 1 - joint] = node;
        if (joint % 4 == 0)
            channels.push_back(RotationChannel(node));
    }
    return {CreateRigSkeleton(parent, jointNodes), RegisterClip(std::move(channels)), kJointCount};
}

// 64 joints in one chain, the kernel's level limit. Joint 0 translates and every third joint turns.
Rig CreateSixtyFourLevelChain()
{
    constexpr uint32 kLevels = 64;
    std::vector<AnimChannel> channels = {TranslationChannel(0, 1.0f)};
    for (uint32 node = 2; node < kLevels; node += 3)
        channels.push_back(RotationChannel(node));
    return {CreateRigSkeleton(ChainParents(kLevels), EveryNodeAJoint(kLevels)), RegisterClip(std::move(channels)),
            kLevels};
}

// 180 nodes in which every parent has a higher node index than its child: node n hangs off node
// n + 4 + n % 7 (clamped to the root, node 179). The skin lists its joints in node order, so children
// come first, and leaves out every fifth node, which the joints below it pull into the closure. The
// root translates and every fourth node turns.
Rig CreateReversedNodeOrderRig()
{
    constexpr uint32 kNodeCount = 180;
    std::vector<int32> parent(kNodeCount, -1);
    std::vector<uint32> jointNodes;
    std::vector<AnimChannel> channels = {TranslationChannel(kNodeCount - 1, 1.0f)};
    for (uint32 node = 0; node + 1 < kNodeCount; ++node)
        parent[node] = static_cast<int32>(std::min(kNodeCount - 1, node + 4 + node % 7));
    for (uint32 node = 0; node < kNodeCount; ++node)
    {
        if (node % 5 != 2)
            jointNodes.push_back(node);
        if (node % 4 == 3)
            channels.push_back(RotationChannel(node));
    }
    const uint32 jointCount = static_cast<uint32>(jointNodes.size());
    return {CreateRigSkeleton(parent, jointNodes), RegisterClip(std::move(channels)), jointCount};
}

std::vector<float> SampleCpuReference(uint32 skeletonId, uint32 clipIndex, float time)
{
    const auto* skeleton = SkeletonStore::Instance().Get(skeletonId);
    const auto clip = ClipStore::Instance().Get(clipIndex);
    std::vector<float> skinMatrices;
    PoseSampleWorkspace workspace;
    SampleAnimationPose(*skeleton, clip.get(), GameEngine::Animation::BindClipChannels(*skeleton, *clip).Bones, time,
                        nullptr, &skinMatrices, workspace);
    return skinMatrices;
}

// Mirrors AnimationSystem's GPU instance for a runtime whose palette starts at atlas offset 0.
GPUAnimInstance MakeInstance(uint32 skeletonGpuIndex, uint32 clipGpuIndex, float time)
{
    GPUAnimInstance instance{};
    instance.skeletonGPUIndex = skeletonGpuIndex;
    instance.clipGPUIndex = clipGpuIndex;
    instance.time = time;
    instance.atlasOutputOffset = 0;
    return instance;
}

BufferHandle CreateReadbackAtlas(IDevice& device, size_t sizeBytes)
{
    BufferDesc desc{};
    desc.size = sizeBytes;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc | BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Readback;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.debugName = "GPUAnimationComputeTest.Atlas";
    return device.CreateBuffer(desc);
}

// The atlas stores each bone as three packed rows; the CPU reference is column-major mat4.
std::vector<float> UnpackAtlas(const std::vector<float>& packedRows, uint32 jointCount)
{
    using namespace BonePaletteLayout;
    std::vector<float> matrices(jointCount * 16);
    for (uint32 joint = 0; joint < jointCount; ++joint)
        UnpackRowsToMat4(packedRows.data() + joint * kFloatsPerBone, matrices.data() + joint * 16);
    return matrices;
}

struct SampleCase
{
    const char* Name;
    Rig (*CreateRig)();
    float Time;
};

// A build of animation_skinning.comp staged under <build>/Shaders.
struct Kernel
{
    const char* Name;
    const char* File;
};

// The kernel every desktop profile loads, and its GE_COMPAT_PROFILE arm: the constant-bound, masked
// level loop the web cook translates to WGSL, built for Vulkan so this suite runs it.
constexpr Kernel kDesktopKernel{"Desktop", "animation_skinning.comp.spv"};
constexpr Kernel kCompatKernel{"Compat", "Tests/animation_skinning_compat.comp.spv"};

using KernelCase = std::tuple<SampleCase, Kernel>;

void PrintTo(const SampleCase& sampleCase, std::ostream* os) { *os << sampleCase.Name; }

void PrintTo(const Kernel& kernel, std::ostream* os) { *os << kernel.Name; }

std::string KernelCaseName(const ::testing::TestParamInfo<KernelCase>& info)
{
    return std::string(std::get<0>(info.param).Name) + "_" + std::get<1>(info.param).Name;
}

constexpr uint32 kUnknownSkeletonId = 0x7FFFFFF0u;

} // namespace

// A Vulkan device with the validation layer on, and a data store for production dispatches.
class GPUAnimationDeviceTest : public ::testing::Test
{
protected:
    // One body of a dispatch: its clip time and the atlas bone its palette starts at.
    struct Body
    {
        float Time = 0.0f;
        uint32 AtlasOffset = 0;
    };

    void SetUp() override
    {
        DeviceDesc desc{};
        desc.applicationName = "GPUAnimationComputeTest";
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDebugLayer = true;
        m_Device = DeviceFactory::CreateDevice(desc);
        if (!m_Device || !m_Device->Initialize(desc))
            m_Device.reset();
    }

    void TearDown() override
    {
        m_DataStore.Shutdown();
        if (m_Device)
            m_Device->Shutdown();
        m_Device.reset();
    }

    // One production dispatch of `bodies` on `rig` into a zeroed atlas of `atlasBones` bones: the
    // initialized data store uploads skeleton, clip and instances, AnimationComputePass declares its pass
    // on a render-graph frame, the frame executes. Returns the atlas's packed rows.
    std::vector<float> DispatchBodies(const Kernel& kernel, const Rig& rig, const std::vector<Body>& bodies,
                                      uint32 atlasBones)
    {
        m_DataStore.BeginFrame(0);
        const uint32 skeletonGpuIndex = m_DataStore.EnsureSkeletonUploaded(rig.SkeletonId);
        const uint32 clipGpuIndex = m_DataStore.EnsureClipUploaded(rig.ClipIndex, StoredClip(rig.ClipIndex));
        for (const Body& body : bodies)
        {
            GPUAnimInstance instance = MakeInstance(skeletonGpuIndex, clipGpuIndex, body.Time);
            instance.atlasOutputOffset = body.AtlasOffset;
            m_DataStore.AddInstance(instance);
        }
        return DispatchSubmitted(kernel, atlasBones);
    }

    // The production dispatch of the bodies that the data store holds, into a zeroed atlas of `atlasBones` bones.
    std::vector<float> DispatchSubmitted(const Kernel& kernel, uint32 atlasBones)
    {
        const std::vector<uint8_t> shader = Utils::ReadFile(
            (TestPaths::StagedRoot() / "Shaders" / kernel.File).string());
        EXPECT_FALSE(shader.empty()) << kernel.File << " is not staged under <build>/Shaders";
        if (shader.empty())
            return {};

        std::vector<float> packedRows(size_t{atlasBones} * BonePaletteLayout::kFloatsPerBone);
        const size_t atlasBytes = packedRows.size() * sizeof(float);
        const BufferHandle atlas = CreateReadbackAtlas(*m_Device, atlasBytes);
        EXPECT_TRUE(atlas.IsValid());
        if (!atlas.IsValid())
            return {};
        if (void* mapped = m_Device->MapBuffer(atlas))
            std::memset(mapped, 0, atlasBytes);
        m_Device->UnmapBuffer(atlas);

        AnimationComputePass pass;
        pass.SetComputeShader(shader);
        pass.SetDataStore(&m_DataStore);
        {
            FramePools pools(m_Device.get());
            RG::RGFrame frame(m_Device.get(), &pools.Persistent, &pools.Transient, &pools.Upload);
            frame.BeginFrame(0);
            const RG::RGBuffer atlasResource = frame.ImportExternalBuffer("SkinPaletteAtlas", atlas, atlasBytes);
            pass.Declare(frame, atlasResource);
            EXPECT_EQ(frame.Graph().PassCount(), 1u) << "AnimationComputePass declared no pass";
            frame.Execute();
            m_Device->WaitForIdle();
        }

        if (const void* mapped = m_Device->MapBuffer(atlas))
            std::memcpy(packedRows.data(), mapped, atlasBytes);
        m_Device->UnmapBuffer(atlas);
        m_Device->DestroyBuffer(atlas);
        return packedRows;
    }

    std::unique_ptr<IDevice> m_Device;
    GPUAnimationDataStore m_DataStore;
};

class GPUAnimationComputeTest : public GPUAnimationDeviceTest, public ::testing::WithParamInterface<KernelCase>
{
protected:
    // One body of `rig` at `time`, its palette at atlas bone 0.
    std::vector<float> DispatchProductionPass(const Kernel& kernel, const Rig& rig, float time)
    {
        EXPECT_TRUE(m_DataStore.Initialize(m_Device.get()));
        const std::vector<float> packedRows = DispatchBodies(kernel, rig, {Body{time, 0}}, rig.JointCount);
        return packedRows.empty() ? packedRows : UnpackAtlas(packedRows, rig.JointCount);
    }
};

TEST_P(GPUAnimationComputeTest, SkinMatricesMatchCpuReference)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";

    const auto& [sampleCase, kernel] = GetParam();
    const Rig rig = sampleCase.CreateRig();
    const float time = sampleCase.Time;

    const std::vector<float> expected = SampleCpuReference(rig.SkeletonId, rig.ClipIndex, time);
    ASSERT_EQ(expected.size(), rig.JointCount * 16u);
    const std::vector<float> actual = DispatchProductionPass(kernel, rig, time);
    ASSERT_EQ(actual.size(), expected.size());

    for (size_t i = 0; i < expected.size(); ++i)
    {
        EXPECT_NEAR(actual[i], expected[i], kMatrixTolerance)
            << "joint " << (i / 16) << ", column " << (i % 16) / 4 << ", row " << (i % 4);
    }
}

// RestPose: at t = 0 the clip leaves bone 0 at the origin, so the output is the rest chain.
// AnimatedTranslation: at t = 0.5 bone 0 has moved +1 in X and its children follow.
// TwoHundredJoints and TwoHundredFiftySixJoints: finger rigs past 128 bones and at the kernel's
// 256-bone limit. DecorationNodesOutsideTheJointClosure: 300 nodes skinned through 101 bones.
// SixtyFourLevelChain: the kernel's level limit. ReversedNodeOrder: every parent after its child in
// node order, children first in the skin, and nodes outside the skin inside the closure.
// NoTransformChannel: the clip packs no data word, and the bones keep their rest pose.
// MixedKeys: stepped, key-stepped, cubic and linear channels before, at, between and past their keys.
INSTANTIATE_TEST_SUITE_P(SampleTimes, GPUAnimationComputeTest,
                         ::testing::Combine(
                             ::testing::Values(SampleCase{"RestPose", CreateChainRig, 0.0f},
                                               SampleCase{"AnimatedTranslation", CreateChainRig, 0.5f},
                                               SampleCase{"TwoHundredJoints", CreateTwoHundredJointRig, 0.5f},
                                               SampleCase{"TwoHundredFiftySixJoints", CreateTwoHundredFiftySixJointRig, 0.5f},
                                               SampleCase{"DecorationNodesOutsideTheJointClosure", CreateDecoratedRig, 0.5f},
                                               SampleCase{"SixtyFourLevelChain", CreateSixtyFourLevelChain, 0.5f},
                                               SampleCase{"ReversedNodeOrder", CreateReversedNodeOrderRig, 0.5f},
                                               SampleCase{"NoTransformChannel", CreateRigOnAClipWithNoTransformChannel, 0.5f},
                                               SampleCase{"MixedKeysBeforeTheFirstKey", CreateMixedKeysRig, -0.5f},
                                               SampleCase{"MixedKeysAtAKey", CreateMixedKeysRig, 0.25f},
                                               SampleCase{"MixedKeysBetweenKeys", CreateMixedKeysRig, 0.375f},
                                               SampleCase{"MixedKeysAtTwoKeysAtOneTime", CreateMixedKeysRig, 0.5f},
                                               SampleCase{"MixedKeysAtTheLastKey", CreateMixedKeysRig, 1.0f},
                                               SampleCase{"MixedKeysPastTheLastKey", CreateMixedKeysRig, 1.5f}),
                             ::testing::Values(kDesktopKernel, kCompatKernel)),
                         KernelCaseName);

// A packed key carries its own segment interpolation in its last word, else its channel's; the key does not grow.
TEST(GPUAnimationDataStoreTest, APackedKeyCarriesItsOwnInterpolation)
{
    AnimChannel channel = TranslationChannel(0, 1.0f);
    channel.keys[0].hasSegmentInterpOverride = true;
    channel.keys[0].segmentInterp = AnimInterp::Step;
    std::vector<uint32> words;
    AppendGPUKey(channel, channel.keys[0], words);
    ASSERT_EQ(words.size(), kGPUKeyWords);
    EXPECT_EQ(words[kGPUKeySegmentInterpWord], static_cast<uint32>(GPUKeyInterp::Step));
    float time = -1.0f;
    std::memcpy(&time, &words[0], sizeof(float));
    EXPECT_EQ(time, 0.0f);

    words.clear();
    AppendGPUKey(channel, channel.keys[1], words);
    EXPECT_EQ(words[kGPUKeySegmentInterpWord], static_cast<uint32>(GPUKeyInterp::Linear));
    channel.interp = AnimInterp::CubicSpline;
    words.clear();
    AppendGPUKey(channel, channel.keys[1], words);
    EXPECT_EQ(words[kGPUKeySegmentInterpWord], static_cast<uint32>(GPUKeyInterp::Cubic));
}

// Without a device the store packs a skeleton and uploads nothing, so its answers need no GPU.
TEST(GPUAnimationDataStoreTest, RefusesSkeletonsTheKernelCannotHold)
{
    GPUAnimationDataStore store;
    const uint32 atBoneLimit = CreateRigSkeleton(FlatParents(256), EveryNodeAJoint(256));
    EXPECT_NE(store.EnsureSkeletonUploaded(atBoneLimit), GPUAnimationDataStore::kNotUploaded);
    EXPECT_EQ(store.EnsureSkeletonUploaded(CreateRigSkeleton(FlatParents(257), EveryNodeAJoint(257))),
              GPUAnimationDataStore::kNotUploaded);
    EXPECT_EQ(store.EnsureSkeletonUploaded(CreateRigSkeleton(ChainParents(65), EveryNodeAJoint(65))),
              GPUAnimationDataStore::kNotUploaded);
    EXPECT_EQ(store.EnsureSkeletonUploaded(kUnknownSkeletonId), GPUAnimationDataStore::kNotUploaded)
        << "a missing skeleton must not answer with another skeleton's slot";

    // A reload that bumps the skeleton write stamp drops the cached upload without InvalidateSkeleton.
    auto& skeletons = SkeletonStore::Instance();
    skeletons.EnsureSizes(atBoneLimit, 300);
    FillRigSkeleton(skeletons.Get(atBoneLimit), FlatParents(300), EveryNodeAJoint(300));
    EXPECT_EQ(store.EnsureSkeletonUploaded(atBoneLimit), GPUAnimationDataStore::kNotUploaded);

    // Explicit InvalidateSkeleton still drops a cached entry even when the write stamp did not change.
    const uint32 small = CreateRigSkeleton(FlatParents(4), EveryNodeAJoint(4));
    const uint32 firstSlot = store.EnsureSkeletonUploaded(small);
    ASSERT_NE(firstSlot, GPUAnimationDataStore::kNotUploaded);
    store.InvalidateSkeleton(small);
    const uint32 secondSlot = store.EnsureSkeletonUploaded(small);
    EXPECT_NE(secondSlot, GPUAnimationDataStore::kNotUploaded);
    EXPECT_NE(secondSlot, firstSlot);
}

// Rewriting a skeleton in place via ModelAsset::AdoptReload must cause EnsureSkeletonUploaded
// to re-upload (or refuse past kMaxBones, then upload again once back under limit) without InvalidateSkeleton.
TEST(GPUAnimationDataStoreTest, ReloadingSkeletonReuploadsWithoutExplicitInvalidation)
{
    constexpr uint32 kInitialJoints = 4u;
    constexpr uint32 kReloadedJoints = 8u;
    constexpr uint32 kOverLimitJoints = 300u;

    const GUID modelGuid = GUID::Generate();
    ModelAsset liveModel(modelGuid, std::filesystem::path("synthetic://gpu_skel_reload.gltf"));
    ASSERT_TRUE(liveModel.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kInitialJoints)));
    const uint32 skeletonId = liveModel.GetSkeletonId();
    ASSERT_NE(skeletonId, 0u);

    GPUAnimationDataStore gpuStore;
    const uint32 initialGpuIndex = gpuStore.EnsureSkeletonUploaded(skeletonId);
    ASSERT_NE(initialGpuIndex, GPUAnimationDataStore::kNotUploaded);
    const size_t headerBytesAfterFirst = gpuStore.GetSkeletonHeaderUsedBytes();
    const size_t dataBytesAfterFirst = gpuStore.GetSkeletonDataUsedBytes();

    EXPECT_EQ(gpuStore.EnsureSkeletonUploaded(skeletonId), initialGpuIndex);
    EXPECT_EQ(gpuStore.GetSkeletonHeaderUsedBytes(), headerBytesAfterFirst);

    ModelAsset stagedEight(modelGuid, std::filesystem::path("synthetic://gpu_skel_reload.gltf"));
    ASSERT_TRUE(stagedEight.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kReloadedJoints)));
    ASSERT_TRUE(liveModel.AdoptReload(stagedEight));

    const uint32 reloadedGpuIndex = gpuStore.EnsureSkeletonUploaded(skeletonId);
    ASSERT_NE(reloadedGpuIndex, GPUAnimationDataStore::kNotUploaded);
    EXPECT_NE(reloadedGpuIndex, initialGpuIndex)
        << "EnsureSkeletonUploaded returned the stale GPU header index after in-place skeleton reload";
    EXPECT_EQ(gpuStore.GetSkeletonHeaderUsedBytes(), headerBytesAfterFirst + sizeof(GPUSkeletonHeader));
    EXPECT_GT(gpuStore.GetSkeletonDataUsedBytes(), dataBytesAfterFirst);

    ModelAsset stagedOverLimit(modelGuid, std::filesystem::path("synthetic://gpu_skel_reload.gltf"));
    ASSERT_TRUE(stagedOverLimit.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kOverLimitJoints)));
    ASSERT_TRUE(liveModel.AdoptReload(stagedOverLimit));
    EXPECT_EQ(gpuStore.EnsureSkeletonUploaded(skeletonId), GPUAnimationDataStore::kNotUploaded)
        << "EnsureSkeletonUploaded must detect the write stamp and refuse a skeleton over kMaxBones";

    ModelAsset stagedRecovered(modelGuid, std::filesystem::path("synthetic://gpu_skel_reload.gltf"));
    ASSERT_TRUE(stagedRecovered.LoadFromData(TestFiles::FlatSkinnedGltfBytes(kInitialJoints)));
    ASSERT_TRUE(liveModel.AdoptReload(stagedRecovered));
    const uint32 recoveredGpuIndex = gpuStore.EnsureSkeletonUploaded(skeletonId);
    EXPECT_NE(recoveredGpuIndex, GPUAnimationDataStore::kNotUploaded);
    EXPECT_NE(recoveredGpuIndex, reloadedGpuIndex);
}

// ReplaceSkeleton advances the write stamp so EnsureSkeletonUploaded packs a fresh GPU header
// with the updated joint count into the SSBO without an explicit InvalidateSkeleton call.
TEST(GPUAnimationDataStoreTest, ReplaceSkeletonUploadsUpdatedGpuHeaderWithoutInvalidation)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreReloadHeaderTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore gpuStore;
    ASSERT_TRUE(gpuStore.Initialize(device.get()));

    const uint32 liveSkeletonId = CreateRigSkeleton(FlatParents(4u), EveryNodeAJoint(4u));
    const uint32 firstGpuIndex = gpuStore.EnsureSkeletonUploaded(liveSkeletonId);
    ASSERT_NE(firstGpuIndex, GPUAnimationDataStore::kNotUploaded);

    const uint32 eightJointSourceId = CreateRigSkeleton(FlatParents(8u), EveryNodeAJoint(8u));
    ASSERT_TRUE(SkeletonStore::Instance().ReplaceSkeleton(liveSkeletonId, eightJointSourceId));

    const uint32 secondGpuIndex = gpuStore.EnsureSkeletonUploaded(liveSkeletonId);
    ASSERT_NE(secondGpuIndex, GPUAnimationDataStore::kNotUploaded);
    EXPECT_NE(secondGpuIndex, firstGpuIndex);

    // The first write of a buffer records no GPU copy, so the list needs no submit.
    const std::unique_ptr<CommandList> commands = device->CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    gpuStore.FlushUploads(*commands);
    commands->End();
    const auto* headers = static_cast<const GPUSkeletonHeader*>(
        device->MapBuffer(gpuStore.GetSkeletonHeaderBuffer()));
    ASSERT_NE(headers, nullptr);
    EXPECT_EQ(headers[firstGpuIndex].skinJointCount, 4u);
    EXPECT_EQ(headers[secondGpuIndex].boneCount, 8u);
    EXPECT_EQ(headers[secondGpuIndex].skinJointCount, 8u);
    device->UnmapBuffer(gpuStore.GetSkeletonHeaderBuffer());

    const uint32 overLimitSourceId = CreateRigSkeleton(FlatParents(300u), EveryNodeAJoint(300u));
    ASSERT_TRUE(SkeletonStore::Instance().ReplaceSkeleton(liveSkeletonId, overLimitSourceId));
    EXPECT_EQ(gpuStore.EnsureSkeletonUploaded(liveSkeletonId), GPUAnimationDataStore::kNotUploaded);

    gpuStore.Shutdown();
    device->Shutdown();
}

namespace
{
// Begins a frame, marks the runtimes 1 to runtimeCount and returns the memory requests of both.
std::uint64_t CountRequestsOfMarkFrame(GPUAnimationDataStore& store, uint32& frame, uint32 runtimeCount)
{
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    store.BeginFrame(frame++);
    for (uint32 runtimeId = 1; runtimeId <= runtimeCount; ++runtimeId)
        store.MarkGPUHandled(runtimeId);
    return scope.Count();
}
} // namespace

// The store marks each GPU-skinned runtime once a frame. Once warm, a frame of marks asks for
// no memory, however many runtimes it marks, and a mark lasts until the next BeginFrame.
TEST(GPUAnimationDataStoreTest, MarkingRuntimesEachFrameAsksNoMemoryOnceWarm)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(device.get()));
    constexpr uint32 kMostRuntimes = 64;
    uint32 frame = 0;
    const std::uint64_t cold = CountRequestsOfMarkFrame(store, frame, kMostRuntimes);
    const std::uint64_t few = CountRequestsOfMarkFrame(store, frame, 8);
    const std::uint64_t many = CountRequestsOfMarkFrame(store, frame, kMostRuntimes);

    EXPECT_TRUE(store.IsGPUHandled(kMostRuntimes));
    EXPECT_FALSE(store.IsGPUHandled(kMostRuntimes + 1));
    store.BeginFrame(frame++);
    EXPECT_FALSE(store.IsGPUHandled(1)) << "a mark must not outlive its frame";
    store.MarkGPUHandled(kMostRuntimes + 8);
    EXPECT_FALSE(store.IsGPUHandled(kMostRuntimes + 1)) << "a mark of a new highest runtime marks none below it";

    store.Shutdown();
    device->Shutdown();
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_GT(cold, 0u) << "the first frame grows the entries";
    EXPECT_EQ(few, 0u);
    EXPECT_EQ(many, few) << "the requests of a frame grow with the number of GPU-skinned runtimes";
}

namespace
{
// A record whose every word differs from the words of every other index and from zero.
GPUAnimInstance DistinctInstance(uint32 index)
{
    GPUAnimInstance instance{};
    instance.skeletonGPUIndex = index + 1;
    instance.clipGPUIndex = index + 2;
    instance.time = static_cast<float>(index) + 0.5f;
    instance.atlasOutputOffset = index + 3;
    return instance;
}

bool SameInstance(const GPUAnimInstance& a, const GPUAnimInstance& b)
{
    return std::memcmp(&a, &b, sizeof(GPUAnimInstance)) == 0;
}
} // namespace

// A frame of more bodies than the first ring holds: the instance buffer holds every record the frame
// submitted, at the offset the pass binds, and the pass dispatches the records the flush wrote.
TEST(GPUAnimationDataStoreTest, FlushWritesEveryRecordOfACrowdLargerThanTheFirstRing)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreCrowdFlushTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(device.get()));
    constexpr uint32 kCrowd = 1025;
    store.BeginFrame(0);
    for (uint32 i = 0; i < kCrowd; ++i)
        store.AddInstance(DistinctInstance(i));
    // The pass binds and dispatches the count the flush returns; the store returns only what the ring holds.
    const uint32 dispatched = store.FlushInstances();
    ASSERT_EQ(dispatched, kCrowd);

    const BufferHandle ring = store.GetInstanceBuffer();
    const auto* mapped = static_cast<const uint8_t*>(device->MapBuffer(ring));
    ASSERT_NE(mapped, nullptr);
    const auto* records = reinterpret_cast<const GPUAnimInstance*>(mapped + store.GetInstanceBufferOffset());
    EXPECT_TRUE(SameInstance(records[0], DistinctInstance(0))) << "record 0 is not the submitted one";
    EXPECT_TRUE(SameInstance(records[kCrowd - 1], DistinctInstance(kCrowd - 1))) << "record 1024 is not the submitted one";
    device->UnmapBuffer(ring);

    store.Shutdown();
    device->Shutdown();
}

namespace
{
// Begins a frame, submits `crowd` records, flushes them and returns the memory requests of the frame.
std::uint64_t CountRequestsOfCrowdFrame(GPUAnimationDataStore& store, uint32& frame, uint32 crowd, uint32& written)
{
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    store.BeginFrame(frame++);
    for (uint32 i = 0; i < crowd; ++i)
        store.AddInstance(DistinctInstance(i));
    written = store.FlushInstances();
    return scope.Count();
}
} // namespace

// The instance ring grows when a frame holds more records than its frame slot held before: once for
// each slot. Then a frame of the same crowd asks for no memory.
TEST(GPUAnimationDataStoreTest, AWarmCrowdFrameAsksNoMemory)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreCrowdMemoryTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(device.get()));
    constexpr uint32 kCrowd = 2000;
    uint32 frame = 0;
    uint32 written = 0;
    const std::uint64_t first = CountRequestsOfCrowdFrame(store, frame, kCrowd, written);
    EXPECT_EQ(written, kCrowd);
    for (uint32 slot = 1; slot < device->GetFramesInFlight(); ++slot)
        CountRequestsOfCrowdFrame(store, frame, kCrowd, written);
    const std::uint64_t warm = CountRequestsOfCrowdFrame(store, frame, kCrowd, written);
    EXPECT_EQ(written, kCrowd);

    store.Shutdown();
    device->Shutdown();
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_GT(first, 0u) << "premise: the first crowd frame grows the ring";
    EXPECT_EQ(warm, 0u) << "a warm frame of the same crowd asked for memory";
}

namespace GameEngine::Engine::Renderer
{
// Test-only seam: makes a choice by hand, with no scene and no culls. Friended by SkinnedPoseChoice.
struct SkinnedPoseChoiceTestAccess
{
    static bool Begin(SkinnedPoseChoice& choice, std::span<const GPUAnimInstance> records)
    {
        return choice.Begin(records);
    }
    static void Keep(SkinnedPoseChoice& choice, uint32 offset) { choice.Keep(offset); }
};
} // namespace GameEngine::Engine::Renderer

namespace
{
// Begins a frame of `crowd` records and keeps the even ones.
void BeginChosenFrame(GPUAnimationDataStore& store, uint32& frame, uint32 crowd)
{
    store.BeginFrame(frame++);
    for (uint32 i = 0; i < crowd; ++i)
        store.AddInstance(DistinctInstance(i));
    SkinnedPoseChoice& choice = store.GetPoseChoice();
    if (SkinnedPoseChoiceTestAccess::Begin(choice, store.GetInstances()))
        for (uint32 i = 0; i < crowd; i += 2)
            SkinnedPoseChoiceTestAccess::Keep(choice, DistinctInstance(i).atlasOutputOffset);
}

// A chosen frame that submits record `crowd` after the choice and flushes. Returns the memory requests of the frame.
std::uint64_t CountRequestsOfChosenFrame(GPUAnimationDataStore& store, uint32& frame, uint32 crowd, uint32& written)
{
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    BeginChosenFrame(store, frame, crowd);
    store.AddInstance(DistinctInstance(crowd));
    written = store.FlushInstances();
    return scope.Count();
}
} // namespace

// The flush writes the kept records of the choice, in submission order, and a record submitted after the choice
// began. The next frame reads which ranges held no pose. A frame of the same crowd asks for no memory once warm.
TEST(GPUAnimationDataStoreTest, AFlushWritesOnlyTheChosenRecordsAndAWarmChoiceAsksNoMemory)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreChoiceTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(device.get()));
    constexpr uint32 kCrowd = 2000;
    uint32 frame = 0;
    uint32 written = 0;
    CountRequestsOfChosenFrame(store, frame, kCrowd, written);
    ASSERT_EQ(written, kCrowd / 2 + 1);
    const BufferHandle ring = store.GetInstanceBuffer();
    const auto* mapped = static_cast<const uint8_t*>(device->MapBuffer(ring));
    ASSERT_NE(mapped, nullptr);
    const auto* records = reinterpret_cast<const GPUAnimInstance*>(mapped + store.GetInstanceBufferOffset());
    EXPECT_TRUE(SameInstance(records[1], DistinctInstance(2))) << "the second written record is not the second kept";
    EXPECT_TRUE(SameInstance(records[kCrowd / 2 - 1], DistinctInstance(kCrowd - 2)));
    EXPECT_TRUE(SameInstance(records[kCrowd / 2], DistinctInstance(kCrowd))) << "the late record was not written";
    device->UnmapBuffer(ring);
    const SkinnedPoseChoice& choice = store.GetPoseChoice();
    EXPECT_TRUE(choice.IsSkippedThisFrame(DistinctInstance(1).atlasOutputOffset));
    EXPECT_FALSE(choice.IsSkippedThisFrame(DistinctInstance(0).atlasOutputOffset));
    EXPECT_FALSE(choice.IsSkippedThisFrame(DistinctInstance(kCrowd).atlasOutputOffset));

    for (uint32 slot = 1; slot < device->GetFramesInFlight(); ++slot)
        CountRequestsOfChosenFrame(store, frame, kCrowd, written);
    const std::uint64_t warm = CountRequestsOfChosenFrame(store, frame, kCrowd, written);
    EXPECT_EQ(written, kCrowd / 2 + 1);
    EXPECT_TRUE(choice.WasSkippedLastFrame(DistinctInstance(1).atlasOutputOffset));
    EXPECT_FALSE(choice.WasSkippedLastFrame(DistinctInstance(0).atlasOutputOffset));

    store.Shutdown();
    device->Shutdown();
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(warm, 0u) << "a warm frame of chosen poses asked for memory";
}

// A reader of every pose that claims after the flush gets one dispatch of the left-out records. The frame then
// has no skipped pose, the next frame reads a previous pose at every range, and the next dispatch writes all.
TEST(GPUAnimationDataStoreTest, AClaimAfterTheFlushWritesTheLeftOutRecordsOnceAndTheNextFrameWhole)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreLateClaimTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(device.get()));
    constexpr uint32 kCrowd = 10;
    uint32 frame = 0;
    uint32 written = 0;
    CountRequestsOfChosenFrame(store, frame, kCrowd, written);
    ASSERT_EQ(written, kCrowd / 2 + 1) << "premise: the flush left the odd records out";

    SkinnedPoseChoice& choice = store.GetPoseChoice();
    EXPECT_TRUE(choice.RequireEveryPose()) << "a claim after the flush declares no late dispatch";
    EXPECT_FALSE(choice.RequireEveryPose()) << "a second claim in the frame declares a second late dispatch";
    EXPECT_FALSE(choice.IsSkippedThisFrame(DistinctInstance(1).atlasOutputOffset));
    EXPECT_EQ(store.FlushSkippedInstances(), kCrowd / 2);
    EXPECT_EQ(store.GetLastFlushWrittenCount(), kCrowd + 1);
    const BufferHandle ring = store.GetInstanceBuffer();
    const auto* mapped = static_cast<const uint8_t*>(device->MapBuffer(ring));
    ASSERT_NE(mapped, nullptr);
    const auto* records = reinterpret_cast<const GPUAnimInstance*>(mapped + store.GetInstanceBufferOffset());
    for (uint32 i = 0; i < kCrowd / 2; ++i)
        EXPECT_TRUE(SameInstance(records[i], DistinctInstance(2 * i + 1))) << "left-out record " << i;
    device->UnmapBuffer(ring);

    CountRequestsOfChosenFrame(store, frame, kCrowd, written);
    EXPECT_FALSE(choice.WasSkippedLastFrame(DistinctInstance(1).atlasOutputOffset));
    EXPECT_EQ(written, kCrowd + 1) << "the frame after a claim skipped a pose";
    store.Shutdown();
    device->Shutdown();
}

// A reader of every pose that claims between the choice and the flush, as the GI tick and a bucketer slice with no cull
// do, gets every record from the frame's own flush, and no late dispatch.
TEST(GPUAnimationDataStoreTest, AClaimBeforeTheFlushMakesTheFlushWriteEveryRecord)
{
    DeviceDesc desc{};
    desc.applicationName = "GPUAnimationDataStoreEarlyClaimTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(device.get()));
    constexpr uint32 kCrowd = 10;
    uint32 frame = 0;
    BeginChosenFrame(store, frame, kCrowd);
    SkinnedPoseChoice& choice = store.GetPoseChoice();
    const uint32 oddOffset = DistinctInstance(1).atlasOutputOffset;
    ASSERT_TRUE(choice.IsSkippedThisFrame(oddOffset)) << "premise: the choice left the odd records out";

    EXPECT_FALSE(choice.RequireEveryPose()) << "a claim before the flush declares a late dispatch";
    EXPECT_FALSE(choice.IsSkippedThisFrame(oddOffset));
    EXPECT_EQ(store.FlushInstances(), kCrowd) << "the flush left out a pose that a reader claimed";
    EXPECT_FALSE(choice.RequireEveryPose()) << "a claim after a whole flush declares a late dispatch";
    BeginChosenFrame(store, frame, kCrowd);
    EXPECT_FALSE(choice.WasSkippedLastFrame(oddOffset));
    store.Shutdown();
    device->Shutdown();
}

// Production dispatches of a crowd of the chain rig: body b writes its palette at atlas bone b * 3, at
// one of seven times. The validation layer is on.
class GPUAnimationCrowdDispatchTest : public GPUAnimationDeviceTest
{
protected:
    static constexpr uint32 kTimeSteps = 7;

    static float TimeOf(uint32 body) { return static_cast<float>(body % kTimeSteps) / kTimeSteps; }

    // Dispatches `submitted` bodies and expects that the palette of each of the first `dispatched`
    // matches the CPU reference, and that the atlas of every other body stays zero.
    void ExpectCrowdMatchesCpuReference(uint32 submitted, uint32 dispatched)
    {
        const Rig rig = CreateChainRig();
        std::vector<std::vector<float>> references;
        for (uint32 step = 0; step < kTimeSteps; ++step)
            references.push_back(SampleCpuReference(rig.SkeletonId, rig.ClipIndex, TimeOf(step)));

        std::vector<Body> bodies(submitted);
        for (uint32 body = 0; body < submitted; ++body)
            bodies[body] = {TimeOf(body), body * rig.JointCount};
        const bool validated = m_Device->GetValidationStats().Enabled;
        if (validated)
            m_Device->ResetValidationStats();
        else
            RecordProperty("validationSkipped", "no validation layer: the dispatch's bindings are not checked");
        const std::vector<float> packedRows = DispatchBodies(kDesktopKernel, rig, bodies, submitted * rig.JointCount);
        if (validated)
            EXPECT_EQ(m_Device->GetValidationStats().ErrorCount, 0u) << "the validation layer reported the dispatch";
        ASSERT_EQ(packedRows.size(), size_t{submitted} * rig.JointCount * BonePaletteLayout::kFloatsPerBone);

        const size_t floatsPerBody = size_t{rig.JointCount} * BonePaletteLayout::kFloatsPerBone;
        uint32 wrongBodies = 0;
        uint32 firstWrongBody = UINT32_MAX;
        for (uint32 body = 0; body < submitted; ++body)
        {
            const std::vector<float> rows(packedRows.begin() + body * floatsPerBody,
                                          packedRows.begin() + (body + 1) * floatsPerBody);
            bool right = true;
            if (body < dispatched)
            {
                const std::vector<float> actual = UnpackAtlas(rows, rig.JointCount);
                const std::vector<float>& expected = references[body % kTimeSteps];
                for (size_t i = 0; i < expected.size() && right; ++i)
                    right = std::fabs(actual[i] - expected[i]) <= kMatrixTolerance;
            }
            else
            {
                right = std::all_of(rows.begin(), rows.end(), [](float value) { return value == 0.0f; });
            }
            if (!right)
            {
                ++wrongBodies;
                firstWrongBody = std::min(firstWrongBody, body);
            }
        }
        EXPECT_EQ(wrongBodies, 0u) << "first wrong body " << firstWrongBody << " of " << submitted;
    }
};

TEST_F(GPUAnimationCrowdDispatchTest, ACrowdOf1025BodiesMatchesTheCpuReference)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(m_DataStore.Initialize(m_Device.get()));
    ExpectCrowdMatchesCpuReference(1025, 1025);
}

TEST_F(GPUAnimationCrowdDispatchTest, ACrowdOf2000BodiesMatchesTheCpuReference)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(m_DataStore.Initialize(m_Device.get()));
    ExpectCrowdMatchesCpuReference(2000, 2000);
}

// A frame past the most records: the flush writes the most, and the pass dispatches those and no more.
TEST_F(GPUAnimationCrowdDispatchTest, ACrowdPastTheMostDispatchesTheMostAndWritesNoOtherPalette)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(m_DataStore.Initialize(m_Device.get()));
    const uint32 most = m_DataStore.GetMaxInstanceCount();
    ASSERT_GE(most, 2000u);
    ExpectCrowdMatchesCpuReference(most + 1, most);
}

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN

namespace GameEngine::Engine::Renderer
{
struct AnimationComputePassTestAccess
{
    static void RecordDispatch(AnimationComputePass& pass, IDevice* device, CommandList* commands, BufferHandle atlas)
    {
        pass.RecordDispatch(device, commands, atlas);
    }
};
} // namespace GameEngine::Engine::Renderer

// The pass records one dispatch of the records the flush wrote, over a bound range of those records, for a frame
// of more records than the most. The commands are recorded and never submitted, so no record reaches the GPU.
TEST(AnimationComputePassTest, AFramePastTheMostRecordsADispatchOfTheMostOverTheirRange)
{
    GameEngine::Tests::RecordingVulkanDevice device;
    DeviceDesc desc{};
    desc.applicationName = "AnimationComputePassRecordTest";
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    if (!device.Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";
    const std::vector<uint8_t> shader =
        Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / kDesktopKernel.File).string());
    ASSERT_FALSE(shader.empty()) << kDesktopKernel.File << " is not staged under <build>/Shaders";

    GPUAnimationDataStore store;
    ASSERT_TRUE(store.Initialize(&device));
    const Rig rig = CreateChainRig();
    store.BeginFrame(0);
    const uint32 skeletonGpuIndex = store.EnsureSkeletonUploaded(rig.SkeletonId);
    const uint32 clipGpuIndex = store.EnsureClipUploaded(rig.ClipIndex, StoredClip(rig.ClipIndex));
    const uint32 most = store.GetMaxInstanceCount();
    for (uint32 body = 0; body <= most; ++body)
        store.AddInstance(MakeInstance(skeletonGpuIndex, clipGpuIndex, 0.0f));
    const size_t atlasBytes = size_t{rig.JointCount} * BonePaletteLayout::kFloatsPerBone * sizeof(float);
    const BufferHandle atlas = CreateReadbackAtlas(device, atlasBytes);
    ASSERT_TRUE(atlas.IsValid());

    AnimationComputePass pass;
    pass.SetComputeShader(shader);
    pass.SetDataStore(&store);
    {
        std::unique_ptr<CommandList> commands = device.CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(commands, nullptr);
        device.Log.Clear();
        commands->Begin();
        AnimationComputePassTestAccess::RecordDispatch(pass, &device, commands.get(), atlas);
        commands->End();
    }

    ASSERT_EQ(device.Log.Dispatches.size(), 1u);
    EXPECT_EQ(device.Log.Dispatches[0].X, most);
    EXPECT_EQ(device.Log.Dispatches[0].Y, 1u);
    EXPECT_EQ(device.Log.Dispatches[0].Z, 1u);
    constexpr uint32 kInstanceBinding = 4;
    const auto& bindings = device.Log.StorageBindings;
    EXPECT_EQ(bindings.size(), 6u) << "skeleton and clip tables, instance records and the palette atlas";
    const auto instanceBinding = std::find_if(bindings.begin(), bindings.end(),
                                              [](const GameEngine::Tests::RecordedStorageBinding& binding)
                                              { return binding.Binding == kInstanceBinding; });
    ASSERT_NE(instanceBinding, bindings.end()) << "the pass bound no instance records";
    EXPECT_EQ(instanceBinding->Buffer, store.GetInstanceBuffer());
    EXPECT_EQ(instanceBinding->Offset, store.GetInstanceBufferOffset());
    EXPECT_EQ(instanceBinding->Range, size_t{most} * 16u);

    device.DestroyBuffer(atlas);
    store.Shutdown();
    device.Shutdown();
}

namespace
{
// The word at buffer word `word` of `buffer`, or UINT32_MAX when no block holds it.
uint32 WordOf(const ImmutableBlockBuffer& buffer, size_t word)
{
    for (const ImmutableBlockBuffer::Block& block : buffer.GetBlocks())
        if (word >= block.FirstWord && word < block.NextWord())
            return block.Words[word - block.FirstWord];
    return UINT32_MAX;
}

// The X translation of key `key` of the first channel of the clip at header `gpuIndex`, read through the header's
// offsets as animation_skinning.comp reads them. NaN when an offset names no word.
float PackedTranslationX(const GPUAnimationDataStore& store, uint32 gpuIndex, uint32 key)
{
    constexpr uint32 kHeaderWords = sizeof(GPUClipHeader) / sizeof(uint32);
    uint32 headerWords[kHeaderWords];
    for (uint32 word = 0; word < kHeaderWords; ++word)
        headerWords[word] = WordOf(store.GetClipHeadersForTest(), size_t{gpuIndex} * kHeaderWords + word);
    GPUClipHeader header{};
    std::memcpy(&header, headerWords, sizeof(header));
    const ImmutableBlockBuffer& data = store.GetClipDataForTest();
    const uint32 keyOffset = WordOf(data, size_t{header.channelDescOffset} + 2u);
    const uint32 keyCount = WordOf(data, size_t{header.channelDescOffset} + 3u);
    if (header.channelCount == 0 || keyCount == UINT32_MAX || key >= keyCount)
        return std::numeric_limits<float>::quiet_NaN();
    const uint32 bits = WordOf(data, size_t{header.keyframeDataOffset} + keyOffset + size_t{key} * kGPUKeyWords + 1u);
    float x = 0.0f;
    std::memcpy(&x, &bits, sizeof(x));
    return x;
}
} // namespace

// A key edit packs the clip in new blocks at a new header. The old header still reads the old keys for the frames that
// name it. With no edit, the next upload is the same header and asks for no memory.
TEST(GPUAnimationDataStoreTest, AKeyEditGivesANewHeaderWithTheNewKeys)
{
    GPUAnimationDataStore store;
    store.BeginFrame(0);
    const uint32 clipIndex = RegisterClip({TranslationChannel(0, 2.0f)});
    const uint32 before = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
    ASSERT_EQ(PackedTranslationX(store, before, 1), 2.0f);

    ASSERT_TRUE(StoredClip(clipIndex).SetKeyframeComponentValue(0, 1.0f, 0, 5.0f));
    const uint32 after = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
    EXPECT_NE(after, before);
    EXPECT_EQ(PackedTranslationX(store, after, 1), 5.0f);
    EXPECT_EQ(PackedTranslationX(store, before, 1), 2.0f);

    const size_t usedBytes = store.GetClipDataUsedBytes();
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    EXPECT_EQ(store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex)), after);
    const std::uint64_t requests = scope.Count();
    EXPECT_EQ(store.GetClipDataUsedBytes(), usedBytes);
    if (Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(requests, 0u);
}

namespace
{
// A clip of 101 keys that moves node 0 to X = 1 in one second. Key 50 lies at 0.5 s. A pack is about 11 KiB.
constexpr uint32 kDraggedKeys = 101;
constexpr float kDraggedKeyTime = 0.5f;

uint32 RegisterDraggedClip()
{
    AnimChannel channel = TranslationChannel(0, 1.0f);
    channel.keys.clear();
    for (uint32 key = 0; key < kDraggedKeys; ++key)
    {
        const float time = static_cast<float>(key) / static_cast<float>(kDraggedKeys - 1);
        channel.keys.push_back(TranslationKey(time, time));
    }
    return RegisterClip({channel});
}
} // namespace

// A drag edits a key each frame. The old packs are cleared at a frame start once they pass the live pack and the floor,
// so the clip data stays under twice the live pack plus the floor. After a clear, a frame with no edit packs nothing.
TEST(GPUAnimationDataStoreTest, ADragOf200EditsStaysUnderTwiceTheLiveSizePlusTheFloor)
{
    GPUAnimationDataStore store;
    uint32 frame = 0;
    const uint32 clipIndex = RegisterDraggedClip();
    store.BeginFrame(frame++);
    uint32 gpuIndex = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
    const size_t liveBytes = store.GetClipDataUsedBytes();
    const size_t bound = 2 * liveBytes + ImmutableBlockBuffer::kClearFloorBytes;
    ASSERT_GT(200 * liveBytes, bound) << "premise: 200 packs pass the bound";

    for (int edit = 1; edit <= 200; ++edit)
    {
        store.BeginFrame(frame++);
        ASSERT_LE(store.GetClipDataUsedBytes(), bound) << "edit " << edit;
        ASSERT_TRUE(StoredClip(clipIndex).SetKeyframeComponentValue(0, kDraggedKeyTime, 0, static_cast<float>(edit)));
        gpuIndex = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
        ASSERT_EQ(PackedTranslationX(store, gpuIndex, kDraggedKeys / 2), static_cast<float>(edit));
    }

    for (int still = 0; still < 3; ++still)
    {
        store.BeginFrame(frame++);
        EXPECT_GE(store.GetClipDataUsedBytes(), liveBytes) << "a frame with no edit cleared the live pack";
        const size_t usedBytes = store.GetClipDataUsedBytes();
        gpuIndex = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
        EXPECT_EQ(store.GetClipDataUsedBytes(), usedBytes);
    }
}

// The clear waits for a frame start: in a frame that passes the bound, every header that the frame gave out still reads
// its own keys, also after InvalidateAllClips. The next frame start clears them, and the clip packs again.
TEST(GPUAnimationDataStoreTest, AClearWaitsForTheNextFrameAndLeavesTheFramesHeadersWhole)
{
    GPUAnimationDataStore store;
    const uint32 clipIndex = RegisterDraggedClip();
    store.BeginFrame(0);
    std::vector<uint32> frameHeaders;
    for (int edit = 1; edit <= 20; ++edit)
    {
        ASSERT_TRUE(StoredClip(clipIndex).SetKeyframeComponentValue(0, kDraggedKeyTime, 0, static_cast<float>(edit)));
        frameHeaders.push_back(store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex)));
    }
    store.InvalidateAllClips();
    frameHeaders.push_back(store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex)));
    ASSERT_GT(store.GetClipDataUsedBytes(), 3 * ImmutableBlockBuffer::kClearFloorBytes / 2) << "premise: past the bound";
    for (size_t header = 0; header < frameHeaders.size(); ++header)
        EXPECT_EQ(PackedTranslationX(store, frameHeaders[header], kDraggedKeys / 2),
                  static_cast<float>(std::min<size_t>(header + 1, 20)));

    store.BeginFrame(1);
    EXPECT_EQ(store.GetClipDataUsedBytes(), 0u);
    const uint32 packedAgain = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
    EXPECT_EQ(PackedTranslationX(store, packedAgain, kDraggedKeys / 2), 20.0f);
}

namespace
{
constexpr const char* kSkeletonHeaders = "GPUAnimSkelHeaders";
constexpr const char* kSkeletonData = "GPUAnimSkelData";
constexpr const char* kClipHeaders = "GPUAnimClipHeaders";
constexpr const char* kClipData = "GPUAnimClipData";

// A clip of one second that moves node 0 from X = 0 to X = endX in `keyCount` even steps.
uint32 RegisterDenseClip(float endX, uint32 keyCount)
{
    AnimChannel channel = TranslationChannel(0, endX);
    channel.keys.clear();
    for (uint32 key = 0; key < keyCount; ++key)
    {
        const float time = static_cast<float>(key) / static_cast<float>(keyCount - 1);
        channel.keys.push_back(TranslationKey(time, endX * time));
    }
    return RegisterClip({channel});
}
} // namespace

// Ten levels, each with clips that no later level plays. When each level's clips leave memory, every frame start keeps
// the clip data under twice one level's words plus the clear floor; ten levels of packs are past that bound.
TEST(GPUAnimationDataStoreTest, TheClipsOfTenLevelsStayUnderTheBoundWhenEachLevelReleasesThem)
{
    GPUAnimationDataStore store;
    constexpr uint32 kClipsPerLevel = 4;
    size_t levelBytes = 0;
    for (uint32 level = 0; level < 10; ++level)
    {
        store.BeginFrame(level);
        ASSERT_LE(store.GetClipDataUsedBytes(), 2 * levelBytes + ImmutableBlockBuffer::kClearFloorBytes)
            << "at the start of level " << level;
        std::vector<GUID> clips;
        for (uint32 clip = 0; clip < kClipsPerLevel; ++clip)
        {
            const uint32 clipIndex = RegisterDenseClip(1.0f, 64);
            ASSERT_NE(store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex)), GPUAnimationDataStore::kNotUploaded);
            clips.push_back(StoredClip(clipIndex).GetGUID());
        }
        if (level == 0)
            levelBytes = store.GetClipDataUsedBytes();
        for (const GUID& clip : clips)
            store.ReleaseClip(clip);
    }
    ASSERT_GT(10 * levelBytes, 2 * levelBytes + ImmutableBlockBuffer::kClearFloorBytes) << "premise: past the bound";
}

// A clip that left memory and plays again packs again after the frame start that gave its words back, and reads its
// own keys.
TEST(GPUAnimationDataStoreTest, AReleasedClipThatPlaysAgainReadsItsOwnKeys)
{
    GPUAnimationDataStore store;
    constexpr uint32 kKeys = 2000;
    const uint32 clipIndex = RegisterDenseClip(3.0f, kKeys);
    store.BeginFrame(0);
    ASSERT_NE(store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex)), GPUAnimationDataStore::kNotUploaded);
    ASSERT_GT(store.GetClipDataUsedBytes(), ImmutableBlockBuffer::kClearFloorBytes) << "premise: past the floor";
    store.ReleaseClip(StoredClip(clipIndex).GetGUID());
    store.BeginFrame(1);
    EXPECT_EQ(store.GetClipDataUsedBytes(), 0u);
    const uint32 packedAgain = store.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
    const float time = static_cast<float>(kKeys / 2) / static_cast<float>(kKeys - 1);
    EXPECT_FLOAT_EQ(PackedTranslationX(store, packedAgain, kKeys / 2), 3.0f * time);
}

// Frames of the production pass on a device that counts what the CPU writes to each buffer. The validation layer is on.
class GPUAnimationUploadTest : public GPUAnimationDeviceTest
{
protected:
    void SetUp() override
    {
        auto device = std::make_unique<GameEngine::Tests::BufferWriteCountingDevice>();
        DeviceDesc desc{};
        desc.applicationName = "GPUAnimationUploadTest";
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDebugLayer = true;
        desc.enableSwapchain = false;
        if (!device->Initialize(desc))
            return;
        m_Counting = device.get();
        m_Device = std::move(device);
        m_Device->ResetValidationStats();
        ASSERT_TRUE(m_DataStore.Initialize(m_Device.get()));
    }

    void TearDown() override
    {
        const ValidationStats validation = m_Device ? m_Device->GetValidationStats() : ValidationStats{};
        for (const auto& message : validation.Vuids)
            EXPECT_FALSE(message.IsError) << message.Vuid << ": " << message.FirstMessage;
        GPUAnimationDeviceTest::TearDown();
    }

    // One frame with one body of each rig. Returns how many palettes differ from the CPU reference.
    uint32 WrongPalettesOfAFrame(const std::vector<Rig>& rigs)
    {
        constexpr float kTime = 0.5f;
        m_Counting->ClearWrites();
        m_DataStore.BeginFrame(m_Frame++);
        uint32 atlasBones = 0;
        for (const Rig& rig : rigs)
        {
            const uint32 skeleton = m_DataStore.EnsureSkeletonUploaded(rig.SkeletonId);
            const uint32 clip = m_DataStore.EnsureClipUploaded(rig.ClipIndex, StoredClip(rig.ClipIndex));
            GPUAnimInstance instance = MakeInstance(skeleton, clip, kTime);
            instance.atlasOutputOffset = atlasBones;
            m_DataStore.AddInstance(instance);
            atlasBones += rig.JointCount;
        }
        const std::vector<float> packedRows = DispatchSubmitted(kDesktopKernel, atlasBones);
        if (packedRows.empty())
            return static_cast<uint32>(rigs.size());
        const std::vector<float> palettes = UnpackAtlas(packedRows, atlasBones);

        uint32 wrong = 0;
        auto actual = palettes.begin();
        for (const Rig& rig : rigs)
        {
            const std::vector<float> expected = SampleCpuReference(rig.SkeletonId, rig.ClipIndex, kTime);
            const auto isNear = [](float a, float b) { return std::fabs(a - b) <= kMatrixTolerance; };
            wrong += std::equal(expected.begin(), expected.end(), actual, isNear) ? 0u : 1u;
            actual += static_cast<std::ptrdiff_t>(expected.size());
        }
        return wrong;
    }

    void ExpectWrites(const char* buffer, uint32 calls, size_t bytes) const
    {
        const auto writes = m_Counting->WritesTo(buffer);
        std::printf("[frame-count] frame %u: %s %u writes, %zu bytes\n", m_Frame, buffer, writes.Calls, writes.Bytes);
        EXPECT_EQ(writes.Calls, calls) << buffer;
        EXPECT_EQ(writes.Bytes, bytes) << buffer;
    }

    // The validation layer also checks the barriers of the copy into a grown buffer. It reads the shader accesses only
    // with ordinary descriptor sets.
    GameEngine::Testing::ScopedEnvVar m_SyncValidation{"GE_VK_SYNC_VALIDATION", "1"};
    GameEngine::Testing::ScopedEnvVar m_NoValidationAssert{"GE_VK_VALIDATION_ASSERT", "0"};
    GameEngine::Testing::ScopedEnvVar m_OrdinarySets{"GE_VK_USE_DESCRIPTOR_BUFFER", "0"};
    GameEngine::Testing::ScopedEnvVar m_ShaderAccesses{"VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1"};
    GameEngine::Tests::BufferWriteCountingDevice* m_Counting = nullptr;
    uint32 m_Frame = 0;
};

// Fifty clips that start in one frame are one write to each buffer. One clip more writes its own bytes, and a frame
// with nothing new writes no byte.
TEST_F(GPUAnimationUploadTest, AFrameWritesEachBufferOnceAndOnlyWhatIsNew)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kClips = 50;
    const uint32 skeleton = CreateTestSkeleton();
    std::vector<Rig> rigs;
    for (uint32 clip = 0; clip < kClips; ++clip)
        rigs.push_back({skeleton, RegisterDenseClip(1.0f + static_cast<float>(clip), 30), kChainJointCount});

    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    ExpectWrites(kSkeletonHeaders, 1, sizeof(GPUSkeletonHeader));
    ExpectWrites(kSkeletonData, 1, m_DataStore.GetSkeletonDataUsedBytes());
    ExpectWrites(kClipHeaders, 1, kClips * sizeof(GPUClipHeader));
    ExpectWrites(kClipData, 1, m_DataStore.GetClipDataUsedBytes());

    const size_t earlierClips = m_DataStore.GetClipDataUsedBytes();
    rigs.push_back({skeleton, RegisterDenseClip(-1.0f, 30), kChainJointCount});
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    ExpectWrites(kSkeletonHeaders, 0, 0);
    ExpectWrites(kSkeletonData, 0, 0);
    ExpectWrites(kClipHeaders, 1, sizeof(GPUClipHeader));
    ExpectWrites(kClipData, 1, m_DataStore.GetClipDataUsedBytes() - earlierClips);

    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    for (const char* buffer : {kSkeletonHeaders, kSkeletonData, kClipHeaders, kClipData})
        ExpectWrites(buffer, 0, 0);
}

// Once warm, a frame of bodies whose skeletons and clips the store holds asks for no memory.
TEST_F(GPUAnimationUploadTest, AFrameWithNothingNewAsksNoMemory)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const Rig rig = CreateChainRig();
    const std::unique_ptr<CommandList> commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    std::uint64_t requests = 0;
    for (uint32 frame = 0; frame <= m_Device->GetFramesInFlight(); ++frame)
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        m_DataStore.BeginFrame(m_Frame++);
        const uint32 skeleton = m_DataStore.EnsureSkeletonUploaded(rig.SkeletonId);
        const uint32 clip = m_DataStore.EnsureClipUploaded(rig.ClipIndex, StoredClip(rig.ClipIndex));
        m_DataStore.AddInstance(MakeInstance(skeleton, clip, 0.5f));
        m_DataStore.FlushInstances();
        m_DataStore.FlushUploads(*commands);
        requests = scope.Count();
        EXPECT_TRUE(frame > 0 || requests > 0) << "premise: the first frame packs and writes the rig";
    }
    commands->End();
    EXPECT_EQ(requests, 0u);
}

// A body of a new rig and a clip that does not fit joins a running scene in each of three frames, so the clip buffer
// grows in each and the skeleton buffer grows too. Every pose stays right, the CPU writes the new clip only, and the
// replaced buffer lives until the frames that read it are complete.
TEST_F(GPUAnimationUploadTest, EveryPoseStaysRightWhileTheBuffersGrow)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    std::vector<Rig> rigs = {CreateChainRig()};
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    const BufferHandle firstSkeletonData = m_DataStore.GetSkeletonDataBuffer();

    for (uint32 keyCount : {3000u, 6000u, 12000u})
    {
        const BufferHandle replaced = m_DataStore.GetClipDataBuffer();
        const size_t earlierClips = m_DataStore.GetClipDataUsedBytes();
        Rig rig = CreateTwoHundredJointRig();
        rig.ClipIndex = RegisterDenseClip(static_cast<float>(keyCount) * 1e-3f, keyCount);
        rigs.push_back(rig);

        EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u) << keyCount << " keys";
        ASSERT_NE(m_DataStore.GetClipDataBuffer(), replaced) << "premise: the clip of " << keyCount << " keys does not fit";
        ExpectWrites(kClipData, 1, m_DataStore.GetClipDataUsedBytes() - earlierClips);
        EXPECT_FALSE(m_Counting->WasDestroyed(replaced)) << "the frame still reads the buffer that it replaced";
    }
    EXPECT_NE(m_DataStore.GetSkeletonDataBuffer(), firstSkeletonData) << "premise: the skeletons do not fit the first buffer";

    for (uint32 frame = 0; frame < 2; ++frame)
        EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
}

// A growth can copy from a buffer that the growth of the frame before fills on the GPU. The validation layer checks the
// second copy against the first while the list records, so the list is never submitted.
TEST_F(GPUAnimationUploadTest, AGrowthWaitsForTheCopyOfTheGrowthBeforeIt)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    EXPECT_EQ(WrongPalettesOfAFrame({CreateChainRig()}), 0u);
    const std::unique_ptr<CommandList> commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    for (uint32 keyCount : {3000u, 6000u})
    {
        const BufferHandle replaced = m_DataStore.GetClipDataBuffer();
        const uint32 clipIndex = RegisterDenseClip(1.0f, keyCount);
        m_DataStore.EnsureClipUploaded(clipIndex, StoredClip(clipIndex));
        m_DataStore.FlushUploads(*commands);
        EXPECT_NE(m_DataStore.GetClipDataBuffer(), replaced) << "premise: the clip of " << keyCount << " keys does not fit";
    }
    commands->End();
}

// A device rebuild frees the buffers. The indices that a body holds stay valid: the next frame writes every skeleton and
// clip once into new buffers, at the same places.
TEST_F(GPUAnimationUploadTest, TheFrameAfterADeviceRebuildWritesEverythingOnce)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::vector<Rig> rigs = {CreateChainRig(), CreateTwoHundredJointRig()};
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    const uint32 clipIndex = m_DataStore.EnsureClipUploaded(rigs[1].ClipIndex, StoredClip(rigs[1].ClipIndex));

    m_DataStore.ReprovisionAfterDeviceRebuild();
    EXPECT_EQ(m_DataStore.EnsureClipUploaded(rigs[1].ClipIndex, StoredClip(rigs[1].ClipIndex)), clipIndex);
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    ExpectWrites(kSkeletonHeaders, 1, m_DataStore.GetSkeletonHeaderUsedBytes());
    ExpectWrites(kSkeletonData, 1, m_DataStore.GetSkeletonDataUsedBytes());
    ExpectWrites(kClipHeaders, 1, m_DataStore.GetClipHeaderUsedBytes());
    ExpectWrites(kClipData, 1, m_DataStore.GetClipDataUsedBytes());
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    ExpectWrites(kClipData, 0, 0);
}

// While the device has no memory for the larger clip buffer, the pass records no dispatch: the kernel would read past
// the buffer. The next frame asks again and draws every pose. The commands of the refused frame are never submitted.
TEST_F(GPUAnimationUploadTest, ARefusedGrowthStopsTheDispatchAndTheNextFrameTriesAgain)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    std::vector<Rig> rigs = {CreateChainRig()};
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);

    rigs.push_back({CreateTestSkeleton(), RegisterDenseClip(3.0f, 3000), kChainJointCount});
    m_Counting->RefuseBuffer(kClipData);
    m_DataStore.BeginFrame(m_Frame++);
    const uint32 skeleton = m_DataStore.EnsureSkeletonUploaded(rigs[1].SkeletonId);
    const uint32 clip = m_DataStore.EnsureClipUploaded(rigs[1].ClipIndex, StoredClip(rigs[1].ClipIndex));
    m_DataStore.AddInstance(MakeInstance(skeleton, clip, 0.5f));
    AnimationComputePass pass;
    pass.SetComputeShader(Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / kDesktopKernel.File).string()));
    pass.SetDataStore(&m_DataStore);
    const BufferHandle atlas = CreateReadbackAtlas(*m_Device, kChainJointCount * BonePaletteLayout::kFloatsPerBone * sizeof(float));
    GameEngine::Tests::FrameRecordLog log;
    GameEngine::Tests::RecordingCommandList commands(m_Device->CreateCommandList(IDevice::QueueType::Graphics), &log);
    commands.Begin();
    AnimationComputePassTestAccess::RecordDispatch(pass, m_Device.get(), &commands, atlas);
    commands.End();
    m_Device->DestroyBuffer(atlas);
    ASSERT_TRUE(log.Dispatches.empty()) << "the pass dispatches over a buffer that misses a clip";

    m_Counting->RefuseBuffer("");
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
}

// A key edit each frame reaches the kernel: each frame's pose equals the CPU path's, also in the frames after the old
// packs are cleared.
TEST_F(GPUAnimationUploadTest, AnEditedClipMatchesTheCpuReferenceAlsoAfterAClear)
{
    if (!m_Device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::vector<Rig> rigs{{CreateTestSkeleton(), RegisterDraggedClip(), kChainJointCount}};
    EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u);
    bool cleared = false;
    for (int edit = 1; edit <= 20; ++edit)
    {
        const size_t usedBytes = m_DataStore.GetClipDataUsedBytes();
        ASSERT_TRUE(StoredClip(rigs[0].ClipIndex).SetKeyframeComponentValue(0, kDraggedKeyTime, 0, 0.1f * static_cast<float>(edit)));
        EXPECT_EQ(WrongPalettesOfAFrame(rigs), 0u) << "edit " << edit;
        cleared = cleared || m_DataStore.GetClipDataUsedBytes() < usedBytes;
    }
    EXPECT_TRUE(cleared) << "premise: a frame start cleared the old packs";
}

#endif
