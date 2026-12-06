// The program index's file: what a load gives back, what it refuses and why, and what it asks of the allocator.

#include <gtest/gtest.h>

#include "Memory/AllocationCountScope.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::PathFromUtf8;
using GameEngine::PathToUtf8;

namespace
{
constexpr bool kWindowsPaths = std::filesystem::path::preferred_separator != '/';

// A folder under the temporary directory, removed with the scope.
struct TempFolder
{
    TempFolder()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        Root = std::filesystem::temp_directory_path() / ("ge_program_index_" + std::to_string(stamp));
        std::filesystem::create_directories(Root);
    }
    ~TempFolder()
    {
        std::error_code error;
        std::filesystem::remove_all(Root, error);
    }
    TempFolder(const TempFolder&) = delete;
    TempFolder& operator=(const TempFolder&) = delete;
    std::filesystem::path Root;
};

// A device with the device shader inputs in `inputs`, under the full profile, for the scope.
struct ScopedDeviceInputs
{
    explicit ScopedDeviceInputs(DeviceShaderInputMask inputs)
    {
        SetCompatShaderProfile(false);
        SetInterpolationFunctionsAvailable((inputs & kInterpolationFunctionsInput) != 0);
        SetClipDistancesAvailable((inputs & kClipDistancesInput) != 0);
        SetFragmentQuadOperationsAvailable((inputs & kFragmentQuadOperationsInput) != 0);
    }
    ~ScopedDeviceInputs()
    {
        SetCompatShaderProfile(PreviousCompat);
        SetInterpolationFunctionsAvailable(PreviousInterpolationFunctions);
        SetClipDistancesAvailable(PreviousClipDistances);
        SetFragmentQuadOperationsAvailable(PreviousFragmentQuadOperations);
    }
    ScopedDeviceInputs(const ScopedDeviceInputs&) = delete;
    ScopedDeviceInputs& operator=(const ScopedDeviceInputs&) = delete;

    bool PreviousCompat = IsCompatShaderProfile();
    bool PreviousInterpolationFunctions = AreInterpolationFunctionsAvailable();
    bool PreviousClipDistances = AreClipDistancesAvailable();
    bool PreviousFragmentQuadOperations = AreFragmentQuadOperationsAvailable();
};

constexpr DeviceShaderInputMask kEveryDeviceInput =
    kInterpolationFunctionsInput | kClipDistancesInput | kFragmentQuadOperationsInput;

// `count` entries as a cook writes them: a key directory of 16 hex digits and the program's file, the keys out of
// order, and the device inputs in a pattern that gives each input a different share of the entries. Every path
// has the same length, so two lists with other tags make files of one size.
std::vector<ShaderProgramIndex::Entry> CookedEntries(size_t count, char tag)
{
    std::vector<ShaderProgramIndex::Entry> entries;
    for (size_t i = 0; i < count; ++i)
    {
        const uint64_t key = (i + 1) * 0x9E3779B97F4A7C15ull;
        char folder[17];
        std::snprintf(folder, sizeof(folder), "%016llx", static_cast<unsigned long long>(key));
        const auto inputs = static_cast<DeviceShaderInputMask>((i % 2 ? kInterpolationFunctionsInput : 0) |
                                                               (i % 3 ? 0 : kClipDistancesInput) |
                                                               (i % 5 ? 0 : kFragmentQuadOperationsInput));
        entries.push_back({key, std::string(folder) + "/program-" + tag + ".shaderpkg", inputs});
    }
    return entries;
}

