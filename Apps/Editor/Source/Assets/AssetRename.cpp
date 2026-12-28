#include "Assets/AssetRename.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cctype>
#include <functional>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr std::size_t kMaxFileNameBytes = 255;
constexpr std::string_view kForbiddenNameChars = "/\\:*?\"<>|";

bool IsShaderPath(const std::filesystem::path& path)
{
    return GetAssetTypeFromExtension(PathToUtf8(path.extension())) == AssetType::Shader;
}

bool FilenameMatches(const std::string& reference, const std::string& filename)
{
    if (reference.empty())
        return false;
    const std::optional<std::filesystem::path> path = PathFromUtf8IfValid(reference);
    return path && ToLowerAscii(PathToUtf8(path->filename())) == ToLowerAscii(filename);
}

// What a rename keeps after the edited name: a file's extension; nothing for a folder, whose
// whole name is edited.
std::string KeptSuffix(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_directory(path, ec) ? std::string{} : PathToUtf8(path.extension());
}

} // namespace

std::string AssetRenameEditableName(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_directory(path, ec) ? PathToUtf8(path.filename()) : PathToUtf8(path.stem());
}

std::string DescribeAssetNameProblem(const std::string& name, std::string_view extension)
{
    if (name.empty())
        return "Name can't be empty";

    const bool allSpace = TrimWhitespaceView(name).empty();
    if (allSpace)
        return "Name can't be only spaces";

    for (const char c : name)
    {
        if (IsControlCharacter(c))
            return "Name can't contain control characters";
        if (kForbiddenNameChars.find(c) != std::string_view::npos)
            return "Name can't contain any of / \\ : * ? \" < > |";
    }

    if (name.front() == '.')
        return "Name can't start with a dot";
    if (std::isspace(static_cast<unsigned char>(name.front())))
        return "Name can't start with a space";
    if (name.back() == '.' || std::isspace(static_cast<unsigned char>(name.back())))
        return "Name can't end with a space or a dot";

    // The end is checked above, so what is left is the name of a device, such as "CON" or "con.v2".
    if (IsWindowsSpecialPathPart(name))
        return "'" + name + "' is a reserved name on Windows";

    if (name.size() + extension.size() > kMaxFileNameBytes)
        return "Name is too long";
    if (!PathFromUtf8IfValid(name))
        return "Name has characters that can't be read. Type the name again.";
    return {};
}

AssetRenameValidation ValidateAssetRename(const std::string& newName, const std::filesystem::path& currentPath)
{
    const std::string extension = KeptSuffix(currentPath);
    if (std::string problem = DescribeAssetNameProblem(newName, extension); !problem.empty())
        return {false, std::move(problem)};

    const std::filesystem::path target = currentPath.parent_path() / PathFromUtf8(newName + extension);
    if (FileSystem::RenameWouldReplace(currentPath, target))
        return {false, "'" + PathToUtf8(target.filename()) + "' already exists here. Choose another name."};

    if (IsShaderPath(currentPath))
    {
        const std::filesystem::path companion = FindPairedSurfaceShaderMaterial(currentPath);
        if (!companion.empty())
        {
            const std::filesystem::path companionTarget =
                companion.parent_path() / PathFromUtf8(newName + PathToUtf8(companion.extension()));
            if (FileSystem::RenameWouldReplace(companion, companionTarget))
                return {false, "'" + PathToUtf8(companionTarget.filename()) + "' already exists here. Choose another name."};
        }
    }

    return {true, {}};
}

std::filesystem::path FindPairedSurfaceShaderMaterial(const std::filesystem::path& shaderPath)
{
    if (shaderPath.empty() || !IsShaderPath(shaderPath))
        return {};

    std::filesystem::path candidate = shaderPath.parent_path() / shaderPath.stem();
    candidate += ".material";

    std::string text;
    if (!ReadFileTextShared(candidate, text))
        return {};

    const nlohmann::json doc = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (!doc.is_object())
        return {};

    const std::string surfaceShader = doc.value("surfaceShader", std::string());
    return FilenameMatches(surfaceShader, PathToUtf8(shaderPath.filename())) ? candidate : std::filesystem::path{};
}

