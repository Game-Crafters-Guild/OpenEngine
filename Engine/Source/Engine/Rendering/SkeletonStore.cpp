#include "ECSModules/Rendering/SkeletonStore.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"

#include <algorithm>
#include <cassert>

// SkeletonData methods now live in
// Engine/Modules/Animation/Source/Skeleton/SkeletonData.cpp; Engine links the
// Animation static lib publicly so the symbols still resolve here.

namespace GameEngine { namespace Engine { namespace Renderer {

namespace
{
constexpr size_t kFloatsPerMatrix = 16u;

uint32 EffectiveJointCount(const SkeletonData& skeleton)
{
    return (skeleton.SkinJointCount > 0u) ? skeleton.SkinJointCount : skeleton.BoneCount;
}

void AssertOutsideSystemTick(const std::atomic<uint32>& activeSystemTicks)
{
    (void)activeSystemTicks;
    assert(activeSystemTicks.load(std::memory_order_acquire) == 0u &&
           "SkeletonStore: a live skeleton must not change while a system tick is in progress");
}

void InitIdentityPalette(SkeletonRuntimeState& state, uint32 jointCount)
{
    std::vector<float>& matrices = state.CompactSkinMatrices.Write();
    matrices.assign(static_cast<size_t>(jointCount) * kFloatsPerMatrix, 0.0f);
    for (uint32 jointIndex = 0u; jointIndex < jointCount; ++jointIndex)
    {
        const size_t base = static_cast<size_t>(jointIndex) * kFloatsPerMatrix;
        matrices[base + 0] = 1.0f;
        matrices[base + 5] = 1.0f;
        matrices[base + 10] = 1.0f;
        matrices[base + 15] = 1.0f;
    }
    state.AtlasPaletteOffsetBones = 0u;
}

// The watched bones are indices of one skeleton's bones; the resolve pass watches the bones again on a new skeleton.
void ClearWatch(SkeletonRuntimeState& state)
{
    state.WatchedBones.clear();
    state.WatchedBoneInMesh.clear();
    state.WatchedFrame = 0;
    state.WatchedSkeletonId = 0;
    state.WatchedSpace = {};
}
} // namespace

// --- SkeletonStore ---

SkeletonStore::SystemTickScope::SystemTickScope(SkeletonStore& store)
    : m_Store(store)
{
    m_Store.m_ActiveSystemTicks.fetch_add(1u, std::memory_order_acq_rel);
}

SkeletonStore::SystemTickScope::~SystemTickScope()
{
    const uint32 previousCount = m_Store.m_ActiveSystemTicks.fetch_sub(1u, std::memory_order_acq_rel);
    (void)previousCount;
    assert(previousCount > 0u && "SkeletonStore::SystemTickScope underflow");
}

SkeletonStore& SkeletonStore::Instance() {
    static SkeletonStore g_instance;
    return g_instance;
}

uint32 SkeletonStore::CreateSkeleton(uint32 boneCount) {
    std::lock_guard lock(m_WriteMutex);
    SkeletonData data{};
    data.BoneCount = boneCount;
    data.Parent.resize(boneCount, -1);
    data.BindPose.resize(static_cast<size_t>(boneCount) * kFloatsPerMatrix, 0.0f);
    data.InverseBind.resize(static_cast<size_t>(boneCount) * kFloatsPerMatrix, 0.0f);
    if (!m_FreeSkeletonIds.empty())
    {
        // No reader names a free id. The stamp moves on, so a cache never takes it for an earlier skeleton.
        const uint32 skeletonId = m_FreeSkeletonIds.back();
        m_FreeSkeletonIds.pop_back();
        SkeletonEntry& entry = *FindSkeletonEntry(skeletonId);
        entry.Data = std::move(data);
        entry.WriteStamp.fetch_add(1u, std::memory_order_release);
        return skeletonId;
    }
    m_Skeletons.EmplaceBack(std::move(data));
    return static_cast<uint32>(m_Skeletons.Size());
}

uint32 SkeletonStore::KeepModelSkeleton(const GUID& model, uint32 parsedSkeletonId)
{
    if (model.IsNull() || parsedSkeletonId == 0u)
        return parsedSkeletonId;

    std::lock_guard lock(m_WriteMutex);
    const auto it = m_ModelSkeletons.find(model);
    const SkeletonEntry* parsedEntry = FindSkeletonEntry(parsedSkeletonId);
    if (it == m_ModelSkeletons.end() || parsedEntry == nullptr)
        return parsedSkeletonId;

    // Nothing writes a kept skeleton that no object owns, so this reads it safely.
    for (ModelSkeleton& kept : it->second)
    {
        const SkeletonEntry* keptEntry = FindSkeletonEntry(kept.SkeletonId);
        if (!kept.Owned && keptEntry != nullptr && keptEntry->Data == parsedEntry->Data)
        {
            kept.Owned = true;
            m_FreeSkeletonIds.push_back(parsedSkeletonId);
            return kept.SkeletonId;
        }
    }
    return parsedSkeletonId;
}

void SkeletonStore::ReleaseModelSkeleton(const GUID& model, uint32 skeletonId)
{
    if (model.IsNull() || skeletonId == 0u)
        return;

    std::lock_guard lock(m_WriteMutex);
    std::vector<ModelSkeleton>& keptSkeletons = m_ModelSkeletons[model];
    const auto kept = std::ranges::find(keptSkeletons, skeletonId, &ModelSkeleton::SkeletonId);
    if (kept != keptSkeletons.end())
        kept->Owned = false;
    else
        keptSkeletons.push_back({skeletonId, false});
}

bool SkeletonStore::ReturnUnseenSkeleton(const GUID& model, uint32 skeletonId)
{
    std::lock_guard lock(m_WriteMutex);
    if (FindSkeletonEntry(skeletonId) == nullptr)
        return false;
    // A staged copy can take a kept skeleton: entities of an object that ended can name it.
    const auto it = m_ModelSkeletons.find(model);
    if (it != m_ModelSkeletons.end()
        && std::ranges::find(it->second, skeletonId, &ModelSkeleton::SkeletonId) != it->second.end())
        return false;
    m_FreeSkeletonIds.push_back(skeletonId);
    return true;
}

// A create that uses an id again writes only an entry that no reader names.
// Lock-free readers: safe on any thread beside a create. GrowOnlyVector::At is null past the last
// append and otherwise names a fully constructed entry. Id 0 names nothing.

SkeletonStore::SkeletonEntry* SkeletonStore::FindSkeletonEntry(uint32 skeletonId) {
    return skeletonId == 0u ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1u));
}

const SkeletonStore::SkeletonEntry* SkeletonStore::FindSkeletonEntry(uint32 skeletonId) const {
    return skeletonId == 0u ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1u));
}

