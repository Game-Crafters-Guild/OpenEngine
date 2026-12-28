// The mark of a native module: which engine it was built for, read from its file before it loads.
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/ModuleMark.h"

#include "../ScopedUnreadableFile.h"
#include "../TestTempDir.h"
#include "FakeModule.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#if defined(_WIN32)
#include <cstdio>
#include <io.h> // _locking
#include <memory>
#include <share.h> // _SH_DENYNO
#include <sys/locking.h>
#endif

namespace
{
namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
namespace nst = GameEngine::NativeScripting::Testing;

std::optional<GE_ModuleMark> ReadMarkOf(const std::string& bytes)
{
    const GameEngine::TestUtils::ScopedTempDir folder(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_mark"));
    const fs::path file = folder.Path() / "Module.bin";
    std::ofstream(file, std::ios::binary) << bytes;
    return ns::ReadModuleMark(file).Mark;
}

std::string MismatchOf(const GE_ModuleMark& host, const GE_ModuleMark& module)
{
    return ns::DescribeModuleMarkMismatch(host, {.IsReadable = true, .Mark = module});
}

// A module that the compiler and the linker of this system made. Its mark is there although no code refers to it.
TEST(ModuleMark, IsInTheFileOfABuiltModuleAndFitsThisEngine)
{
    const fs::path module(GE_NATIVE_VALID_ABI_PROBE);
    const std::optional<GE_ModuleMark> mark = ns::ReadModuleMark(module).Mark;
    ASSERT_TRUE(mark) << module;
    EXPECT_EQ(MismatchOf(ns::HostModuleMark(0u), *mark), "");
    const GE_ModuleMark expected = nst::MarkForThisEngine();
    EXPECT_EQ(std::memcmp(&*mark, &expected, sizeof(expected)), 0);
}

TEST(ModuleMark, IsFoundAtEachPlaceAndOnlyWhole)
{
    const GE_ModuleMark mark = nst::MarkForThisEngine();
    const std::string bytes(reinterpret_cast<const char*>(&mark), sizeof(mark));
    EXPECT_TRUE(ReadMarkOf(bytes));
    EXPECT_TRUE(ReadMarkOf("G" + bytes)) << "the first letter of the mark right before it";
    EXPECT_TRUE(ReadMarkOf(std::string(100000, 'G') + bytes + "GE"));
    // The file is read in blocks of this size.
    constexpr std::size_t kBlockBytes = 1024u * 1024u;
    for (const std::size_t before : {kBlockBytes - sizeof(mark), kBlockBytes - 40u, kBlockBytes - 1u, kBlockBytes})
        EXPECT_TRUE(ReadMarkOf(std::string(before, 'G') + bytes)) << before;
    EXPECT_FALSE(ReadMarkOf(std::string(kBlockBytes - 40u, 'G') + bytes.substr(0, bytes.size() - 1)));
    EXPECT_FALSE(ReadMarkOf(""));
    EXPECT_FALSE(ReadMarkOf("GE"));
    EXPECT_FALSE(ReadMarkOf("text" + bytes.substr(0, bytes.size() - 1))) << "the end of the mark is not in the file";
    EXPECT_FALSE(ns::ReadModuleMark("no-such-folder/Module.bin").Mark);
    EXPECT_FALSE(ns::ReadModuleMark(fs::temp_directory_path()).Mark) << "a folder";
}

// A file that another program holds can have a mark, so the text says that it is held, not that its engine is unknown.
TEST(ModuleMark, AFileThatDoesNotOpenIsNoFileWithoutAMark)
{
    const GameEngine::TestUtils::ScopedTempDir folder(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_mark"));
    const fs::path file = folder.Path() / "Module.bin";
    std::ofstream(file, std::ios::binary) << "no mark";
    const auto reason = [&file]
    { return ns::DescribeModuleMarkMismatch(ns::HostModuleMark(0u), ns::ReadModuleMark(file)); };
    EXPECT_NE(reason().find("does not say for which engine version"), std::string::npos) << reason();

    const GameEngine::TestUtils::ScopedUnreadableFile held(file);
    if (!held.Holds())
        GTEST_SKIP() << "this user reads each file";
    EXPECT_NE(reason().find("another program has its file open"), std::string::npos) << reason();
}

#if defined(_WIN32)
// The file opens, and the system refuses the read of a part that another program has locked.
TEST(ModuleMark, AFileWithALockedPartIsNoFileWithoutAMark)
{
    const GameEngine::TestUtils::ScopedTempDir folder(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_mark"));
    const fs::path file = folder.Path() / "Module.bin";
    std::ofstream(file, std::ios::binary) << nst::FakeModule();
    const std::unique_ptr<std::FILE, int (*)(std::FILE*)> locked(_wfsopen(file.c_str(), L"r+bN", _SH_DENYNO),
                                                                 &std::fclose);
    ASSERT_TRUE(locked);
    ASSERT_EQ(_locking(_fileno(locked.get()), _LK_NBLCK, 1), 0);
    const std::string reason = ns::DescribeModuleMarkMismatch(ns::HostModuleMark(0u), ns::ReadModuleMark(file));
    EXPECT_NE(reason.find("another program has its file open"), std::string::npos) << reason;
}
#endif

// A Player has no editor and refuses a module for one. An editor takes the modules for it and the runtime modules.
TEST(ModuleMark, AnEditorModuleFitsOnlyItsEditor)
{
    GE_ModuleMark editorModule = nst::MarkForThisEngine();
    editorModule.EditorInterface = 7u;
    EXPECT_EQ(MismatchOf(ns::HostModuleMark(7u), editorModule), "");
    EXPECT_NE(MismatchOf(ns::HostModuleMark(8u), editorModule), "");
    EXPECT_NE(MismatchOf(ns::HostModuleMark(0u), editorModule), "");
    EXPECT_EQ(MismatchOf(ns::HostModuleMark(7u), nst::MarkForThisEngine()), "");
}
} // namespace
