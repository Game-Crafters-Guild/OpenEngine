#include "NativeScripting/ModuleMark.h"

#include "NativeScripting/BuildCacheRecord.h" // ToHexDigest
#include "NativeScripting/ToolchainFingerprint.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <system_error>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
constexpr char kMagic[] = GE_MODULE_MARK_MAGIC;
static_assert(sizeof(kMagic) == sizeof(GE_ModuleMark::Magic));

// The first whole mark in `bytes`. memchr and memcmp are fast in every configuration.
std::optional<GE_ModuleMark> FindMark(const char* bytes, std::size_t size)
{
    const char* const end = bytes + size;
    for (const char* at = bytes; static_cast<std::size_t>(end - at) >= sizeof(GE_ModuleMark); ++at)
    {
        at = static_cast<const char*>(std::memchr(at, kMagic[0], static_cast<std::size_t>(end - at)));
        if (!at || static_cast<std::size_t>(end - at) < sizeof(GE_ModuleMark))
            break;
        if (std::memcmp(at, kMagic, sizeof(kMagic)) != 0)
            continue;
        GE_ModuleMark mark;
        std::memcpy(&mark, at, sizeof(mark));
        return mark;
    }
    return std::nullopt;
}

const char* BuildKindOf(std::uint32_t debugInstrumentation)
{
    return debugInstrumentation != 0u ? "debug" : "release";
}
} // namespace

ModuleMarkRead ReadModuleMark(const std::filesystem::path& module)
{
    // A module can have hundreds of megabytes of debug data, so the read ends at the mark. The end of each block stays
    // for the next search, because a mark can lie across two blocks.
    constexpr std::size_t kBlockBytes = 1024u * 1024u;
    constexpr std::size_t kKeptBytes = sizeof(GE_ModuleMark) - 1u;
    std::ifstream in(module, std::ios::binary);
    const auto buffer = std::make_unique_for_overwrite<char[]>(kKeptBytes + kBlockBytes);
    std::size_t kept = 0;
    std::uintmax_t bytesRead = 0;
    while (in)
    {
        in.read(buffer.get() + kept, static_cast<std::streamsize>(kBlockBytes));
        const std::size_t size = kept + static_cast<std::size_t>(in.gcount());
        bytesRead += static_cast<std::uintmax_t>(in.gcount());
        if (const std::optional<GE_ModuleMark> mark = FindMark(buffer.get(), size))
            return {.IsReadable = true, .Mark = mark};
        kept = std::min(size, kKeptBytes);
        std::memmove(buffer.get(), buffer.get() + size - kept, kept);
    }
    // The stream also reports the end of the file when the system refuses a read, so the size decides.
    std::error_code sizeError;
    return {.IsReadable = in.is_open() && bytesRead == std::filesystem::file_size(module, sizeError)};
}

std::string DescribeModuleMarkMismatch(const GE_ModuleMark& host, const ModuleMarkRead& read)
{
    if (!read.IsReadable)
        return "another program has its file open, or you have no access to the file. Close that program, or give "
               "yourself access";
    const std::optional<GE_ModuleMark>& mark = read.Mark;
    if (!mark)
        return "it does not say for which engine version it was built";
    if (mark->EngineInterface != host.EngineInterface)
        return "it was built for another engine version (module " + ToHexDigest(mark->EngineInterface) + ", engine " +
               ToHexDigest(host.EngineInterface) + ")";
    if (mark->EditorInterface != 0u && mark->EditorInterface != host.EditorInterface)
        return "it was built for another editor version (module " + ToHexDigest(mark->EditorInterface) + ", editor " +
               ToHexDigest(host.EditorInterface) + ")";
    if (mark->DebugInstrumentation != host.DebugInstrumentation)
        return std::string("it was built with a ") + BuildKindOf(mark->DebugInstrumentation) +
               " build of the engine, and this engine is a " + BuildKindOf(host.DebugInstrumentation) +
               " build (GE_DEBUG_INSTRUMENTATION)";
    if (std::string toolchain = DescribeToolchainFingerprintMismatch(host.Toolchain, mark->Toolchain); !toolchain.empty())
        return "it was built with another compiler or runtime: " + toolchain;
    return {};
}

std::string JoinPackageDefinitions(const std::vector<std::string>& definitions)
{
    return Join(definitions, ",");
}

std::uint64_t HashPackageDefinitions(const std::vector<std::string>& definitions)
{
    return Hashing::Fnv1a64(JoinPackageDefinitions(definitions));
}

} // namespace NativeScripting
} // namespace GameEngine
