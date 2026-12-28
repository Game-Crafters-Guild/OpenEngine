// The shader cache packs into the content archive: a stage that several programs share is
// stored once, and every file reads back as the bytes of its loose copy. A run reads the
// cache through the mounted archive: a shipped run from the archive only.
#include <gtest/gtest.h>

#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "LogCapture.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/ShaderCache/MetalLibraryArchive.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "../Source/ShaderCache/ShaderCacheArchivePrivate.h"
#include "Rendering/ShaderCache/ShaderPackageContainer.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "Types/PathUtils.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::FileSystem::ContentArchive;
using GameEngine::FileSystem::ContentArchiveWriter;

namespace
{

using ByteBuffer = std::vector<uint8_t>;

// The archive header's part count: a u32 after the 8-byte magic, the version and the file count.
constexpr size_t kArchivePartCountAt = 16;

std::filesystem::path MakeTempDir()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("ge_shader_cache_archive_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

ByteBuffer Filled(size_t count, uint8_t seed)
{
    ByteBuffer bytes(count);
    for (size_t i = 0; i < count; ++i)
        bytes[i] = static_cast<uint8_t>(seed + i * 7);
    return bytes;
}

ByteBuffer Package(const ByteBuffer& meta, const ByteBuffer& vertex, const ByteBuffer& pixel)
{
    const ByteBuffer cacheInfo = Filled(24, static_cast<uint8_t>(meta[0] + 1));
    const std::vector<ShaderPackageChunkSource> chunks = {
        {std::string(kShaderPackageMetaChunk), meta},
        {std::string(kShaderPackageCacheInfoChunk), cacheInfo},
        {"fs-spv", pixel},
        {"vs-spv", vertex},
    };
    ByteBuffer out;
    std::string error;
    EXPECT_TRUE(WriteShaderPackageContainer(chunks, out, &error)) << error;
    return out;
}

void WriteAll(const std::filesystem::path& path, const ByteBuffer& bytes)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

uint32_t ArchivePartCount(const std::filesystem::path& archive)
{
    std::ifstream in(archive, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(kArchivePartCountAt));
    uint32_t count = 0;
    in.read(reinterpret_cast<char*>(&count), sizeof(count));
    return count;
}

ByteBuffer ReadAll(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return ByteBuffer(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A program that a cache hit serves: one vertex stage, and cache info with no include to check again.
void SaveProgram(const std::filesystem::path& path, uint8_t seed)
{
    std::string error;
    std::filesystem::create_directories(path.parent_path());
    ASSERT_TRUE(SaveShaderPkg(path, ShaderMeta{}, {{"vs", Filled(256, seed)}}, BuildShaderCacheInfoJson({}), &error))
        << error;
}

// Packs every file under `cache` into `archiveFile` at the shader cache's entries.
void PackCache(const std::filesystem::path& cache, const std::filesystem::path& archiveFile)
{
    ContentArchiveWriter writer;
    std::string error;
    ASSERT_TRUE(AddShaderCacheToArchive(cache, std::string(kShaderCacheEntryPrefix), writer, error)) << error;
    ASSERT_TRUE(writer.Write(archiveFile, error)) << error;
}

// Mounts `archive` at the content folder that holds the shader cache folder `cacheRoot`, as an engine start does:
// a shipped run lists the archive alone, a development run the content folder first. The mount is the process's:
// a test mounts for its scope and unmounts after.
class ScopedShaderCacheMount
{
public:
    ScopedShaderCacheMount(const std::filesystem::path& archive, const std::filesystem::path& cacheRoot, bool shipped)
    {
        const std::filesystem::path contentRoot = cacheRoot.parent_path().parent_path();
        GameEngine::FileSystem::ContentSources sources;
        if (!shipped)
            sources.AddFolder(contentRoot);
        std::string error;
        EXPECT_TRUE(sources.AddArchive(archive, contentRoot, error)) << error;
        GameEngine::FileSystem::MountContent(std::move(sources));
    }
    ~ScopedShaderCacheMount()
    {
        GameEngine::FileSystem::MountContent({});
    }
};

} // namespace

TEST(ShaderCacheArchive, AStageThatTwoProgramsShareIsStoredOnceAndEveryFileReadsBack)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Shaders";
    const ByteBuffer sharedVertex = Filled(4096, 3);
    const std::map<std::string, ByteBuffer> loose = {
        {"a1/program.shaderpkg", Package(Filled(40, 11), sharedVertex, Filled(3000, 17))},
        {"b2/program.shaderpkg", Package(Filled(40, 23), sharedVertex, Filled(3000, 29))},
        {"c3/program.shaderpkg", Package(Filled(40, 31), Filled(4096, 37), Filled(3000, 41))},
        {"program-index.bin", Filled(100, 5)},
    };
    for (const auto& [path, bytes] : loose)
        WriteAll(cache / path, bytes);

    ContentArchiveWriter writer;
    std::string error;
    ASSERT_TRUE(AddShaderCacheToArchive(cache, ".Cache/Shaders", writer, error)) << error;
    const auto archiveFile = root / "Content.gepak";
    ASSERT_TRUE(writer.Write(archiveFile, error)) << error;

    // Three heads, three pixel stages, two vertex stages and the index.
    EXPECT_EQ(ArchivePartCount(archiveFile), 9u);
    const auto archive = ContentArchive::Open(archiveFile, error);
    ASSERT_TRUE(archive) << error;
    EXPECT_EQ(archive->Paths().size(), loose.size());
    for (const auto& [path, bytes] : loose)
    {
        ByteBuffer read;
        ASSERT_TRUE(archive->ReadFile(".Cache/Shaders/" + path, read, error)) << error;
        EXPECT_EQ(read, bytes) << path;
    }
    std::filesystem::remove_all(root);
}

TEST(ShaderCacheArchive, APackageWithBytesThatNoChunkHoldsIsRefusedWithItsName)
{
    const auto root = MakeTempDir();
    ByteBuffer package = Package(Filled(40, 11), Filled(64, 3), Filled(64, 17));
    package.push_back(0);
    WriteAll(root / "a1" / "program.shaderpkg", package);

    ContentArchiveWriter writer;
    std::string error;
    EXPECT_FALSE(AddShaderCacheToArchive(root, ".Cache/Shaders", writer, error));
    EXPECT_NE(error.find("program.shaderpkg"), std::string::npos) << error;
    EXPECT_NE(error.find("no chunk holds"), std::string::npos) << error;
    std::filesystem::remove_all(root);
}

// A shipped run with no loose program serves the program from the archive, as the loose file's bytes.
TEST(ShaderCacheArchive, AProgramInTheArchiveIsAHit)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    const auto program = cache / "a1" / "program.shaderpkg";
    SaveProgram(program, 7);
    const ByteBuffer loose = ReadAll(program);
    PackCache(cache, root / "Content.gepak");
    std::filesystem::remove_all(cache);
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        ShaderProgramCompileResult served;
        EXPECT_TRUE(ShaderCompileService::ServeCachedProgram(program, ShaderSourceKind::SpirV, served));
        ByteBuffer read;
        EXPECT_TRUE(ReadShaderCacheFile(program, read));
        EXPECT_EQ(read, loose);
    }
    std::filesystem::remove_all(root);
}