namespace
{

// Applies `edit` to the material document and writes it back; false when the file is
// unreadable, not a JSON object, `edit` declined to change it, or the write fails. False for a
// link too: its document is the one of its target.
bool RewriteMaterialDocument(const std::filesystem::path& materialPath,
                             const std::function<bool(nlohmann::json&)>& edit)
{
    std::string text;
    if (FileSystem::IsLink(materialPath) || !ReadFileTextShared(materialPath, text))
        return false;

    nlohmann::json doc = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (!doc.is_object() || !edit(doc))
        return false;

    if (std::string reason; !FileSystem::ReplaceFileContents(materialPath, doc.dump(2) + "\n", &reason))
    {
        Logger::Log::Warning("AssetRename: cannot rewrite '{}': {}", PathToUtf8(materialPath), reason);
        return false;
    }
    return true;
}

} // namespace

bool RewriteMaterialShaderReferences(const std::filesystem::path& materialPath,
                                     const std::string& oldShaderFilename,
                                     const std::string& newShaderFilename)
{
    // Every reference a material can hold to one shader file: the path key and
    // the GUID key stamped beside it. The inspector points both pairs at the
    // same file when it carries the surface and the vertex-modifier stage.
    struct ShaderReference
    {
        const char* PathKey;
        const char* GuidKey;
    };
    constexpr std::array<ShaderReference, 2> kShaderReferences{{
        {"surfaceShader", "surfaceShaderGuid"},
        {"vertexModifier", "vertexModifierGuid"},
    }};

    return RewriteMaterialDocument(materialPath, [&](nlohmann::json& doc)
    {
        bool rewritten = false;
        for (const ShaderReference& reference : kShaderReferences)
        {
            const std::string current = doc.value(reference.PathKey, std::string());
            if (!FilenameMatches(current, oldShaderFilename))
                continue;
            std::filesystem::path path = PathFromUtf8(current);
            path.replace_filename(PathFromUtf8(newShaderFilename));
            doc[reference.PathKey] = PathToUtf8(path);
            // The GUID was derived from the shader's old path: kept, it would name
            // whatever file next claims that path. The path carries the reference;
            // the next save refills the GUID from it.
            doc.erase(reference.GuidKey);
            rewritten = true;
        }
        return rewritten;
    });
}

bool RewriteMaterialName(const std::filesystem::path& materialPath,
                         const std::string& oldName,
                         const std::string& newName)
{
    return RewriteMaterialDocument(materialPath, [&](nlohmann::json& doc)
    {
        if (doc.value("materialName", std::string()) != oldName)
            return false;
        doc["materialName"] = newName;
        return true;
    });
}

AssetRenamePlan PlanAssetRename(const std::filesystem::path& currentPath, const std::string& newName)
{
    AssetRenamePlan plan;
    plan.From = currentPath;
    plan.To = currentPath.parent_path() / PathFromUtf8(newName + KeptSuffix(currentPath));

    const std::filesystem::path companion = FindPairedSurfaceShaderMaterial(currentPath);
    if (!companion.empty())
    {
        plan.CompanionFrom = companion;
        plan.CompanionTo = companion.parent_path() / PathFromUtf8(newName + PathToUtf8(companion.extension()));
    }
    return plan;
}

std::filesystem::path ResolveRegistryAssetPath(const AssetManager* assets,
                                               const std::filesystem::path& path)
{
    if (!assets || path.empty())
        return path;
    // The registry resolves a relative path against the project root itself
    // (TryGetAssetMetadata rebases before normalizing), so every path form the
    // rename machinery accepts resolves here too.
    AssetMetadata metadata;
    if (!assets->GetRegistry().TryGetAssetMetadata(path, metadata) || metadata.Path.empty())
        return path;
    return metadata.Path;
}

} // namespace GameEngine::Editor
