#include "StagedAssetRedirects.h"

#include "AssetCore/SubassetDeriveKeys.h"
#include "AssetDatabase/IAssetStore.h"
#include "Assets/AssetRegistry.h"
#include "Engine/Build/AssetCollector.h"

namespace GameEngine
{
void StageAssetRedirects(const AssetRegistry& registry, const AssetManifestEntry& entry, const GUID& stagedGuid,
                         AssetDatabase::IAssetStore& store)
{
    std::vector<GUID> others = registry.FindRedirectsTo(entry.guid);
    if (entry.guid != stagedGuid)
        others.push_back(entry.guid);
    if (others.empty())
        return;
    std::string keys;
    (void)registry.TryGetMetaValue(entry.sourcePath, kSubassetDeriveKeysKvKey, keys);
    const Vector<String> parts = SplitSubassetDeriveKeys(keys);
    for (const GUID& other : others)
    {
        if (registry.ResolveGuid(other) != entry.guid)
            continue; // another file has this GUID now
        store.AddRedirect(other, stagedGuid, nullptr);
        for (const String& part : parts)
            store.AddRedirect(GUID::Derive(other, part), GUID::Derive(stagedGuid, part), nullptr);
    }
}
} // namespace GameEngine