std::vector<char> ReadBytes(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void WriteBytes(const std::filesystem::path& file, const std::vector<char>& bytes)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// True when a load of an index whose one entry names `packagePath` gives an index. The index is written with a path
// of as many 'a' characters, and the path's bytes are then put in its place, so the writer's rule does not decide.
bool LoadTakesPackagePath(const std::filesystem::path& indexPath, const std::string& packagePath,
                          const MaterialBuildContext& context)
{
    std::string error;
    EXPECT_TRUE(ShaderProgramIndex::Write(indexPath, {{1, std::string(packagePath.size(), 'a'), 0}}, {}, context,
                                          &error))
        << error;
    std::vector<char> bytes = ReadBytes(indexPath);
    // The one entry is the file's tail: its path's length (4 bytes), its path and its device inputs (1 byte).
    std::copy(packagePath.begin(), packagePath.end(), bytes.end() - 1 - static_cast<std::ptrdiff_t>(packagePath.size()));
    WriteBytes(indexPath, bytes);
    std::string reason;
    return ShaderProgramIndex::Load(indexPath, context, &reason) != nullptr;
}

// A path object's reading of a package path: no root name, no root directory and no ".." part on the platform that
// runs the test. It is the oracle of the table of the package paths that this reading takes and the shared rule
// refuses.
bool PathObjectRuleAccepts(const std::string& packagePath)
{
    const std::filesystem::path path(packagePath);
    if (packagePath.empty() || path.has_root_name() || path.has_root_directory())
        return false;
    return std::none_of(path.begin(), path.end(), [](const std::filesystem::path& part) { return part == ".."; });
}

// A package path that the shared rule refuses, and the path object's answer for it on a POSIX system and on Windows.
struct RefusedPackagePathRow
{
    std::string Path;
    bool PathObjectPosix;
    bool PathObjectWindows;
};

// The package paths that a path object takes on at least one platform and that IsContainedRelativePath refuses: the
// index refuses each of them on every platform.
std::vector<RefusedPackagePathRow> PathObjectOnlyRows()
{
    return {
        {"./a", true, true},
        {"a/./b", true, true},
        {"a//b", true, true},
        {"a/", true, true},
        {"a/b/", true, true},
        {"a/...", true, true},
        {"..a/b..", true, true},
        {"a./b", true, true},
        {"a /b", true, true},
        {"con", true, true},
        {"a/NUL.txt", true, true},
        {"com1", true, true},
        {"a\\b", true, true},
        {"a\\..\\b", true, false},
        {"..\\a", true, false},
        {"a\\..", true, false},
        {"\\a", true, false},
        {"\\\\server\\share\\a", true, false},
        {"C:a", true, false},
        {"C:\\a", true, false},
        {"C:/a", true, false},
        {"z:", true, false},
        {"a:b", true, false},
        {"1:a", true, true},
        {"ab:c", true, true},
        {std::string("a\0b", 3), true, true},
    };
}

// Writes `bytes` as the index at `path`, expects its load to be refused, and gives the reason.
std::string LoadRefusal(const std::filesystem::path& path, const std::vector<char>& bytes,
                        const MaterialBuildContext& context)
{
    WriteBytes(path, bytes);
    std::string reason;
    EXPECT_EQ(ShaderProgramIndex::Load(path, context, &reason), nullptr);
    return reason;
}

// The number of memory requests of one load of an index of `count` cooked entries, written under `root`.
uint64_t MemoryRequestsOfALoad(const std::filesystem::path& root, size_t count, const MaterialBuildContext& context)
{
    const auto path = root / std::to_string(count) / kShaderProgramIndexFileName;
    std::string error;
    EXPECT_TRUE(ShaderProgramIndex::Write(path, CookedEntries(count, 'a'), {}, context, &error)) << error;
    std::string reason;
    reason.reserve(256);
    std::shared_ptr<const ShaderProgramIndex> index;
    uint64_t requests = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        index = ShaderProgramIndex::Load(path, context, &reason);
        requests = scope.Count();
    }
    EXPECT_NE(index, nullptr) << reason;
    EXPECT_EQ(index ? index->Size() : 0u, count);
    return requests;
}

std::string TraceName(const std::string& packagePath)
{
    return packagePath.size() > 64 ? std::to_string(packagePath.size()) + " characters" : "'" + packagePath + "'";
}
} // namespace

// The writer and a load take a package path exactly when IsContainedRelativePath does, except a path that is not
// well-formed UTF-8: both refuse it. The writer also refuses a path longer than the file's 1024-byte string limit.
TEST(ShaderProgramIndex, TheWriterAndALoadTakeAPackagePathExactlyWhenTheSharedRuleDoes)
{
    const TempFolder folder;
    const MaterialBuildContext context;
    const auto indexPath = folder.Root / kShaderProgramIndexFileName;
    const std::vector<std::pair<std::string, bool>> rows = {
        {"0123456789abcdef/program.shaderpkg", true},
        {"\xC3\xBC" "ber/pr\xC3\xB6gram.shaderpkg", true},
        {"../a/program.shaderpkg", false},
        {"a/../../program.shaderpkg", false},
        {"/a/program.shaderpkg", false},
        {std::string(1024, 'a'), true},
    };
    for (const auto& [packagePath, accepted] : rows)
    {
        SCOPED_TRACE(TraceName(packagePath));
        EXPECT_EQ(GameEngine::IsContainedRelativePath(packagePath), accepted);
        std::string error;
        EXPECT_EQ(ShaderProgramIndex::Write(indexPath, {{1, packagePath, 0}}, {}, context, &error), accepted) << error;
        EXPECT_EQ(LoadTakesPackagePath(indexPath, packagePath, context), accepted);
    }
    std::string error;
    EXPECT_FALSE(ShaderProgramIndex::Write(indexPath, {{1, std::string(1025, 'a'), 0}}, {}, context, &error));

    // "caf" and the byte 0x82, an e with an acute accent in code page 437: the shared rule takes it, UTF-8 does not.
    const std::string notUtf8 = "caf\x82/program.shaderpkg";
    EXPECT_TRUE(GameEngine::IsContainedRelativePath(notUtf8));
    EXPECT_FALSE(ShaderProgramIndex::Write(indexPath, {{1, notUtf8, 0}}, {}, context, &error));
    EXPECT_FALSE(LoadTakesPackagePath(indexPath, notUtf8, context));
}

