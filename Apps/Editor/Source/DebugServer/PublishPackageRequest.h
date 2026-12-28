#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace GameEngine
{
class AssetRegistry;
}

namespace GameEngine::Editor
{

// The parameters of publish_package: the package, and whether the publish writes the manifest.
class PublishPackageRequest
{
  public:
    explicit PublishPackageRequest(const nlohmann::json& params);

    // What a publish of the package changes for its users. With "write": true it also writes the manifest. A request
    // or a package that is not fit for it gets a refusal (RefuseRequest) that says what to do.
    nlohmann::json Answer(AssetRegistry& registry) const;

  private:
    std::string m_Alias;
    bool m_IsWritten = false;
    std::string m_Error; // why the parameters cannot be used
};

} // namespace GameEngine::Editor