SkeletonData* SkeletonStore::Get(uint32 skeletonId) {
    SkeletonEntry* entry = FindSkeletonEntry(skeletonId);
    return entry ? &entry->Data : nullptr;
}

const SkeletonData* SkeletonStore::Get(uint32 skeletonId) const {
    const SkeletonEntry* entry = FindSkeletonEntry(skeletonId);
    return entry ? &entry->Data : nullptr;
}

uint64 SkeletonStore::GetSkeletonWriteStamp(uint32 skeletonId) const {
    const SkeletonEntry* entry = FindSkeletonEntry(skeletonId);
    return entry ? entry->WriteStamp.load(std::memory_order_acquire) : 0u;
}

uint32 SkeletonStore::GetCount() const {
    return static_cast<uint32>(m_Skeletons.Size());
}

void SkeletonStore::EnsureSizes(uint32 skeletonId, uint32 boneCount) {
    std::lock_guard lock(m_WriteMutex);
    SkeletonEntry* entry = FindSkeletonEntry(skeletonId);
    if (entry == nullptr) return;
    AssertOutsideSystemTick(m_ActiveSystemTicks);
    SkeletonData& skeleton = entry->Data;
    if (skeleton.BoneCount != boneCount) {
        skeleton.BoneCount = boneCount;
        skeleton.Parent.resize(boneCount, -1);
        skeleton.BindPose.resize(static_cast<size_t>(boneCount) * kFloatsPerMatrix, 0.0f);
        skeleton.InverseBind.resize(static_cast<size_t>(boneCount) * kFloatsPerMatrix, 0.0f);
        entry->WriteStamp.fetch_add(1u, std::memory_order_release);
    }
}

