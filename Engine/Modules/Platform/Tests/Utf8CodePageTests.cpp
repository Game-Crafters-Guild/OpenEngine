// UTF-8 is the code page of the programs on Windows: cmake/Utf8CodePage.cmake gives each one the manifest. This program
// has it too, and it reads the manifest of each program that the build has made.

#include <gtest/gtest.h>

#include "Engine/Build/CancellableShellProcess.h"
#include "Platform/Shell.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;

constexpr std::string_view kReadArgument = "--read-file";
constexpr std::string_view kContent = "read by its name";

// "Straße", "Café" with the accent as a sign of its own, and two Japanese letters. No other code page has them all.
constexpr std::wstring_view kFolders = L"Stra\u00DF" L"e/Cafe\u0301/\u65E5\u672C";
constexpr std::string_view kFoldersInUtf8 = "Stra\xC3\x9F" "e/Cafe\xCC\x81/\xE6\x97\xA5\xE6\x9C\xAC";

class Utf8CodePage : public testing::Test
{
protected:
    void SetUp() override
    {
        std::filesystem::create_directories(m_File.parent_path());
        std::ofstream(m_File, std::ios::binary) << kContent;
    }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("utf8 code page")};
    const std::filesystem::path m_File = m_Root.Path() / kFolders / L"\u00C4.txt";
};

BOOL CALLBACK AddManifest(HMODULE program, LPCWSTR type, LPWSTR name, LONG_PTR manifests)
{
    const HRSRC resource = ::FindResourceW(program, name, type);
    const HGLOBAL data = resource ? ::LoadResource(program, resource) : nullptr;
    const char* const text = data ? static_cast<const char*>(::LockResource(data)) : nullptr;
    reinterpret_cast<std::vector<std::string>*>(manifests)->emplace_back(
        text ? std::string(text, ::SizeofResource(program, resource)) : std::string());
    return TRUE;
}

std::vector<std::string> ReadManifests(const std::filesystem::path& program)
{
    std::vector<std::string> manifests;
    const HMODULE file = ::LoadLibraryExW(program.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (!file)
        return manifests;
    ::EnumResourceNamesW(file, MAKEINTRESOURCEW(24) /* RT_MANIFEST */, &AddManifest,
                         reinterpret_cast<LONG_PTR>(&manifests));
    ::FreeLibrary(file);
    return manifests;
}
} // namespace

TEST_F(Utf8CodePage, TheTextOfAPathIsUtf8AndGivesThePathAgain)
{
    EXPECT_EQ(std::filesystem::path(kFolders).generic_string(), kFoldersInUtf8);
    EXPECT_EQ(m_File.string(), PathToNativeUtf8(m_File));
    EXPECT_EQ(std::filesystem::path(m_File.string()), m_File);
}

TEST_F(Utf8CodePage, TheCRuntimeAndWindowsTakeAndGiveTheTextOfAPath)
{
    std::FILE* const file = std::fopen(m_File.string().c_str(), "rb");
    ASSERT_NE(file, nullptr);
    std::fclose(file);
    EXPECT_NE(::GetFileAttributesA(m_File.string().c_str()), INVALID_FILE_ATTRIBUTES);

    ASSERT_EQ(::_wputenv_s(L"GE_UTF8_CODE_PAGE_TEST", m_File.c_str()), 0);
    const char* const value = std::getenv("GE_UTF8_CODE_PAGE_TEST");
    EXPECT_EQ(value ? std::string_view(value) : std::string_view(), m_File.string());
    ::_wputenv_s(L"GE_UTF8_CODE_PAGE_TEST", L"");
}

TEST_F(Utf8CodePage, AChildProgramOpensTheFileOfItsArgument)
{
    const ShellProcessResult child = RunProcessCaptured(PathToNativeUtf8(Platform::GetExecutablePath()),
                                                        {std::string(kReadArgument), m_File.string()});
    EXPECT_EQ(child.exitCode, 0) << child.startError << child.output;
}

// The build writes the list (ge_use_utf8_code_page_in_each_program). A program that is not built yet has no file.
TEST(Utf8CodePagePrograms, EachProgramOfTheBuildHasOneManifestWithTheCodePage)
{
    const std::filesystem::path list = Platform::GetExecutablePath().parent_path() / "Utf8CodePagePrograms.txt";
    std::ifstream file(list);
    ASSERT_TRUE(file.is_open()) << PathToUtf8(list) << " is missing: CMake writes it with the build files";

    std::vector<std::string> read;
    std::string line;
    while (std::getline(file, line))
    {
        const std::filesystem::path program = PathFromUtf8(line);
        if (line.empty() || !std::filesystem::exists(program))
            continue;
        read.push_back(PathToUtf8(program.stem()));
        const std::vector<std::string> manifests = ReadManifests(program);
        ASSERT_EQ(manifests.size(), 1u) << line;
        const std::string& manifest = manifests.front();
        // The setting as the linker writes it: "<activeCodePage xmlns=...>UTF-8</activeCodePage>".
        EXPECT_NE(manifest.find(">UTF-8</activeCodePage>"), std::string::npos)
            << line << " takes paths in the code page of the system. Build it again; when that does not help, look for "
            << "a manifest of its own, which must have the setting of cmake/Utf8CodePage.manifest.";
        EXPECT_NE(manifest.find("asInvoker"), std::string::npos) << line << " has lost the manifest of the linker";
    }
    // Each build of the engine makes this tool first.
    EXPECT_NE(std::find(read.begin(), read.end(), "ComponentScanner"), read.end()) << "the list misses programs";
}

int main(int argc, char** argv)
{
    // The child of AChildProgramOpensTheFileOfItsArgument.
    if (argc == 3 && argv[1] == kReadArgument)
    {
        std::ifstream file(argv[2], std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {}) == kContent ? 0 : 1;
    }
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