// Each package path that a path object takes and the shared rule refuses is refused by the writer and by a load.
TEST(ShaderProgramIndex, APackagePathThatOnlyAPathObjectTakesIsRefused)
{
    const TempFolder folder;
    const MaterialBuildContext context;
    const auto indexPath = folder.Root / kShaderProgramIndexFileName;
    for (const RefusedPackagePathRow& row : PathObjectOnlyRows())
    {
        SCOPED_TRACE(TraceName(row.Path));
        EXPECT_EQ(PathObjectRuleAccepts(row.Path), kWindowsPaths ? row.PathObjectWindows : row.PathObjectPosix);
        EXPECT_FALSE(GameEngine::IsContainedRelativePath(row.Path));
        std::string error;
        EXPECT_FALSE(ShaderProgramIndex::Write(indexPath, {{1, row.Path, 0}}, {}, context, &error));
        EXPECT_FALSE(LoadTakesPackagePath(indexPath, row.Path, context));
    }
}

// Two indexes of one size, loaded one after the other, each find every key they were written with, at its own
// package, and serve the entries whose device inputs this device matches.
TEST(ShaderProgramIndex, ALoadedIndexFindsEveryEntryItWasWrittenWith)
{
    const TempFolder folder;
    const MaterialBuildContext context;
    constexpr size_t kCount = 300;
    const auto first = CookedEntries(kCount, 'a');
    const auto second = CookedEntries(kCount, 'b');
    const auto firstPath = folder.Root / "a" / kShaderProgramIndexFileName;
    const auto secondPath = folder.Root / "b" / kShaderProgramIndexFileName;
    {
        const ScopedDeviceInputs cookedDevice(kEveryDeviceInput);
        std::string error;
        ASSERT_TRUE(ShaderProgramIndex::Write(firstPath, first, {}, context, &error)) << error;
        ASSERT_TRUE(ShaderProgramIndex::Write(secondPath, second, {}, context, &error)) << error;
    }
    ASSERT_EQ(std::filesystem::file_size(firstPath), std::filesystem::file_size(secondPath));

    std::string reason;
    const std::shared_ptr<const ShaderProgramIndex> firstIndex = ShaderProgramIndex::Load(firstPath, context, &reason);
    ASSERT_NE(firstIndex, nullptr) << reason;
    const std::shared_ptr<const ShaderProgramIndex> secondIndex = ShaderProgramIndex::Load(secondPath, context, &reason);
    ASSERT_NE(secondIndex, nullptr) << reason;

    for (const auto& [index, entries] : {std::pair{firstIndex, first}, std::pair{secondIndex, second}})
    {
        EXPECT_EQ(index->Size(), kCount);
        for (const ShaderProgramIndex::Entry& entry : entries)
            EXPECT_EQ(index->Find(entry.InputKey), index->CacheRoot() / PathFromUtf8(entry.PackagePath));
        EXPECT_TRUE(index->Find(entries.front().InputKey ^ 1u).empty());
    }
    for (const DeviceShaderInput& lacking : kDeviceShaderInputs)
    {
        SCOPED_TRACE(std::string(lacking.Capability));
        const ScopedDeviceInputs runtimeDevice(static_cast<DeviceShaderInputMask>(kEveryDeviceInput & ~lacking.Bit));
        const auto served = static_cast<size_t>(std::count_if(
            first.begin(), first.end(),
            [&](const ShaderProgramIndex::Entry& entry) { return (entry.DeviceInputs & lacking.Bit) == 0; }));
        EXPECT_EQ(firstIndex->ServedOnThisDevice(), served);
        EXPECT_EQ(secondIndex->ServedOnThisDevice(), served);
    }
}