void SkeletonStore::FinishSkeletonWriteLocked(uint32 skeletonId, SkeletonEntry& entry)
{
    const uint32 jointCount = EffectiveJointCount(entry.Data);
    const size_t runtimeCount = m_Runtimes.Size();
    for (size_t slotIndex = 0u; slotIndex < runtimeCount; ++slotIndex)
    {
        RuntimeEntry& runtimeEntry = *m_Runtimes.At(slotIndex);
        if (runtimeEntry.SkeletonId.load(std::memory_order_relaxed) != skeletonId)
            continue;

        const bool hasPalette = runtimeEntry.Kind.load(std::memory_order_relaxed) == SkeletonRuntimeKind::Skin;
        if (hasPalette && jointCount > 0u)
        {
            InitIdentityPalette(runtimeEntry.State, jointCount);
        }
        else
        {
            runtimeEntry.State.CompactSkinMatrices.Write().clear();
            runtimeEntry.State.AtlasPaletteOffsetBones = 0u;
        }
        runtimeEntry.State.PrevAtlasPaletteOffsetBones = 0u;
        runtimeEntry.State.PrevAtlasPaletteValid = false;
        runtimeEntry.State.AtlasPaletteWrittenThisFrame = false;
        ClearWatch(runtimeEntry.State);
    }
    entry.WriteStamp.fetch_add(1u, std::memory_order_release);
    m_PaletteBonesEpoch.fetch_add(1u, std::memory_order_release);
}

bool SkeletonStore::ReplaceSkeleton(uint32 destinationSkeletonId, uint32 sourceSkeletonId)
{
    if (destinationSkeletonId == 0u || sourceSkeletonId == 0u || destinationSkeletonId == sourceSkeletonId)
        return false;

    std::lock_guard lock(m_WriteMutex);
    SkeletonEntry* destination = FindSkeletonEntry(destinationSkeletonId);
    const SkeletonEntry* source = FindSkeletonEntry(sourceSkeletonId);
    if (destination == nullptr || source == nullptr)
        return false;

    AssertOutsideSystemTick(m_ActiveSystemTicks);
    destination->Data = source->Data;
    FinishSkeletonWriteLocked(destinationSkeletonId, *destination);
    return true;
}

void SkeletonStore::SkeletonWritten(uint32 skeletonId) {
    if (skeletonId == 0u)
        return;

    std::lock_guard lock(m_WriteMutex);
    SkeletonEntry* entry = FindSkeletonEntry(skeletonId);
    if (entry == nullptr)
        return;

    AssertOutsideSystemTick(m_ActiveSystemTicks);
    FinishSkeletonWriteLocked(skeletonId, *entry);
}

// --- Per-instance runtime ---

uint32 SkeletonStore::CreateRuntime(uint32 skeletonId, SkeletonRuntimeKind kind)
{
    std::lock_guard lock(m_WriteMutex);

    const SkeletonData* skel = Get(skeletonId);
    if (skel == nullptr) return 0;

    const uint64 generation = m_RuntimeCreateEpoch.fetch_add(1, std::memory_order_relaxed) + 1;
    m_PaletteBonesEpoch.fetch_add(1, std::memory_order_release);

    const uint32 jointCount = EffectiveJointCount(*skel);

    // A freed slot or a new one. Either is free (SkeletonId 0) until the release-store below.
    uint32 runtimeId = 0;
    if (m_FreeRuntimeIds.empty())
    {
        m_Runtimes.EmplaceBack();
        runtimeId = static_cast<uint32>(m_Runtimes.Size()); // 1-based
    }
    else
    {
        runtimeId = m_FreeRuntimeIds.back();
        m_FreeRuntimeIds.pop_back();
    }
    auto& entry = *m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (kind == SkeletonRuntimeKind::Pose)
    {
        entry.State.CompactSkinMatrices.Write().clear();
        entry.State.AtlasPaletteOffsetBones = 0u;
    }
    else if (jointCount > 0)
    {
        InitIdentityPalette(entry.State, jointCount);
    }
    entry.State.Source = {};
    // A reused slot starts with no watch: the resolve pass watches the bones of the new runtime.
    ClearWatch(entry.State);
    entry.State.NoClipReported = false;
    entry.Generation.store(generation, std::memory_order_release);
    entry.Kind.store(kind, std::memory_order_relaxed);
    entry.RefCount.store(1, std::memory_order_relaxed);
    // Publish SkeletonId AFTER state is initialized so readers see valid data.
    entry.SkeletonId.store(skeletonId, std::memory_order_release);
    return runtimeId;
}

// Lock-free runtime readers.

SkeletonRuntimeState* SkeletonStore::GetRuntime(uint32 runtimeId)
{
    if (runtimeId == 0) return nullptr;
    auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_acquire) == 0) return nullptr; // none or freed
    return &entry->State;
}

const SkeletonRuntimeState* SkeletonStore::GetRuntime(uint32 runtimeId) const
{
    if (runtimeId == 0) return nullptr;
    const auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_acquire) == 0) return nullptr; // none or freed
    return &entry->State;
}

