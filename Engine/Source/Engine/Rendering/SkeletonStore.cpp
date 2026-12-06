#include "ECSModules/Rendering/SkeletonStore.h"
#include <cassert>

// SkeletonData methods now live in
// Engine/Modules/Animation/Source/Skeleton/SkeletonData.cpp; Engine links the
// Animation static lib publicly so the symbols still resolve here.

namespace GameEngine { namespace Engine { namespace Renderer {

// --- SkeletonStore ---

SkeletonStore& SkeletonStore::Instance() {
    static SkeletonStore g_instance;
    return g_instance;
}

uint32 SkeletonStore::CreateSkeleton(uint32 boneCount) {
    std::lock_guard lock(m_WriteMutex);
    SkeletonData data{};
    data.BoneCount = boneCount;
    data.Parent.resize(boneCount, -1);
    data.BindPose.resize(static_cast<size_t>(boneCount) * 16, 0.0f);
    data.InverseBind.resize(static_cast<size_t>(boneCount) * 16, 0.0f);
    m_Skeletons.EmplaceBack(std::move(data));
    return static_cast<uint32>(m_Skeletons.Size());
}

// Lock-free readers: safe on any thread beside a create. GrowOnlyVector::At is null past the last
// append and otherwise names a fully constructed entry. Id 0 names nothing.

SkeletonData* SkeletonStore::Get(uint32 skeletonId) {
    SkeletonEntry* entry = skeletonId == 0 ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1));
    return entry ? &entry->Data : nullptr;
}

const SkeletonData* SkeletonStore::Get(uint32 skeletonId) const {
    const SkeletonEntry* entry = skeletonId == 0 ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1));
    return entry ? &entry->Data : nullptr;
}

uint64 SkeletonStore::GetSkeletonWriteStamp(uint32 skeletonId) const {
    const SkeletonEntry* entry = skeletonId == 0 ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1));
    return entry ? entry->WriteStamp.load(std::memory_order_acquire) : 0;
}

uint32 SkeletonStore::GetCount() const {
    return static_cast<uint32>(m_Skeletons.Size());
}

void SkeletonStore::EnsureSizes(uint32 skeletonId, uint32 boneCount) {
    std::lock_guard lock(m_WriteMutex);
    SkeletonEntry* entry = skeletonId == 0 ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1));
    if (entry == nullptr) return;
    SkeletonData& sk = entry->Data;
    if (sk.BoneCount != boneCount) {
        sk.BoneCount = boneCount;
        sk.Parent.resize(boneCount, -1);
        sk.BindPose.resize(static_cast<size_t>(boneCount) * 16, 0.0f);
        sk.InverseBind.resize(static_cast<size_t>(boneCount) * 16, 0.0f);
        entry->WriteStamp.fetch_add(1, std::memory_order_release);
    }
}

void SkeletonStore::SkeletonWritten(uint32 skeletonId) {
    if (SkeletonEntry* entry = skeletonId == 0 ? nullptr : m_Skeletons.At(static_cast<size_t>(skeletonId - 1)))
        entry->WriteStamp.fetch_add(1, std::memory_order_release);
    m_PaletteBonesEpoch.fetch_add(1, std::memory_order_release);
}

// --- Per-instance runtime ---

static void InitIdentityPalette(SkeletonRuntimeState& state, uint32 jointCount)
{
    state.CompactSkinMatrices.assign(static_cast<size_t>(jointCount) * 16, 0.0f);
    for (uint32 i = 0; i < jointCount; ++i)
    {
        const size_t base = static_cast<size_t>(i) * 16;
        state.CompactSkinMatrices[base + 0] = 1.0f;
        state.CompactSkinMatrices[base + 5] = 1.0f;
        state.CompactSkinMatrices[base + 10] = 1.0f;
        state.CompactSkinMatrices[base + 15] = 1.0f;
    }
    state.AtlasPaletteOffsetBones = 0;
}

uint32 SkeletonStore::CreateRuntime(uint32 skeletonId)
{
    std::lock_guard lock(m_WriteMutex);

    const SkeletonData* skel = Get(skeletonId);
    if (skel == nullptr) return 0;

    const uint64 generation = m_RuntimeCreateEpoch.fetch_add(1, std::memory_order_relaxed) + 1;
    m_PaletteBonesEpoch.fetch_add(1, std::memory_order_release);

    const uint32 jointCount = (skel->SkinJointCount > 0) ? skel->SkinJointCount : skel->BoneCount;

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
    if (jointCount > 0)
        InitIdentityPalette(entry.State, jointCount);
    entry.State.Source = {};
    entry.Generation.store(generation, std::memory_order_release);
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
        const SkeletonData* skeleton = Get(m_Runtimes.At(i)->SkeletonId.load(std::memory_order_acquire));
        if (skeleton)
            bones += (skeleton->SkinJointCount > 0) ? skeleton->SkinJointCount : skeleton->BoneCount;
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
        entry->State.CompactSkinMatrices.clear();
        entry->State.CompactSkinMatrices.shrink_to_fit();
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

}}} // namespace GameEngine::Engine::Renderer