// A cache hit takes the mount with no lock and no copy: it allocates no more than the entry's name and the
// archive's own read of that entry.
TEST(ShaderCacheArchive, ACacheHitAllocatesNoMoreThanTheArchiveReadOfItsEntry)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    const auto program = cache / "a1" / "program.shaderpkg";
    SaveProgram(program, 7);
    const ByteBuffer loose = ReadAll(program);
    PackCache(cache, root / "Content.gepak");
    std::filesystem::remove_all(cache);
    std::string error;
    const std::optional<ContentArchive> archive = ContentArchive::Open(root / "Content.gepak", error);
    ASSERT_TRUE(archive.has_value()) << error;
    std::uint64_t hitAllocations = 0;
    std::uint64_t archiveAllocations = 0;
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        ByteBuffer read;
        read.reserve(loose.size());
        EXPECT_TRUE(ReadShaderCacheFile(program, read));
        {
            const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
            EXPECT_TRUE(ReadShaderCacheFile(program, read));
            hitAllocations = scope.Count();
        }
        EXPECT_EQ(read, loose);
        ByteBuffer direct;
        direct.reserve(loose.size());
        {
            const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
            const std::string entry = GameEngine::PathToUtf8(GameEngine::PathFromUtf8(kShaderCacheEntryPrefix) /
                                                             GameEngine::RelativePathUnderRoot(program, cache));
            EXPECT_TRUE(archive->ReadFile(entry, direct, error)) << error;
            archiveAllocations = scope.Count();
        }
        EXPECT_EQ(direct, loose);
    }
    std::filesystem::remove_all(root);
    if (archiveAllocations == 0)
        GTEST_SKIP() << "the Rendering image counts no allocations in this configuration (Release)";
    EXPECT_LE(hitAllocations, archiveAllocations);
}

// A development run reads a loose program before the archive's copy; a shipped run reads the archive only.
TEST(ShaderCacheArchive, ALooseProgramWinsInADevelopmentRun)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    const auto program = cache / "a1" / "program.shaderpkg";
    SaveProgram(program, 7);
    const ByteBuffer packed = ReadAll(program);
    PackCache(cache, root / "Content.gepak");
    SaveProgram(program, 9);
    const ByteBuffer loose = ReadAll(program);
    ASSERT_NE(loose, packed);
    ByteBuffer read;
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, false);
        EXPECT_TRUE(ReadShaderCacheFile(program, read));
        EXPECT_EQ(read, loose);
    }
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        EXPECT_TRUE(ReadShaderCacheFile(program, read));
        EXPECT_EQ(read, packed);
    }
    std::filesystem::remove_all(root);
}

// A development run probes the archive after its read-only roots and before its writable root.
TEST(ShaderCacheArchive, ADevelopmentRunProbesTheArchiveAfterItsReadOnlyRoots)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    SaveProgram(cache / "a1" / "program.shaderpkg", 7);
    PackCache(cache, root / "Content.gepak");
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, false);
        EXPECT_EQ(ShaderCacheProbeRoots({root / "EditorCache"}, root / "UserCache"),
                  (std::vector<std::filesystem::path>{root / "EditorCache", cache.lexically_normal(), root / "UserCache"}));
    }
    std::filesystem::remove_all(root);
}

