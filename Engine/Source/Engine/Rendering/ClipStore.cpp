#include "ECSModules/Rendering/ClipStore.h"
#include "AssetCore/AssetEvents.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Logger/Logger.h"
#include <algorithm>

namespace GameEngine { namespace Engine { namespace Renderer {

ClipStore& ClipStore::Instance() {
    static ClipStore g{}; return g;
}

uint32 ClipStore::GetOrLoadClipIndex(const GUID& guid, AssetManager& am) {
    if (guid.IsNull()) return 0;

    if (const uint32 idx = GetIndexIfPresent(guid); idx != 0) return idx;

    // A clip asset of its own (.anim) is a small file with no import, so it is read here. An
    // embedded clip's derived GUID loads nothing on its own: its container registers it into this
    // store as it loads, and playback resolves that container first without waiting
    // (ResolvePlaybackClipIndex). m_Mutex is not held across the load, since a model loading on
    // another thread registers its clips here.
    auto future = am.LoadAssetAsync(guid);
    SharedPtr<Asset> base = future.get();
    SharedPtr<AnimationClip> clip = std::dynamic_pointer_cast<AnimationClip>(base);

    std::lock_guard lock(m_Mutex);
    auto it = m_GuidToIndex.find(guid);
    // An unload that ran during the load emptied the clip: it is not stored, and the slot stays empty.
    if (!clip || !clip->IsLoaded()) {
        if (it != m_GuidToIndex.end()) return it->second;
        if (!clip)
            Logger::Log::Error("ClipStore: GUID {} is not an AnimationClip", guid.ToCompactString());
        return 0;
    }
    if (it != m_GuidToIndex.end() && m_Clips[it->second - 1].Clip) return it->second;
    return FillLocked(guid, std::move(clip), GUID::Null());
}

uint32 ClipStore::FillLocked(const GUID& guid, SharedPtr<AnimationClip> clip, const GUID& container) {
    m_ChangeCount.fetch_add(1u, std::memory_order_relaxed);
    auto it = m_GuidToIndex.find(guid);
    if (it != m_GuidToIndex.end())
    {
        m_Clips[it->second - 1] = Slot{std::move(clip), container};
        return it->second;
    }
    m_Clips.push_back(Slot{std::move(clip), container});
    m_ClipCount.store(m_Clips.size(), std::memory_order_release);
    uint32 idx = static_cast<uint32>(m_Clips.size());
    m_GuidToIndex.emplace(guid, idx);
    return idx;
}

uint32 ClipStore::RegisterRuntimeClip(const GUID& guid, SharedPtr<AnimationClip> clip, const GUID& container) {
    if (guid.IsNull() || !clip) return 0;

    // Same derived GUID on model reload (bake/mirror kv): the pointer is swapped so
    // AnimatorRef indices keep working against new keys.
    std::lock_guard lock(m_Mutex);
    return FillLocked(guid, std::move(clip), container);
}

uint32 ClipStore::TryInsertRuntimeClip(const GUID& guid, SharedPtr<AnimationClip>& clip, const GUID& container)
{
    if (guid.IsNull() || !clip)
        return 0;

    std::lock_guard lock(m_Mutex);
    auto it = m_GuidToIndex.find(guid);
    if (it != m_GuidToIndex.end() && m_Clips[it->second - 1].Clip)
        return 0;
    return FillLocked(guid, std::move(clip), container);
}

SharedPtr<AnimationClip> ClipStore::Get(uint32 clipIndex) {
    if (clipIndex == 0) return nullptr;
    std::lock_guard lock(m_Mutex);
    size_t i = static_cast<size_t>(clipIndex - 1);
    if (i >= m_Clips.size()) return nullptr;
    return m_Clips[i].Clip;
}

uint32 ClipStore::GetIndexIfPresent(const GUID& guid) const {
    std::lock_guard lock(m_Mutex);
    auto it = m_GuidToIndex.find(guid);
    if (it == m_GuidToIndex.end() || !m_Clips[it->second - 1].Clip) return 0;
    return it->second;
}

void ClipStore::AttachAssetEvents(AssetManager& assets) {
    DetachAssetEvents();
    {
        std::lock_guard lock(m_Mutex);
        m_Assets = &assets;
    }
    m_Dispatcher = &assets.GetEventDispatcher();
    m_UnloadedCallback = m_Dispatcher->AddCallback([this](const AssetEvent& event) { OnAssetUnloaded(event); });
}

void ClipStore::DetachAssetEvents() {
    if (m_Dispatcher)
        m_Dispatcher->RemoveCallback(m_UnloadedCallback);
    m_Dispatcher = nullptr;
    m_UnloadedCallback = 0;
    // A dispatch that copied the callback before the removal can still run: it finds no asset manager.
    std::lock_guard lock(m_Mutex);
    m_Assets = nullptr;
}

void ClipStore::OnAssetUnloaded(const AssetEvent& event) {
    if (event.EventType != AssetEventType::AssetUnloaded)
        return;
    const auto names = [&event](const GUID& guid) {
        return guid == event.AssetGuid ||
               std::find(event.RedirectSources.begin(), event.RedirectSources.end(), guid) != event.RedirectSources.end();
    };

    // A fill needs m_Mutex, so no clip arrives between the questions below and the reset. Lock order:
    // m_Mutex, then the asset manager's loaded-asset lock (IsAssetLoaded); no caller holds that lock here.
    std::lock_guard lock(m_Mutex);
    if (event.Type == AssetType::Animation)
    {
        // The drop emptied its clip before the event. A whole clip came from a load after the drop: it stays.
        for (const auto& [guid, idx] : m_GuidToIndex)
        {
            SharedPtr<AnimationClip>& clip = m_Clips[idx - 1].Clip;
            if (!clip || clip->IsLoaded() || !names(guid))
                continue;
            clip.reset();
            m_ChangeCount.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    else if (event.Type == AssetType::Model)
    {
        // The embedded clips stay whole after the drop: a model in memory again keeps the clips in its slots.
        if (m_Assets && m_Assets->IsAssetLoaded(event.AssetGuid))
            return;
        for (Slot& slot : m_Clips)
        {
            if (!slot.Clip || slot.Container.IsNull() || !names(slot.Container))
                continue;
            slot.Clip.reset();
            m_ChangeCount.fetch_add(1u, std::memory_order_relaxed);
        }
    }
}

ClipStore::MemoryUsage ClipStore::GetMemoryUsage() const {
    MemoryUsage usage;
    std::lock_guard lock(m_Mutex);
    for (const Slot& slot : m_Clips)
    {
        if (!slot.Clip)
            continue;
        ++usage.ClipCount;
        usage.Bytes += slot.Clip->GetMemoryUsage();
    }
    return usage;
}

void ClipStore::ClearForTest() {
    std::lock_guard lock(m_Mutex);
    m_Clips.clear();
    m_ClipCount.store(0, std::memory_order_release);
    m_GuidToIndex.clear();
    m_ChangeCount.fetch_add(1u, std::memory_order_relaxed);
}

}}} // namespace GameEngine::Engine::Renderer
