#include "Assets/ReferencesFoundByPath.h"

#include <format>

namespace GameEngine
{

bool ReferencesFoundByPath::IsEmpty() const
{
    std::scoped_lock lock(m_Mutex);
    return m_References.Empty();
}

bool ReferencesFoundByPath::Contains(const GUID& user, const GUID& guid) const
{
    std::scoped_lock lock(m_Mutex);
    return m_References.Contains({user, guid});
}

void ReferencesFoundByPath::Add(ReferenceFoundByPath reference)
{
    std::scoped_lock lock(m_Mutex);
    const std::pair<GUID, GUID> key{reference.User, reference.Guid};
    if (const ReferenceFoundByPath* const known = m_References.Find(key))
    {
        if (reference.Places == 0 && known->Found == reference.Found)
            return;
        reference.Places += known->Places;
    }
    m_References.InsertOrAssign(key, std::move(reference));
    m_HasChanged.store(true, std::memory_order_relaxed);
}

void ReferencesFoundByPath::Forget(const GUID& user)
{
    std::scoped_lock lock(m_Mutex);
    const std::size_t dropped = m_References.EraseIf([&user](const auto& key, const ReferenceFoundByPath&)
                                                     { return key.first == user; });
    if (dropped > 0)
        m_HasChanged.store(true, std::memory_order_relaxed);
}

std::vector<ReferenceFoundByPath> ReferencesFoundByPath::GetAll() const
{
    std::scoped_lock lock(m_Mutex);
    std::vector<ReferenceFoundByPath> all;
    all.reserve(m_References.Size());
    for (const auto& [key, reference] : m_References)
        all.push_back(reference);
    return all;
}

bool ReferencesFoundByPath::TakeChange()
{
    return m_HasChanged.load(std::memory_order_relaxed) && m_HasChanged.exchange(false, std::memory_order_relaxed);
}

std::string_view AdviceForReferenceFoundByPath(AssetType user)
{
    switch (user)
    {
    case AssetType::Prefab:
        return "If another one was meant, assign it. Then save the prefab, also when this one is right. The prefab "
               "keeps the asset then, and this message does not come again.";
    case AssetType::Material:
        return "Open the material and assign the right texture, also when it is this one. The material keeps the "
               "texture then, and this message does not come again.";
    case AssetType::Animation:
        return "If this model is right, open the animation in the Animation window and save it. The animation keeps "
               "the model then, and this message does not come again. If another model was meant, make the animation "
               "again from its file.";
    default:
        return "If another one was meant, assign it. Then save the scene, also when this one is right. The scene keeps "
               "the asset then, and this message does not come again.";
    }
}

std::string DescribeReferenceFoundByPath(std::string_view user, std::string_view shownFile, uint32 places,
                                         std::string_view advice)
{
    const std::string inPlaces = places > 1 ? std::format(" in {} places", places) : std::string();
    return std::format("{} uses '{}'{} only because this file is at the saved path. The project does not know the "
                       "asset that was saved there, so it can be another one. {}",
                       user, shownFile, inPlaces, advice);
}

} // namespace GameEngine
