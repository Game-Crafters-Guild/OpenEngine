#include "DebugServer/PublishPackageRequest.h"

#include "Assets/Packages/PackagePublish.h"
#include "Assets/Packages/PackageResolver.h"
#include "DebugServer/DebugServerReply.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <utility>

namespace GameEngine::Editor
{

PublishPackageRequest::PublishPackageRequest(const nlohmann::json& params)
{
    const auto package = params.find("package");
    const auto write = params.find("write");
    if (package == params.end() || !package->is_string() || package->get_ref<const std::string&>().empty())
        m_Error = "Give \"package\", the name in the package.json of the package.";
    else if (write != params.end() && !write->is_boolean())
        m_Error = "\"write\" is true or false. Without it, nothing is written.";
    if (!m_Error.empty())
        return;
    m_Alias = SanitizePackageAlias(package->get_ref<const std::string&>());
    m_IsWritten = write != params.end() && write->get<bool>();
}

nlohmann::json PublishPackageRequest::Answer(AssetRegistry& registry) const
{
    using json = nlohmann::json;
    if (!m_Error.empty())
        return RefuseRequest(m_Error);
    const PackagePublishResult result =
        m_IsWritten ? PublishPackageAssetManifest(registry, m_Alias) : PreviewPackagePublish(registry, m_Alias);
    if (!result.Success)
        return RefuseRequest(Join(result.Errors, "\n"));

    json renamed = json::array();
    for (const PackagePublishChanges::RenamedAsset& asset : result.Changes.Renamed)
        renamed.push_back({{"from", asset.From}, {"to", asset.To}});
    return {{"written", m_IsWritten},
            {"manifest", PathToUtf8(result.ManifestPath)},
            {"assets", result.EntryCount},
            {"isFirstManifest", result.Changes.IsFirstManifest},
            {"added", result.Changes.Added},
            {"removed", result.Changes.Removed},
            {"renamed", std::move(renamed)},
            {"withOtherSettings", result.Changes.WithOtherSettings},
            {"hasOtherRedirects", result.Changes.HasOtherRedirects},
            {"warnings", result.Warnings}};
}

} // namespace GameEngine::Editor
