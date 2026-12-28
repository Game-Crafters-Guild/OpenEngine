#include "Ocean/OceanAssetCache.h"

#include "AssetCore/DataAsset.h"
#include "Assets/AssetManager.h"
#include "Assets/BinaryAsset.h"
#include "Assets/TextureAsset.h"
#include "Components/Rendering/Ocean.h"
#include "Core/Engine.h"
#include "Logger/Logger.h"
#include "Ocean/OceanCpuTexture.h"
#include "Ocean/OceanDepthCacheAsset.h"
#include "Ocean/OceanFFTCollisionAsset.h"
#include "Ocean/OceanPreset/OceanPresetAsset.h"
#include "Ocean/OceanSettingsAsset.h"
#include "Ocean/OceanTypes.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace GameEngine::Ocean
{

// A data asset: the parsed data it publishes. The data stays valid after an unload, so the asset is held only
// while an update asks for it.
template <typename TData>
struct OceanAssetKind
{
    static constexpr AssetType kType = DataAssetFormat<TData>::kType;
    static constexpr const char* kNoun = DataAssetFormat<TData>::kNoun;
    static constexpr AssetResidency kResidency = AssetResidency::Transient;
    static std::shared_ptr<const TData> Take(const SharedPtr<Asset>& asset)
    {
        const SharedPtr<const DataAsset<TData>> typed = std::dynamic_pointer_cast<const DataAsset<TData>>(asset);
        return typed ? typed->GetData() : nullptr;
    }
};

// A flow-map or wave-mask texture: a CPU copy of its red and green channels. The renderer draws the same asset, so it
// stays pinned.
template <>
struct OceanAssetKind<OceanCpuTextureRG>
{
    static constexpr AssetType kType = AssetType::Texture;
    static constexpr const char* kNoun = "Ocean texture";
    static constexpr AssetResidency kResidency = AssetResidency::Pinned;
    static std::shared_ptr<const OceanCpuTextureRG> Take(const SharedPtr<Asset>& asset)
    {
        const SharedPtr<const TextureAsset> texture = std::dynamic_pointer_cast<const TextureAsset>(asset);
        if (!texture)
            return nullptr;
        auto copy = std::make_shared<const OceanCpuTextureRG>(MakeOceanCpuTextureRG(*texture));
        if (!copy->IsValid())
            Logger::Log::Warning("Ocean texture '{}' gives buoyancy and water queries no flow and no wave mask: the CPU "
                                 "cannot read its pixels. Set its Compression to Uncompressed",
                                 PathToNativeUtf8(texture->GetPath()));
        return copy;
    }
};

namespace
{
float32 JsonFloat(const nlohmann::json& doc, const char* key, float32 fallback)
{
    auto it = doc.find(key);
    return (it != doc.end() && it->is_number()) ? it->get<float32>() : fallback;
}

void JsonFloatArray(const nlohmann::json& doc, const char* key,
                    float32 (&dst)[kOceanSpectrumOctaves])
{
    auto it = doc.find(key);
    if (it == doc.end() || !it->is_array())
        return;
    const size_t count = std::min(it->size(), static_cast<size_t>(kOceanSpectrumOctaves));
    for (size_t i = 0; i < count; ++i)
        if ((*it)[i].is_number())
            dst[i] = (*it)[i].get<float32>();
}

void JsonBoolArray(const nlohmann::json& doc, const char* key,
                   bool (&dst)[kOceanSpectrumOctaves])
{
    auto it = doc.find(key);
    if (it == doc.end() || !it->is_array())
        return;
    const size_t count = std::min(it->size(), static_cast<size_t>(kOceanSpectrumOctaves));
    for (size_t i = 0; i < count; ++i)
        if ((*it)[i].is_boolean())
            dst[i] = (*it)[i].get<bool>();
}

bool TryParseOceanWaveSpectrumJson(const std::string& body,
                                   Components::OceanWaveSpectrum& out)
{
    if (body.empty())
        return false;

    nlohmann::json doc;
    try
    {
        doc = nlohmann::json::parse(body);
    }
    catch (...)
    {
        return false;
    }
    if (!doc.is_object())
        return false;

    out.Turbulence = JsonFloat(doc, "Turbulence", out.Turbulence);
    out.Multiplier = JsonFloat(doc, "Multiplier", out.Multiplier);
    out.Chop = JsonFloat(doc, "Chop", out.Chop);
    out.GravityScale = JsonFloat(doc, "GravityScale", out.GravityScale);
    out.LoopPeriod = JsonFloat(doc, "LoopPeriod", out.LoopPeriod);
    out.DirectionalSpread = JsonFloat(doc, "DirectionalSpread", out.DirectionalSpread);
    out.AmplitudeScale = JsonFloat(doc, "AmplitudeScale", out.AmplitudeScale);
    out.MaxWavelength = JsonFloat(doc, "MaxWavelength", out.MaxWavelength);
    out.Weight = JsonFloat(doc, "Weight", out.Weight);
    out.MaxHorizontalDisplacement =
        JsonFloat(doc, "MaxHorizontalDisplacement", out.MaxHorizontalDisplacement);
    out.MaxVerticalDisplacement =
        JsonFloat(doc, "MaxVerticalDisplacement", out.MaxVerticalDisplacement);
    out.RespectShallowWaterAttenuation =
        JsonFloat(doc, "RespectShallowWaterAttenuation", out.RespectShallowWaterAttenuation);
    JsonFloatArray(doc, "SpectrumPower", out.SpectrumPower);
    JsonFloatArray(doc, "ChopScales", out.ChopScales);
    JsonFloatArray(doc, "GravityScales", out.GravityScales);
    JsonBoolArray(doc, "OctaveDisabled", out.OctaveDisabled);
    return true;
}

} // namespace

// A wave spectrum: its settings, parsed from the file once per load. A key that is missing or of another type keeps
// the component's default.
template <>
struct OceanAssetKind<Components::OceanWaveSpectrum>
{
    static constexpr AssetType kType = AssetType::OceanWaveSpectrum;
    static constexpr const char* kNoun = "Ocean wave spectrum";
    static constexpr AssetResidency kResidency = AssetResidency::Pinned;
    static std::shared_ptr<const Components::OceanWaveSpectrum> Take(const SharedPtr<Asset>& asset)
    {
        const SharedPtr<const BinaryAsset> binary = std::dynamic_pointer_cast<const BinaryAsset>(asset);
        if (!binary || !binary->HasData())
            return nullptr;
        const std::string body(reinterpret_cast<const char*>(binary->GetData()), static_cast<size_t>(binary->GetDataSize()));
        auto spectrum = std::make_shared<Components::OceanWaveSpectrum>();
        if (!TryParseOceanWaveSpectrumJson(body, *spectrum))
            return nullptr;
        return spectrum;
    }
};

namespace
{
// Starts a load of `guid` with the residency of its kind; null when the asset manager gave no load. The load is
// complete at once when the asset is resident.
template <typename TData>
std::unique_ptr<AssetLoadHandle> StartLoad(const GUID& guid)
{
    AssetManager* manager = EngineCore::GetInstance().TryGetAssetManager();
    if (!manager)
        return nullptr;
    AssetLoadRequest request;
    request.AssetGuid = manager->GetRegistry().ResolveGuid(guid);
    request.Residency = OceanAssetKind<TData>::kResidency;
    auto handle = std::make_unique<AssetLoadHandle>(manager->LoadAsset(request));
    return handle->Future ? std::move(handle) : nullptr;
}
} // namespace

template <typename TData>
OceanAssetCache<TData>::OceanAssetCache() = default;

template <typename TData>
OceanAssetCache<TData>::~OceanAssetCache() = default;

template <typename TData>
void OceanAssetCache<TData>::Subscribe(AssetEventDispatcher& dispatcher)
{
    // ContentEvents: a reload of a resident asset gives AssetReloaded, but an asset whose load failed is
    // not resident, so only AssetModified or AssetCreated tell of its new file. Those run on the thread
    // that reports the change, so the handler only queues the id.
    m_ChangeNotice = AssetReloadInvalidator(
        dispatcher, OceanAssetKind<TData>::kType,
        [changes = m_Changes](const GUID& guid)
        {
            std::lock_guard lock(changes->Mutex);
            changes->Ids.push_back(guid);
            changes->Count.store(static_cast<uint32>(changes->Ids.size()), std::memory_order_release);
        },
        AssetReloadInvalidator::EventSet::ContentEvents);
}

template <typename TData>
void OceanAssetCache<TData>::TakeChanges(float32 deltaSeconds)
{
    if constexpr (OceanAssetKind<TData>::kResidency == AssetResidency::Transient)
        ReleaseUnasked(deltaSeconds);
    std::vector<GUID> ids;
    // An id queued after this read is taken in the next update.
    if (m_Changes->Count.load(std::memory_order_acquire) != 0)
    {
        ++m_ChangeLocks;
        std::lock_guard lock(m_Changes->Mutex);
        ids.swap(m_Changes->Ids);
        m_Changes->Count.store(0, std::memory_order_relaxed);
    }
    // Only mark the entry: Find asks for the asset again, so an id that no ocean uses is not requested.
    for (const GUID& guid : ids)
    {
        if (Entry* entry = m_Entries.Find(guid))
            entry->Changed = true;
    }
    if (m_LoadsInFlight == 0)
        return;
    // Take each load that ended, also of an id that no ocean asks for, so that no entry keeps a load.
    for (auto& [guid, entry] : m_Entries)
        TakeFinishedLoad(guid, entry);
}

template <typename TData>
std::shared_ptr<const TData> OceanAssetCache<TData>::Find(const GUID& guid)
{
    if (guid.IsNull())
        return nullptr;
    Entry* found = m_Entries.Find(guid);
    Entry& entry = found ? *found : m_Entries.GetOrInsert(guid);
    entry.Asked = true;
    if (!found)
        Request(guid, entry);
    TakeFinishedLoad(guid, entry);
    // A load in flight can have read the file before the change, so the mark stays until that load is taken.
    if (entry.Changed && !entry.Pending)
    {
        entry.Changed = false;
        // A resident asset holds its reloaded data. Any other asset is requested again: its load failed,
        // or it left memory.
        AssetManager* manager = EngineCore::GetInstance().TryGetAssetManager();
        if (manager && manager->IsAssetLoaded(guid))
            TakeResident(guid, entry);
        else
            Request(guid, entry);
    }
    return entry.Data;
}

template <typename TData>
std::shared_ptr<const TData> OceanAssetCache<TData>::Keep(const GUID& guid)
{
    Entry* entry = m_Entries.Find(guid);
    if (!entry)
        return nullptr;
    entry->Asked = true;
    return entry->Data;
}

template <typename TData>
uint32 OceanAssetCache<TData>::TakeRequestCount()
{
    return std::exchange(m_Requests, 0u);
}

template <typename TData>
uint32 OceanAssetCache<TData>::TakeChangeLockCount()
{
    return std::exchange(m_ChangeLocks, 0u);
}

template <typename TData>
bool OceanAssetCache<TData>::HoldsReleasableEntries() const
{
    return OceanAssetKind<TData>::kResidency == AssetResidency::Transient && !m_Entries.Empty();
}

template <typename TData>
void OceanAssetCache<TData>::ReleaseUnasked(float32 deltaSeconds)
{
    // A step that is not a positive number (0, negative, NaN) does not move the clock.
    if (deltaSeconds > 0.0f)
        m_HoldClock += std::chrono::duration<float64>(deltaSeconds);
    // An entry that the last update asked for stays, also after one long update. An entry with a load in flight stays
    // until the load is taken, so the cache holds no reference at the release.
    m_Unasked.clear();
    m_Entries.EraseIf(
        [this](const GUID& guid, Entry& entry)
        {
            if (entry.Asked)
            {
                entry.Asked = false;
                entry.LastAsked = m_HoldClock;
                return false;
            }
            const bool release = !entry.Pending && m_HoldClock - entry.LastAsked > kAssetReleaseHoldMilliseconds;
            if (release)
                m_Unasked.push_back(guid);
            return release;
        });
    if (m_Unasked.empty())
        return;
    // The asset manager keeps an asset that another user pinned.
    if (AssetManager* manager = EngineCore::GetInstance().TryGetAssetManager())
    {
        for (const GUID& guid : m_Unasked)
            manager->ReleaseTransientAsset(guid);
    }
}

template <typename TData>
void OceanAssetCache<TData>::Request(const GUID& guid, Entry& entry)
{
    ++m_Requests;
    entry.Pending = StartLoad<TData>(guid);
    if (entry.Pending)
        ++m_LoadsInFlight;
    else
        Take(guid, entry, nullptr);
}

template <typename TData>
void OceanAssetCache<TData>::TakeResident(const GUID& guid, Entry& entry)
{
    std::unique_ptr<AssetLoadHandle> load = StartLoad<TData>(guid);
    if (!load || load->IsComplete())
    {
        Take(guid, entry, load ? load->GetResult() : nullptr);
        return;
    }
    // The asset left memory after the check, so this is a new load.
    ++m_Requests;
    ++m_LoadsInFlight;
    entry.Pending = std::move(load);
}

template <typename TData>
void OceanAssetCache<TData>::TakeFinishedLoad(const GUID& guid, Entry& entry)
{
    if (!entry.Pending || !entry.Pending->IsComplete())
        return;
    const SharedPtr<Asset> asset = entry.Pending->GetResult();
    entry.Pending.reset();
    --m_LoadsInFlight;
    Take(guid, entry, asset);
}

template <typename TData>
void OceanAssetCache<TData>::Take(const GUID& guid, Entry& entry, const SharedPtr<Asset>& asset)
{
    std::shared_ptr<const TData> data;
    if (asset && asset->IsLoaded())
    {
        if (asset->GetType() != OceanAssetKind<TData>::kType)
        {
            if (!entry.Failed)
                Logger::Log::Warning("{} {} names an asset of another type; choose a file of this type in the field",
                                     OceanAssetKind<TData>::kNoun, guid.ToString());
            entry.Failed = true;
            return;
        }
        data = OceanAssetKind<TData>::Take(asset);
    }
    if (!data)
    {
        if (!entry.Failed)
            Logger::Log::Warning("{} {} did not load", OceanAssetKind<TData>::kNoun, guid.ToString());
        entry.Failed = true;
        return;
    }
    entry.Failed = false;
    entry.Data = std::move(data);
}

template class OceanAssetCache<OceanPresetAsset>;
template class OceanAssetCache<OceanSettingsAsset>;
template class OceanAssetCache<OceanDepthCacheAsset>;
template class OceanAssetCache<OceanFFTCollisionAsset>;
template class OceanAssetCache<OceanCpuTextureRG>;
template class OceanAssetCache<Components::OceanWaveSpectrum>;

} // namespace GameEngine::Ocean