uint32 SkeletonStore::GetRuntimeSkeletonId(uint32 runtimeId) const
{
    if (runtimeId == 0) return 0;
    const auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    return entry == nullptr ? 0 : entry->SkeletonId.load(std::memory_order_acquire);
}

SkeletonRuntimeKind SkeletonStore::GetRuntimeKind(uint32 runtimeId) const
{
    if (runtimeId == 0) return SkeletonRuntimeKind::Skin;
    const auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_acquire) == 0) return SkeletonRuntimeKind::Skin;
    return entry->Kind.load(std::memory_order_relaxed);
}

std::vector<float>* SkeletonStore::WriteRuntimePalette(uint32 runtimeId)
{
    SkeletonRuntimeState* runtime = GetRuntime(runtimeId);
    if (!runtime || GetRuntimeKind(runtimeId) != SkeletonRuntimeKind::Skin)
        return nullptr;
    return &runtime->CompactSkinMatrices.Write();
}

size_t SkeletonStore::GetRuntimeHighWaterMark() const
{
    return m_Runtimes.Size();
}

size_t SkeletonStore::GetLivePaletteBoneCount()
{
    // Read the epoch before the walk: a change during the walk sums again next call.
    const uint64 epoch = m_PaletteBonesEpoch.load(std::memory_order_acquire);
    if (epoch == m_SummedPaletteBonesEpoch)
        return m_SummedPaletteBones;
    size_t bones = 0;
    const size_t count = m_Runtimes.Size();
    for (size_t i = 0; i < count; ++i)
    {
        const RuntimeEntry& entry = *m_Runtimes.At(i);
        const SkeletonData* skeleton = Get(entry.SkeletonId.load(std::memory_order_acquire));
        if (skeleton && entry.Kind.load(std::memory_order_relaxed) == SkeletonRuntimeKind::Skin)
            bones += EffectiveJointCount(*skeleton);
    }
    m_SummedPaletteBonesEpoch = epoch;
    m_SummedPaletteBones = bones;
    return bones;
}

uint32 SkeletonStore::GetRuntimeRefCount(uint32 runtimeId) const
{
    if (runtimeId == 0) return 0;
    const auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_acquire) == 0) return 0;
    return entry->RefCount.load(std::memory_order_acquire);
}

uint64 SkeletonStore::GetRuntimeGeneration(uint32 runtimeId) const
{
    if (runtimeId == 0) return 0;
    const auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_acquire) == 0) return 0;
    return entry->Generation.load(std::memory_order_acquire);
}

