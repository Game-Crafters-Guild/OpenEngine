#include "Assets/Packages/PackagesLockFile.h"

#include "Assets/Packages/PackageGitSource.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/Fnv1a.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"

#include <array>
#include <cstdint>
#include <system_error>

#include <nlohmann/json.hpp>

namespace GameEngine
{

namespace
{

constexpr int kLockFormatVersion = 1;

std::string ReadStringField(const nlohmann::json& node, const char* key)
{
    const auto it = node.find(key);
    return (it != node.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

// Fills `out` from one lock entry. Returns why the entry gives no pin, or an empty string.
std::string ReadLockEntry(const nlohmann::json& node, PackagesLockEntry& out)
{
    if (!node.is_object())
        return "must be an object";
    out.Spec = ReadStringField(node, "spec");
    out.Url = ReadStringField(node, "url");
    out.Ref = ReadStringField(node, "ref");
    out.Commit = ReadStringField(node, "commit");
    out.Version = ReadStringField(node, "version");
    out.Integrity = ReadStringField(node, "integrity");
    if (out.Spec.empty() || out.Commit.empty() || out.Version.empty())
        return "needs at least 'spec', 'commit', and 'version'";
    // The commit is fetched as a git argument when the spec is unchanged.
    if (const std::string_view why = GitRefRefusal(out.Commit); !why.empty())
        return "has commit '" + out.Commit + "', which " + std::string(why);
    return {};
}

} // namespace

bool TryLoadPackagesLock(const std::filesystem::path& lockFile,
                         PackagesLock& out,
                         std::string& outError)
{
    out = PackagesLock{};
    outError.clear();

    String text;
    const OptionalFileRead read = ReadOptionalFileText(lockFile, text);
    if (read == OptionalFileRead::Absent)
        return true; // no lock yet — first git resolve writes one
    if (read == OptionalFileRead::Unreadable)
    {
        outError = "packages-lock.json (" + PathToUtf8(lockFile) + "): cannot open file";
        return false;
    }

    const nlohmann::json doc =
        nlohmann::json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false);
    if (doc.is_discarded() || !doc.is_object())
    {
        outError = "packages-lock.json (" + PathToUtf8(lockFile) + "): not a JSON object";
        return false;
    }
    const auto packagesIt = doc.find("packages");
    if (packagesIt == doc.end() || !packagesIt->is_object())
    {
        outError = "packages-lock.json (" + PathToUtf8(lockFile) +
                   "): missing 'packages' object";
        return false;
    }

    // A bad entry costs only its own pin. An unread entry is never used, so a commit that git
    // reads as an option never reaches git.
    for (const auto& [name, node] : packagesIt->items())
    {
        PackagesLockEntry entry;
        const std::string why = ReadLockEntry(node, entry);
        if (why.empty())
        {
            out.Packages.emplace(name, std::move(entry));
            continue;
        }
        PackagesLockUnreadEntry& unread = out.Unread.emplace_back();
        unread.Name = name;
        unread.Reason = "packages-lock.json (" + PathToUtf8(lockFile) + "): entry '" + name + "' " + why;
        unread.Json = node.dump();
    }
    return true;
}

bool SavePackagesLock(const std::filesystem::path& lockFile, const PackagesLock& lock)
{
    nlohmann::json packages = nlohmann::json::object();
    for (const PackagesLockUnreadEntry& unread : lock.Unread)
        packages[unread.Name] = nlohmann::json::parse(unread.Json);
    // After the unread entries: a pin replaces the unread entry of its dependency.
    for (const auto& [name, entry] : lock.Packages)
    {
        nlohmann::json node = nlohmann::json::object();
        node["spec"] = entry.Spec;
        node["url"] = entry.Url;
        node["ref"] = entry.Ref;
        node["commit"] = entry.Commit;
        node["version"] = entry.Version;
        node["integrity"] = entry.Integrity;
        packages[name] = std::move(node);
    }
    nlohmann::json doc = nlohmann::json::object();
    doc["version"] = kLockFormatVersion;
    doc["packages"] = std::move(packages);

    std::error_code ec;
    std::filesystem::create_directories(lockFile.parent_path(), ec);
    return FileSystem::ReplaceFileContents(lockFile, doc.dump(2) + "\n");
}

bool RemovePackagesLockEntry(const std::filesystem::path& lockFile,
                             const std::string& packageName,
                             std::string& outError)
{
    outError.clear();
    PackagesLock lock;
    if (!TryLoadPackagesLock(lockFile, lock, outError))
        return false;
    const std::size_t dropped =
        lock.Packages.erase(packageName) +
        std::erase_if(lock.Unread, [&](const PackagesLockUnreadEntry& unread) { return unread.Name == packageName; });
    if (dropped == 0)
        return true; // no entry = nothing to drop
    if (!SavePackagesLock(lockFile, lock))
    {
        outError = "packages-lock.json (" + PathToUtf8(lockFile) + "): cannot write file";
        return false;
    }
    return true;
}

bool UpsertPackagesLockEntry(const std::filesystem::path& lockFile,
                             const std::string& packageName,
                             const PackagesLockEntry& entry,
                             std::string& outError)
{
    outError.clear();
    PackagesLock lock;
    if (!TryLoadPackagesLock(lockFile, lock, outError))
        return false;
    lock.Packages[packageName] = entry;
    if (!SavePackagesLock(lockFile, lock))
    {
        outError = "packages-lock.json (" + PathToUtf8(lockFile) + "): cannot write file";
        return false;
    }
    return true;
}

std::string HashPackageManifestIntegrity(std::string_view manifestText)
{
    const std::uint64_t hash = Hashing::Fnv1a64(manifestText);
    std::array<std::uint8_t, sizeof(hash)> bigEndian{};
    for (std::size_t i = 0; i < bigEndian.size(); ++i)
        bigEndian[i] = static_cast<std::uint8_t>(hash >> (8 * (bigEndian.size() - 1 - i)));
    std::string text = "fnv1a64-";
    AppendHexBytes(text, bigEndian);
    return text;
}

} // namespace GameEngine
