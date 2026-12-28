#include "Rendering/Materials/MaterialBuildContext.h"

#include "AssetCore/PathNormalization.h"
#include "Types/PathUtils.h"

#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::Rendering
{
const MaterialBuildContext::AssetSourceRoot* FindDeepestAssetSource(const std::filesystem::path& file,
                                                                    const MaterialBuildContext& context,
                                                                    std::string* pathUnderRoot)
{
    namespace fs = std::filesystem;
    const fs::path target = fs::absolute(file).lexically_normal();
    const MaterialBuildContext::AssetSourceRoot* deepest = nullptr;
    size_t matchedRootLength = 0;
    std::string relative;
    for (const MaterialBuildContext::AssetSourceRoot& source : context.AssetSourceRoots)
    {
        const fs::path root = fs::absolute(source.Root).lexically_normal();
        const size_t rootLength = root.native().size();
        if (rootLength <= matchedRootLength || !AssetPaths::TryMakeCanonicalRelativePath(root, target, relative))
            continue;
        deepest = &source;
        matchedRootLength = rootLength;
        if (pathUnderRoot)
            *pathUnderRoot = relative;
    }
    return deepest;
}

std::filesystem::path MaterialSourceIdentity(const std::filesystem::path& materialPath,
                                             const MaterialBuildContext& context)
{
    std::string relative;
    const MaterialBuildContext::AssetSourceRoot* source = FindDeepestAssetSource(materialPath, context, &relative);
    return source ? std::filesystem::path(source->Alias) / PathFromUtf8(relative) : std::filesystem::path{};
}

std::string MaterialSourceIdentityKey(const std::filesystem::path& materialPath, const MaterialBuildContext& context)
{
    return AssetPaths::NormalizeForRegistryKey(MaterialSourceIdentity(materialPath, context));
}

namespace
{
constexpr std::string_view kEngineShaderLabel = "engine";
}

std::string ShaderSourceIdentity(const std::filesystem::path& file, const MaterialBuildContext& context)
{
    namespace fs = std::filesystem;
    if (!context.AdapterShaderDir.empty())
    {
        const fs::path relative = fs::absolute(file).lexically_normal().lexically_relative(
            fs::absolute(context.AdapterShaderDir).lexically_normal());
        if (!relative.empty() && *relative.begin() != "..")
            return std::string(kEngineShaderLabel) + "/" + PathToUtf8(relative);
    }
    return PathToUtf8(MaterialSourceIdentity(file, context));
}

std::filesystem::path ResolveShaderSourceIdentity(const std::string& identity, const MaterialBuildContext& context)
{
    const size_t slash = identity.find('/');
    if (slash == std::string::npos)
        return {};
    const std::string_view label = std::string_view(identity).substr(0, slash);
    const std::optional<std::filesystem::path> parsed = PathFromUtf8IfValid(std::string_view(identity).substr(slash + 1));
    if (!parsed)
        return {};
    const std::filesystem::path& relative = *parsed;
    if (label == kEngineShaderLabel)
        return context.AdapterShaderDir.empty() ? std::filesystem::path{} : context.AdapterShaderDir / relative;
    for (const MaterialBuildContext::AssetSourceRoot& source : context.AssetSourceRoots)
        if (source.Alias == label)
            return source.Root / relative;
    return {};
}
} // namespace GameEngine::Rendering