bool SkeletonStore::RetainRuntime(uint32 runtimeId)
{
    std::lock_guard lock(m_WriteMutex);
    if (runtimeId == 0) return false;
    auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_relaxed) == 0) return false; // none or free slot

    entry->RefCount.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool SkeletonStore::ReleaseRuntime(uint32 runtimeId, uint64 expectedGeneration)
{
    std::lock_guard lock(m_WriteMutex);
    if (runtimeId == 0) return false;
    auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
    if (entry == nullptr || entry->SkeletonId.load(std::memory_order_relaxed) == 0)
        return false; // none, retired or free
    if (expectedGeneration != 0 && entry->Generation.load(std::memory_order_relaxed) != expectedGeneration)
        return false;

    // A live slot (SkeletonId != 0) holds at least one reference.
    const uint32 refs = entry->RefCount.load(std::memory_order_relaxed);
    if (refs > 1)
    {
        entry->RefCount.store(refs - 1, std::memory_order_relaxed);
        return true; // a sibling SkeletonRef still names this runtime
    }
    entry->RefCount.store(0, std::memory_order_relaxed);

    // Publish SkeletonId 0 so new readers skip this slot, while leaving State and Generation
    // intact for in-flight readers until ReclaimRetiredRuntimes runs at a frame boundary.
    entry->SkeletonId.store(0, std::memory_order_release);
    m_RetiredRuntimeIds.push_back(runtimeId);
    m_RetiredRuntimeCount.fetch_add(1, std::memory_order_release);
    m_PaletteBonesEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

void SkeletonStore::ReclaimRetiredRuntimes()
{
    if (m_RetiredRuntimeCount.load(std::memory_order_acquire) == 0)
        return;

    std::lock_guard lock(m_WriteMutex);
    if (m_RetiredRuntimeIds.empty())
        return;

    for (const uint32 runtimeId : m_RetiredRuntimeIds)
    {
        auto* entry = m_Runtimes.At(static_cast<size_t>(runtimeId - 1));
        if (entry == nullptr)
            continue;
        std::vector<float>& matrices = entry->State.CompactSkinMatrices.Write();
        matrices.clear();
        matrices.shrink_to_fit();
        entry->State.AtlasPaletteOffsetBones = 0;
        // A recycled slot must not hand its next occupant this one's pose history.
        entry->State.PrevAtlasPaletteOffsetBones = 0;
        entry->State.PrevAtlasPaletteValid = false;
        entry->State.AtlasPaletteWrittenThisFrame = false;
        entry->State.Source = {};
        entry->Generation.store(0, std::memory_order_relaxed);
        m_FreeRuntimeIds.push_back(runtimeId);
    }
    m_RetiredRuntimeIds.clear();
    m_RetiredRuntimeCount.store(0, std::memory_order_release);
}

void SkeletonStore::RollPaletteOffsets()
{
    // Lock-free like the other per-frame readers: touches only the palette scalars of live runtimes.
    // Safe beside CreateRuntime and ReleaseRuntime; ReclaimRetiredRuntimes runs outside readers.
    const size_t count = m_Runtimes.Size();
    for (size_t i = 0; i < count; ++i)
    {
        auto& entry = *m_Runtimes.At(i);
        if (entry.SkeletonId.load(std::memory_order_acquire) == 0)
            continue; // freed slot
        auto& state = entry.State;
        state.PrevAtlasPaletteValid = state.AtlasPaletteWrittenThisFrame;
        state.PrevAtlasPaletteOffsetBones = state.AtlasPaletteOffsetBones;
        state.AtlasPaletteWrittenThisFrame = false;
    }
}

void SkeletonStore::ShowBindPose(uint32 runtimeId)
{
    const SkeletonData* skeleton = Get(GetRuntimeSkeletonId(runtimeId));
    SkeletonRuntimeState* runtime = GetRuntime(runtimeId);
    if (!skeleton || !runtime)
        return;
    if (GetRuntimeKind(runtimeId) == SkeletonRuntimeKind::Skin)
    {
        const uint32 jointCount = EffectiveJointCount(*skeleton);
        if (jointCount > 0)
            InitIdentityPalette(*runtime, jointCount);
        // A runtime that the GPU poses gets no upload of the identity palette, so the identity block is published here.
        runtime->SetAtlasPaletteOffset(SkinPaletteAtlas::kIdentityPaletteOffsetBones);
    }

    // The watched bones are indices of the skeleton that the resolve pass watched them on.
    const SkeletonData* watchedSkeleton = Get(runtime->WatchedSkeletonId);
    if (!watchedSkeleton || runtime->WatchedBones.empty())
        return;
    std::vector<uint32> bones;
    bones.reserve(runtime->WatchedBones.size());
    for (const WatchedBone& watched : runtime->WatchedBones)
        bones.push_back(watched.Bone);
    Animation::PoseSampleWorkspace workspace;
    std::vector<float> restWorld;
    // A Pose runtime draws no skin, so its bones sit at their rest frames.
    if (GetRuntimeKind(runtimeId) == SkeletonRuntimeKind::Pose)
        Animation::RestFramesOf(*watchedSkeleton, bones, workspace, restWorld, runtime->WatchedBoneInMesh);
    else
        Animation::BindFramesOf(*watchedSkeleton, bones, workspace, restWorld, runtime->WatchedBoneInMesh);
    runtime->WatchedFrame = 0;
}

void CopyWatchedBones(const SkeletonData& skeleton,
                      const Animation::PoseSampleWorkspace& workspace,
                      SkeletonRuntimeState& runtime)
{
    if (runtime.WatchedBones.empty())
        return;
    // The same operands and the same order as BuildPoseToSkinMatrices, so the product with InverseBind is the palette row.
    const glm::mat4 meshRootInverse = glm::inverse(skeleton.MeshRootWorld.GetGLM());
    const size_t count = std::min(runtime.WatchedBones.size(), runtime.WatchedBoneInMesh.size());
    for (size_t i = 0; i < count; ++i)
    {
        const uint32 bone = runtime.WatchedBones[i].Bone;
        if (bone < workspace.World.size())
            runtime.WatchedBoneInMesh[i] = Mathematics::Matrix4x4(meshRootInverse * workspace.World[bone]);
    }
    ++runtime.WatchedFrame;
}

}}} // namespace GameEngine::Engine::Renderer