// A shipped run reads no loose program that the archive lacks: the archive is its only source.
TEST(ShaderCacheArchive, AShippedRunReadsNoLooseProgramThatTheArchiveLacks)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    SaveProgram(cache / "a1" / "program.shaderpkg", 7);
    PackCache(cache, root / "Content.gepak");
    const auto unpacked = cache / "b2" / "program.shaderpkg";
    SaveProgram(unpacked, 9);
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        ByteBuffer read;
        EXPECT_FALSE(ReadShaderCacheFile(unpacked, read));
        ShaderProgramCompileResult served;
        EXPECT_FALSE(ShaderCompileService::ServeCachedProgram(unpacked, ShaderSourceKind::SpirV, served));
    }
    std::filesystem::remove_all(root);
}

// An archive cut after the mount refuses its entry with one error line that states the fix; a missing entry is a
// quiet miss.
TEST(ShaderCacheArchive, AnArchiveCutAfterTheMountLogsOneErrorAndAMissingEntryNone)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    const auto program = cache / "a1" / "program.shaderpkg";
    SaveProgram(program, 7);
    PackCache(cache, root / "Content.gepak");
    std::filesystem::remove_all(cache);
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        std::vector<std::string> errors;
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        ByteBuffer read;
        EXPECT_FALSE(ReadShaderCacheFile(cache / "b2" / "program.shaderpkg", read));
        Logger::Log::Flush();
        EXPECT_TRUE(errors.empty());
        capture.Clear();

        std::filesystem::resize_file(root / "Content.gepak", kArchivePartCountAt);
        EXPECT_FALSE(ReadShaderCacheFile(program, read));
        Logger::Log::Flush();
        ASSERT_EQ(errors.size(), 1u);
        EXPECT_NE(errors[0].find("export the game again"), std::string::npos) << errors[0];
    }
    std::filesystem::remove_all(root);
}

// A shipped run reads a program it compiled itself from its writable root: the archive serves only its own folder.
TEST(ShaderCacheArchive, AShippedRunReadsItsOwnProgramFromItsWritableRoot)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    SaveProgram(cache / "a1" / "program.shaderpkg", 7);
    PackCache(cache, root / "Content.gepak");
    std::filesystem::remove_all(cache);
    const auto compiled = root / "UserCache" / "a1" / "program.shaderpkg";
    SaveProgram(compiled, 9);
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        EXPECT_FALSE(ShaderCacheArchiveServes(compiled));
        ShaderProgramCompileResult served;
        EXPECT_TRUE(ShaderCompileService::ServeCachedProgram(compiled, ShaderSourceKind::SpirV, served));
    }
    std::filesystem::remove_all(root);
}

// A request with no read-only root (the ocean's, the terrain's) probes the archive before its writable root.
TEST(ShaderCacheArchive, ARequestWithNoReadOnlyRootIsServedFromTheArchive)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    SaveProgram(cache / "a1" / "program.shaderpkg", 7);
    PackCache(cache, root / "Content.gepak");
    std::filesystem::remove_all(cache);
    const auto writable = root / "UserCache";
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        const std::vector<std::filesystem::path> roots = ShaderCacheProbeRoots({}, writable);
        ASSERT_EQ(roots, (std::vector<std::filesystem::path>{cache.lexically_normal(), writable}));
        ShaderProgramCompileResult served;
        EXPECT_TRUE(ShaderCompileService::ServeCachedProgram(roots.front() / "a1" / "program.shaderpkg",
                                                             ShaderSourceKind::SpirV, served));
    }
    std::filesystem::remove_all(root);
}

// A shipped run reads the program index and the Metal libraries from the archive, with no loose copy.
TEST(ShaderCacheArchive, TheProgramIndexAndTheMetalLibrariesReadFromTheArchive)
{
    const auto root = MakeTempDir();
    const auto cache = root / "Game" / ".Cache" / "Shaders";
    const auto index = cache / kShaderProgramIndexFileName;
    const auto metal = cache / kMetalLibraryArchiveFileName;
    const MaterialBuildContext context;
    std::string error;
    std::filesystem::create_directories(cache);
    ASSERT_TRUE(ShaderProgramIndex::Write(index, {}, {}, context, &error)) << error;
    WriteAll(metal, Filled(64, 5));
    PackCache(cache, root / "Content.gepak");
    std::filesystem::remove_all(cache);
    {
        ScopedShaderCacheMount mount(root / "Content.gepak", cache, true);
        std::string reason;
        EXPECT_NE(ShaderProgramIndex::Load(index, context, &reason), nullptr) << reason;
        EXPECT_TRUE(ShaderCacheArchiveServes(metal));
        ByteBuffer read;
        EXPECT_TRUE(ReadShaderCacheFile(metal, read));
        EXPECT_EQ(read, Filled(64, 5));
    }
    std::filesystem::remove_all(root);
}