// A package path with a character outside ASCII names the file that its UTF-8 text spells, also on a platform whose
// narrow text is in another code page.
TEST(ShaderProgramIndex, ALoadedIndexFindsAPackagePathOutsideAsciiByItsUtf8Text)
{
    const TempFolder folder;
    const MaterialBuildContext context;
    const auto indexPath = folder.Root / kShaderProgramIndexFileName;
    // A folder named "uber" with a diaeresis on the u (U+00FC), in UTF-8 bytes.
    const std::string packagePath = "\xC3\xBC" "ber/program.shaderpkg";
    std::string error;
    ASSERT_TRUE(ShaderProgramIndex::Write(indexPath, {{1, packagePath, 0}}, {}, context, &error)) << error;
    std::string reason;
    const std::shared_ptr<const ShaderProgramIndex> index = ShaderProgramIndex::Load(indexPath, context, &reason);
    ASSERT_NE(index, nullptr) << reason;
    EXPECT_EQ(index->Find(1), index->CacheRoot() / PathFromUtf8(packagePath));
}

// Each damaged file is refused with a reason that names its damage.
TEST(ShaderProgramIndex, ADamagedIndexIsRefusedWithItsReason)
{
    const TempFolder folder;
    const MaterialBuildContext context;
    const auto path = folder.Root / kShaderProgramIndexFileName;
    const std::string name = PathToUtf8(path);
    std::string error;
    ASSERT_TRUE(ShaderProgramIndex::Write(path, {{7, "aa/program.shaderpkg", 0}}, {}, context, &error)) << error;
    const std::vector<char> written = ReadBytes(path);
    const std::string inputs = ShaderProgramIndex::CurrentCompileInputs();
    // The one entry is the file's tail: its path's length (4 bytes), its path and its device inputs (1 byte).
    const size_t pathAt = written.size() - 1 - std::string("aa/program.shaderpkg").size();
    // The compile inputs' text follows the magic (8 bytes), the version (4) and its length (4).
    constexpr size_t kInputsAt = 16;

    std::vector<char> bytes = written;
    bytes[pathAt] = '.';
    bytes[pathAt + 1] = '.';
    EXPECT_EQ(LoadRefusal(path, bytes, context), name + " is corrupt: an entry names '../program.shaderpkg'");

    bytes = written;
    bytes[kInputsAt] = bytes[kInputsAt] == 'x' ? 'y' : 'x';
    EXPECT_EQ(LoadRefusal(path, bytes, context), name + " was cooked for '" + std::string(1, bytes[kInputsAt]) +
                                                     inputs.substr(1) + "' and this runtime compiles for '" + inputs +
                                                     "'; cook the materials for this device class");

    bytes = written;
    bytes.resize(bytes.size() - 6);
    EXPECT_EQ(LoadRefusal(path, bytes, context), name + " is truncated");

    bytes = written;
    const uint32_t tooLong = 1025;
    std::memcpy(bytes.data() + pathAt - sizeof(tooLong), &tooLong, sizeof(tooLong));
    EXPECT_EQ(LoadRefusal(path, bytes, context), name + " is truncated");

    bytes = written;
    bytes.resize(kInputsAt + 3);
    EXPECT_EQ(LoadRefusal(path, bytes, context), name + " is truncated");

    bytes = written;
    bytes.push_back('\0');
    EXPECT_EQ(LoadRefusal(path, bytes, context), name + " is corrupt: bytes follow its last entry");
}

// A load asks for memory the same number of times whatever the number of entries: the file's bytes are read once and
// the entries read their package paths in place. Comparing two sizes cancels the standard library's own requests.
TEST(ShaderProgramIndex, ALoadAsksForMemoryTheSameNumberOfTimesForAnyNumberOfEntries)
{
    const TempFolder folder;
    const MaterialBuildContext context;
    const uint64_t few = MemoryRequestsOfALoad(folder.Root, 64, context);
    const uint64_t many = MemoryRequestsOfALoad(folder.Root, 128, context);
    RecordProperty("requests_for_64_entries", std::to_string(few));
    RecordProperty("requests_for_128_entries", std::to_string(many));
    if (few == 0)
        GTEST_SKIP() << "the Rendering image counts no allocations in this configuration";
    EXPECT_EQ(many, few) << "a load of 128 entries asked " << many << " times, of 64 entries " << few << " times";
}
