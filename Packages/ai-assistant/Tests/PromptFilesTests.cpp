#include "PromptFiles/PromptFiles.h"
#include "Providers/ClaudeSessionProvider.h"
#include "Providers/CodexSessionProvider.h"

#include "Image/Decode.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
class PromptFilesTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = std::filesystem::temp_directory_path() / "ai-prompt-files-tests" /
                 ::testing::UnitTest::GetInstance()->current_test_info()->name();
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root);
    }
    void TearDown() override { std::filesystem::remove_all(m_Root); }

    std::filesystem::path Write(const std::string& name, const std::string& bytes) const
    {
        const std::filesystem::path path = m_Root / name;
        std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        return path;
    }

    // Reads `path` for a prompt in a project at the test's folder.
    PromptFileLoad Load(const std::filesystem::path& path) const { return PromptFiles::Load(path, m_Root); }

    // The folder of another project, made on disk, so that the ancestor walk of the in-project test runs too.
    std::filesystem::path OtherProject() const
    {
        const std::filesystem::path other = m_Root / "OtherProject";
        std::filesystem::create_directories(other);
        return other;
    }

    std::filesystem::path m_Root;
};

std::string BigEndian32(uint32_t value)
{
    return {static_cast<char>(value >> 24), static_cast<char>(value >> 16), static_cast<char>(value >> 8),
            static_cast<char>(value)};
}

std::string LittleEndian16(uint16_t value)
{
    return {static_cast<char>(value & 0xFF), static_cast<char>(value >> 8)};
}

// A PNG's signature, its IHDR (8-bit RGB) and an empty IDAT: a header with no pixels.
std::string PngHeader(uint32_t width, uint32_t height)
{
    constexpr char kRgbColorType = 2;
    constexpr char kBitDepth = 8;
    std::string png("\x89PNG\r\n\x1a\n", 8);
    png += BigEndian32(13) + "IHDR" + BigEndian32(width) + BigEndian32(height);
    png += std::string{kBitDepth, kRgbColorType, '\0', '\0', '\0'};
    png += BigEndian32(0) + BigEndian32(0) + "IDAT" + BigEndian32(0);
    return png;
}

// A GIF's signature and its logical screen descriptor: a header with no frame.
std::string GifHeader(uint16_t width, uint16_t height)
{
    return std::string("GIF89a") + LittleEndian16(width) + LittleEndian16(height) + std::string(3, '\0');
}

std::string LittleEndian32(uint32_t value)
{
    return LittleEndian16(static_cast<uint16_t>(value)) + LittleEndian16(static_cast<uint16_t>(value >> 16));
}

std::span<const uint8_t> AsBytes(const std::string& bytes)
{
    return {reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()};
}

// A BMP file of 2 x 1 pixels at 24 bits, red then blue: what the clipboard's bitmap becomes.
std::string BmpFile()
{
    constexpr uint32_t kFileHeaderBytes = 14;
    constexpr uint32_t kInfoHeaderBytes = 40;
    // Blue, green, red for each pixel, the row padded to 8 bytes.
    const std::string row("\x00\x00\xFF\xFF\x00\x00\x00\x00", 8);
    const uint32_t offset = kFileHeaderBytes + kInfoHeaderBytes;
    std::string bmp = "BM" + LittleEndian32(offset + static_cast<uint32_t>(row.size())) + LittleEndian32(0) +
                      LittleEndian32(offset);
    bmp += LittleEndian32(kInfoHeaderBytes) + LittleEndian32(2) + LittleEndian32(1) + LittleEndian16(1) +
           LittleEndian16(24) + std::string(24, '\0');
    return bmp + row;
}

PromptFile TextFile(const std::string& name, std::size_t bytes)
{
    PromptFile file;
    file.Name = name;
    file.Kind = PromptFileKind::Text;
    file.Bytes = std::string(bytes, 'a');
    return file;
}

PromptFile ImageFile(const std::string& name, std::size_t bytes)
{
    PromptFile file = TextFile(name, bytes);
    file.Kind = PromptFileKind::Image;
    file.MediaType = "image/png";
    return file;
}
} // namespace

TEST_F(PromptFilesTests, AUtf8FileIsSentAsTextWithItsName)
{
    const PromptFileLoad load = Load(Write("notes.md", "Widen the north road.\n"));
    ASSERT_TRUE(load.File) << load.Refusal;
    EXPECT_EQ(load.File->Kind, PromptFileKind::Text);
    EXPECT_EQ(load.File->Name, "notes.md");
    EXPECT_EQ(load.File->Bytes, "Widen the north road.\n");
    EXPECT_TRUE(load.Refusal.empty());
}

TEST_F(PromptFilesTests, APngOrAGifIsSentAsAnImageWithItsExtentAndMediaType)
{
    const PromptFileLoad png = Load(Write("map.png", PngHeader(640, 480)));
    ASSERT_TRUE(png.File) << png.Refusal;
    EXPECT_EQ(png.File->Kind, PromptFileKind::Image);
    EXPECT_EQ(png.File->MediaType, "image/png");
    EXPECT_EQ(png.File->Width, 640u);
    EXPECT_EQ(png.File->Height, 480u);

    const PromptFileLoad gif = Load(Write("walk.gif", GifHeader(32, 16)));
    ASSERT_TRUE(gif.File) << gif.Refusal;
    EXPECT_EQ(gif.File->MediaType, "image/gif");
    EXPECT_EQ(gif.File->Width, 32u);
}

TEST_F(PromptFilesTests, AFileThatIsMissingOrEmptyIsRefusedByName)
{
    const PromptFileLoad missing = Load(m_Root / "gone.txt");
    EXPECT_FALSE(missing.File);
    EXPECT_NE(missing.Refusal.find("gone.txt could not be read"), std::string::npos) << missing.Refusal;

    const PromptFileLoad empty = Load(Write("empty.txt", ""));
    EXPECT_FALSE(empty.File);
    EXPECT_NE(empty.Refusal.find("empty.txt is empty"), std::string::npos) << empty.Refusal;
}

// The block names a file in the project by its path in the project, and any other file by its
// name alone: no path on disk reaches a provider.
TEST_F(PromptFilesTests, TheBlockNamesAProjectFileByItsProjectPathAndAnyOtherByItsNameAlone)
{
    std::filesystem::create_directories(m_Root / "Docs");
    const std::filesystem::path notes = Write("Docs/notes.md", "north road");
    const PromptFileLoad inProject = Load(notes);
    ASSERT_TRUE(inProject.File) << inProject.Refusal;
    EXPECT_EQ(inProject.File->BlockPath, "Docs/notes.md");

    const PromptFileLoad outside = PromptFiles::Load(notes, OtherProject());
    ASSERT_TRUE(outside.File) << outside.Refusal;
    EXPECT_EQ(outside.File->BlockPath, "notes.md");

    const std::vector<PromptFile> files = {*inProject.File, *outside.File};
    EXPECT_EQ(PromptFiles::Blocks(files), "<file name=\"notes.md\" path=\"Docs/notes.md\">\nnorth road\n</file>\n\n"
                                          "<file name=\"notes.md\" path=\"notes.md\">\nnorth road\n</file>");
}

// A folder in the project is a reference: its name and its path in the project, nothing it
// holds. A folder outside the project is refused: its name alone leads nowhere, and its path on
// disk is never sent.
TEST_F(PromptFilesTests, AFolderInTheProjectIsAReferenceByItsProjectPathAndOneOutsideIsRefused)
{
    std::filesystem::create_directories(m_Root / "Assets" / "Maps");
    Write("Assets/Maps/north.txt", "never read");
    const PromptFileLoad maps = Load(m_Root / "Assets" / "Maps");
    ASSERT_TRUE(maps.File) << maps.Refusal;
    EXPECT_EQ(maps.File->Kind, PromptFileKind::Folder);
    EXPECT_EQ(maps.File->Name, "Maps");
    EXPECT_EQ(maps.File->BlockPath, "Assets/Maps");
    EXPECT_TRUE(maps.File->Bytes.empty()) << "nothing in the folder is read";

    const PromptFileLoad project = Load(m_Root);
    ASSERT_TRUE(project.File) << project.Refusal;
    EXPECT_EQ(project.File->BlockPath, ".") << "the project's own folder";

    const PromptFileLoad outside = PromptFiles::Load(m_Root / "Assets" / "Maps", OtherProject());
    EXPECT_FALSE(outside.File);
    EXPECT_EQ(outside.Refusal, "Maps is a folder outside the project, so the assistant cannot look in it. Add the "
                               "files in it instead.");

    const std::vector<PromptFile> files = {*maps.File};
    EXPECT_EQ(PromptFiles::Blocks(files), "<folder name=\"Maps\" path=\"Assets/Maps\" />");
}

// A path into the project that spells the project's folder in another letter case is still in the
// project where the file system ignores case, and gets its path in the project.
TEST_F(PromptFilesTests, APathThatSpellsTheProjectInAnotherLetterCaseIsInTheProject)
{
#if defined(_WIN32)
    std::filesystem::create_directories(m_Root / "Assets" / "Maps");
    Write("Assets/Maps/north.txt", "north road");
    std::wstring otherCase = m_Root.wstring();
    for (wchar_t& character : otherCase)
        character = std::iswupper(character) ? std::towlower(character) : std::towupper(character);
    const std::filesystem::path root(otherCase);

    const PromptFileLoad folder = Load(root / "Assets" / "Maps");
    ASSERT_TRUE(folder.File) << folder.Refusal;
    EXPECT_EQ(folder.File->BlockPath, "Assets/Maps");
    const PromptFileLoad file = Load(root / "Assets" / "Maps" / "north.txt");
    ASSERT_TRUE(file.File) << file.Refusal;
    EXPECT_EQ(file.File->BlockPath, "Assets/Maps/north.txt");
#else
    GTEST_SKIP() << "The file systems of this platform tell letter cases apart, so the other spelling is another path";
#endif
}

// A project at the root of a drive, spelled in another letter case, holds every path on that drive.
TEST_F(PromptFilesTests, AProjectAtADriveRootInAnotherLetterCaseHoldsThePathsOnTheDrive)
{
#if defined(_WIN32)
    const std::filesystem::path notes = Write("notes.md", "north road");
    std::wstring drive = notes.root_name().wstring();
    for (wchar_t& character : drive)
        character = std::iswupper(character) ? std::towlower(character) : std::towupper(character);
    const std::filesystem::path driveRoot = std::filesystem::path(drive) / notes.root_directory();

    const PromptFileLoad file = PromptFiles::Load(notes, driveRoot);
    ASSERT_TRUE(file.File) << file.Refusal;
    EXPECT_EQ(file.File->BlockPath, PathToUtf8(notes.relative_path()));
#else
    GTEST_SKIP() << "A drive root with a letter exists only on Windows";
#endif
}

// A folder path that ends in a separator, as a typed path or a shell can give, names the folder.
TEST_F(PromptFilesTests, AFolderPathThatEndsInASeparatorNamesTheFolder)
{
    std::filesystem::create_directories(m_Root / "Assets" / "Maps");
    const PromptFileLoad maps = Load(m_Root / "Assets" / "Maps" / "");
    ASSERT_TRUE(maps.File) << maps.Refusal;
    EXPECT_EQ(maps.File->Name, "Maps");
    EXPECT_EQ(maps.File->BlockPath, "Assets/Maps");
}

// A folder reaches only a connection whose program reads the project's files itself. The refusal names
// who reads, and its fix names one folder or several as the prompt holds.
TEST(PromptFilesJoinTests, APromptWithAFolderIsSentOnlyOverAConnectionThatReadsTheProject)
{
    const bool codexReads = CodexSessionProvider("codex", {}).Capabilities().ReadsProjectFiles;
    const bool sessionReads = ClaudeSessionProvider("claude", {}).Capabilities().ReadsProjectFiles;
    EXPECT_TRUE(codexReads);
    EXPECT_FALSE(sessionReads);
    EXPECT_TRUE(PromptFiles::FoldersSendRefusal(0, sessionReads).empty()) << "a prompt without folders";
    EXPECT_TRUE(PromptFiles::FoldersSendRefusal(2, codexReads).empty());
    EXPECT_EQ(PromptFiles::FoldersSendRefusal(1, sessionReads),
              "This connection cannot read project files, so the assistant cannot open a folder. Remove the folder "
              "from the prompt, or choose Codex (Subscription).");
    EXPECT_EQ(PromptFiles::FoldersSendRefusal(2, sessionReads),
              "This connection cannot read project files, so the assistant cannot open a folder. Remove the "
              "folders from the prompt, or choose Codex (Subscription).");
}

// An image's tag follows the block's path rule, and its name and path are escaped as XML.
TEST_F(PromptFilesTests, TheImageTagNamesAProjectImageByItsProjectPathAndAnyOtherByItsNameAlone)
{
    std::filesystem::create_directories(m_Root / "Shots");
    const std::filesystem::path shot = Write("Shots/sun & sky.png", PngHeader(64, 48));
    const PromptFileLoad inProject = Load(shot);
    ASSERT_TRUE(inProject.File) << inProject.Refusal;
    EXPECT_EQ(PromptFiles::ImageTag(*inProject.File),
              "<image name=\"sun &amp; sky.png\" path=\"Shots/sun &amp; sky.png\" />");
    EXPECT_TRUE(inProject.File->InProject);

    const PromptFileLoad outside = PromptFiles::Load(shot, OtherProject());
    ASSERT_TRUE(outside.File) << outside.Refusal;
    EXPECT_EQ(PromptFiles::ImageTag(*outside.File), "<image name=\"sun &amp; sky.png\" path=\"sun &amp; sky.png\" />");
    EXPECT_FALSE(outside.File->InProject) << "a program in the project cannot open it by its name alone";

    // Some file systems allow a quote in a name: the quote cannot end the attribute.
    PromptFile quoted = ImageFile("say \"hi\".png", 4);
    quoted.BlockPath = "Shots/say \"hi\".png";
    EXPECT_EQ(PromptFiles::ImageTag(quoted),
              "<image name=\"say &quot;hi&quot;.png\" path=\"Shots/say &quot;hi&quot;.png\" />");
}

// A pasted image has no file: its tag names it and says where it came from, and gives no path.
TEST(PromptFilesClipboardTests, ThePastedImagesTagSaysItCameFromTheClipboardAndNamesNoPath)
{
    const std::string png = PngHeader(64, 48);
    const PromptFileLoad pasted = PromptFiles::FromClipboard("Pasted image 1.png", AsBytes(png));
    ASSERT_TRUE(pasted.File) << pasted.Refusal;
    EXPECT_EQ(PromptFiles::ImageTag(*pasted.File), "<image name=\"Pasted image 1.png\" source=\"clipboard\" />");

    PromptFile quoted = ImageFile("a \"b\" & c.png", 4);
    EXPECT_EQ(PromptFiles::ImageTag(quoted), "<image name=\"a &quot;b&quot; &amp; c.png\" source=\"clipboard\" />");
}

TEST(PromptFilesClipboardTests, ACopiedPngIsKeptAsItIsAndACopiedBitmapIsSentAsPng)
{
    const std::string png = PngHeader(640, 480);
    const PromptFileLoad copiedPng = PromptFiles::FromClipboard("Pasted image 1.png", AsBytes(png));
    ASSERT_TRUE(copiedPng.File) << copiedPng.Refusal;
    EXPECT_EQ(copiedPng.File->Kind, PromptFileKind::Image);
    EXPECT_EQ(copiedPng.File->Name, "Pasted image 1.png");
    EXPECT_TRUE(copiedPng.File->BlockPath.empty());
    EXPECT_EQ(copiedPng.File->MediaType, "image/png");
    EXPECT_EQ(copiedPng.File->Bytes, png);
    EXPECT_EQ(copiedPng.File->Width, 640u);
    EXPECT_EQ(copiedPng.File->Height, 480u);

    const std::string bmp = BmpFile();
    const PromptFileLoad copiedBitmap = PromptFiles::FromClipboard("Pasted image 2.png", AsBytes(bmp));
    ASSERT_TRUE(copiedBitmap.File) << copiedBitmap.Refusal;
    EXPECT_EQ(copiedBitmap.File->MediaType, "image/png") << "a bitmap is sent in a format the providers take";
    EXPECT_EQ(copiedBitmap.File->Width, 2u);
    EXPECT_EQ(copiedBitmap.File->Height, 1u);
    const Image::Image8 pixels =
        Image::Decode8(AsBytes(copiedBitmap.File->Bytes), "pasted", Image::DecodeChannels::Rgba);
    ASSERT_TRUE(pixels.Valid);
    EXPECT_EQ(pixels.Pixels, (std::vector<uint8_t>{255, 0, 0, 255, 0, 0, 255, 255})) << "red, then blue";
}

TEST(PromptFilesClipboardTests, AClipboardImageThatDoesNotReadOrPassesALimitIsRefusedWithTheFix)
{
    constexpr const char* kUnreadable =
        "The image on the clipboard could not be read. Save it as a PNG or JPEG file, then add it with +.";
    EXPECT_EQ(PromptFiles::FromClipboard("Pasted image 1.png", {}).Refusal, kUnreadable);
    const std::string notAnImage = "not an image";
    EXPECT_EQ(PromptFiles::FromClipboard("Pasted image 1.png", AsBytes(notAnImage)).Refusal, kUnreadable);

    // As for a picked image, the connection decides the Claude API's limits.
    std::string large = PngHeader(64, 64);
    large.resize(PromptFiles::kMaxImageBytes + 1, '\0');
    const PromptFileLoad overApiSize = PromptFiles::FromClipboard("Pasted image 1.png", AsBytes(large));
    ASSERT_TRUE(overApiSize.File) << overApiSize.Refusal;
    EXPECT_EQ(overApiSize.File->Bytes.size(), PromptFiles::kMaxImageBytes + 1);
    const std::string wide = PngHeader(PromptFiles::kMaxImageSide + 1, 16);
    const PromptFileLoad overApiSide = PromptFiles::FromClipboard("Pasted image 1.png", AsBytes(wide));
    ASSERT_TRUE(overApiSide.File) << overApiSide.Refusal;
    EXPECT_EQ(overApiSide.File->Width, PromptFiles::kMaxImageSide + 1);

    // A bitmap whose pixels pass the editor's held bound is not decoded.
    constexpr std::size_t kWidthOffset = 18;
    constexpr std::size_t kHeightOffset = 22;
    constexpr uint32_t kSide = 9000;
    std::string huge = BmpFile();
    huge.replace(kWidthOffset, 4, LittleEndian32(kSide));
    huge.replace(kHeightOffset, 4, LittleEndian32(kSide));
    const PromptFileLoad tooLarge = PromptFiles::FromClipboard("Pasted image 1.png", AsBytes(huge));
    EXPECT_FALSE(tooLarge.File);
    EXPECT_EQ(tooLarge.Refusal, "Pasted image 1.png is 9000 x 9000 pixels: decoded, it is larger than " +
                                    FormatByteSize(PromptFiles::kMaxHeldImageBytes) +
                                    ", the most image bytes the editor holds for one prompt. Copy a smaller part of "
                                    "the image, then paste it again.");
}

TEST_F(PromptFilesTests, AFileThatIsNeitherTextNorAnImageIsRefusedWithTheFormatsItCanBe)
{
    const PromptFileLoad binary = Load(Write("data.bin", std::string("ab\0cd", 5)));
    EXPECT_FALSE(binary.File);
    EXPECT_NE(binary.Refusal.find("data.bin is not a text file or a PNG, JPEG or GIF image"), std::string::npos)
        << binary.Refusal;

    // A large file that is not text names its kind, not the text limit.
    std::string large(PromptFiles::kMaxTextFileBytes * 2, 'a');
    large[1] = '\0';
    const PromptFileLoad largeBinary = Load(Write("archive.bin", large));
    EXPECT_NE(largeBinary.Refusal.find("is not a text file"), std::string::npos) << largeBinary.Refusal;
}

TEST_F(PromptFilesTests, AFileOverItsLimitIsRefusedWithTheLimitAndTheFix)
{
    // One byte over: the size rounds to the limit, so the sentence names the limit alone.
    const PromptFileLoad text = Load(Write("log.txt", std::string(PromptFiles::kMaxTextFileBytes + 1, 'a')));
    EXPECT_FALSE(text.File);
    EXPECT_EQ(text.Refusal, "log.txt is larger than 64 KB, the most a text file can be. Add the part you need as a "
                            "smaller file.");
}

// The Claude API's limits belong to the connection that sends an image as bytes, so an image over
// them is read like any other; the send decides (ImageRefusal).
TEST_F(PromptFilesTests, AnImageOverTheClaudeApisLimitsIsReadForTheConnectionToDecide)
{
    std::string image = PngHeader(64, 64);
    image.resize(PromptFiles::kMaxImageBytes + 1, '\0');
    const PromptFileLoad large = Load(Write("large.png", image));
    ASSERT_TRUE(large.File) << large.Refusal;
    EXPECT_EQ(large.File->Bytes.size(), PromptFiles::kMaxImageBytes + 1);

    const PromptFileLoad wide = Load(Write("wide.png", PngHeader(PromptFiles::kMaxImageSide + 1, 16)));
    ASSERT_TRUE(wide.File) << wide.Refusal;
    EXPECT_EQ(wide.File->Width, PromptFiles::kMaxImageSide + 1);
}

// The editor reads an image again just before a connection opens it itself: the file must still
// hold the bytes that were added, and a gone or changed file is named with the fix.
TEST_F(PromptFilesTests, AProjectImageThatChangedOrIsGoneSinceItWasAddedIsNamedWithTheFix)
{
    std::filesystem::create_directories(m_Root / "Shots");
    const std::filesystem::path shot = Write("Shots/shot.png", PngHeader(64, 48));
    const PromptFileLoad load = Load(shot);
    ASSERT_TRUE(load.File) << load.Refusal;
    EXPECT_TRUE(PromptFiles::ProjectImageRefusal(*load.File, m_Root).empty());

    std::string edited = PngHeader(64, 48);
    edited.back() = 'x';
    Write("Shots/shot.png", edited);
    EXPECT_EQ(PromptFiles::ProjectImageRefusal(*load.File, m_Root),
              "shot.png changed after it was added. Remove it and add it again, so that the prompt sends what the "
              "file holds now.")
        << "the same size with other bytes";
    Write("Shots/shot.png", PngHeader(64, 48) + "more");
    EXPECT_NE(PromptFiles::ProjectImageRefusal(*load.File, m_Root).find("shot.png changed after it was added"),
              std::string::npos);

    std::filesystem::remove(shot);
    EXPECT_EQ(PromptFiles::ProjectImageRefusal(*load.File, m_Root),
              "shot.png could not be read from the project. Check that Shots/shot.png exists and that you can open "
              "it, or remove it from the prompt, then send it again.");
}

// A screenshot is larger than the piece the check compares at a time: a change in its last byte
// is found too.
TEST_F(PromptFilesTests, AProjectImageThatChangedOnlyNearItsEndIsNamedWithTheFix)
{
    constexpr std::size_t kLargerThanAComparePiece = 1024 * 1024;
    std::string image = PngHeader(1920, 1080);
    image.resize(kLargerThanAComparePiece, 'p');
    const std::filesystem::path shot = Write("shot.png", image);
    const PromptFileLoad load = Load(shot);
    ASSERT_TRUE(load.File) << load.Refusal;
    ASSERT_TRUE(PromptFiles::ProjectImageRefusal(*load.File, m_Root).empty());

    image.back() = 'q';
    Write("shot.png", image);
    EXPECT_NE(PromptFiles::ProjectImageRefusal(*load.File, m_Root).find("shot.png changed after it was added"),
              std::string::npos);
}

TEST_F(PromptFilesTests, AnImageWhoseHeaderDoesNotReadIsRefused)
{
    // A PNG signature that is not followed by a header.
    const PromptFileLoad load = Load(Write("cut.png", std::string("\x89PNG\r\n\x1a\n", 8) + "text"));
    EXPECT_FALSE(load.File);
    EXPECT_NE(load.Refusal.find("cut.png could not be read as an image"), std::string::npos) << load.Refusal;
}

TEST_F(PromptFilesTests, APathThatIsNotValidTextIsRefusedWithoutAName)
{
#if defined(_WIN32)
    // A name with a UTF-16 high surrogate that no low surrogate follows.
    constexpr wchar_t kUnpairedHighSurrogate = 0xD800;
    const std::filesystem::path path = m_Root / (std::wstring(L"notes") + kUnpairedHighSurrogate + L".txt");
#else
    // A name with a UTF-8 continuation byte that no lead byte starts.
    constexpr char kLoneContinuationByte = static_cast<char>(0x80);
    const std::filesystem::path path = m_Root / (std::string("notes") + kLoneContinuationByte + ".txt");
#endif
    EXPECT_FALSE(PromptFiles::NameOf(path));
    EXPECT_FALSE(PromptFiles::NameOf(path / "inside.txt")) << "a folder above the file counts too";
    const PromptFileLoad load = Load(path);
    EXPECT_FALSE(load.File);
    EXPECT_NE(load.Refusal.find("its path is not valid text. Rename the file or the folder that holds it"), std::string::npos) << load.Refusal;
}

TEST(PromptFilesJoinTests, AFileThatWouldPassThePromptsTextOrMemoryBoundIsRefused)
{
    const std::size_t threeTextFiles = 3 * PromptFiles::kMaxTextFileBytes;
    EXPECT_TRUE(PromptFiles::JoinRefusal(threeTextFiles, TextFile("d.txt", PromptFiles::kMaxTextFileBytes)).empty());
    const std::string textRefusal =
        PromptFiles::JoinRefusal(threeTextFiles, TextFile("d.txt", PromptFiles::kMaxTextFileBytes + 1));
    EXPECT_EQ(textRefusal, "d.txt was not added: with it, the prompt's text files are larger than 256 KB, the most a "
                           "prompt holds. Remove one, then add it again.");

    // The images are held to the editor's memory bound alone, at its edge.
    constexpr std::size_t present = PromptFiles::kMaxHeldImageBytes - 1;
    EXPECT_TRUE(PromptFiles::JoinRefusal(present, ImageFile("map.png", 1)).empty());
    EXPECT_EQ(PromptFiles::JoinRefusal(present, ImageFile("5.png", 2)),
              "5.png was not added: with it, the prompt's images are larger than 256 MB, the most image bytes the "
              "editor holds for one prompt. Remove one, then add it again.");
}

TEST(PromptFilesJoinTests, AConnectionThatCannotSendImagesRefusesAPromptWithAnImage)
{
    const ProviderCapabilities codex = CodexSessionProvider("codex", {}).Capabilities();
    EXPECT_FALSE(codex.SendsImages);
    const std::vector<PromptFile> withImage = {TextFile("a.txt", 1), ImageFile("map.png", 1)};
    EXPECT_TRUE(PromptFiles::SendRefusal(std::vector<PromptFile>{TextFile("a.txt", 1)}, codex).empty())
        << "a prompt without images";
    EXPECT_EQ(PromptFiles::SendRefusal(withImage, codex),
              "This connection cannot send images. Remove the images from the prompt, or choose a Claude connection.");
}

// An image that goes as bytes is held to the Claude API's limits, each at its edge; an image of the
// project that Claude (Subscription) opens itself is held to none of them.
TEST(PromptFilesJoinTests, TheApisLimitsHoldForAnImageSentAsBytesAndNotForOneTheSessionOpens)
{
    const ProviderCapabilities api = {.SendsImages = true};
    const ProviderCapabilities session = ClaudeSessionProvider("claude", {}).Capabilities();
    ASSERT_TRUE(session.SendsImages);
    ASSERT_TRUE(session.OpensProjectImages);

    EXPECT_TRUE(PromptFiles::ImageRefusal(ImageFile("shot.png", PromptFiles::kMaxImageBytes), api).empty());
    // One byte over: the two sizes round to one figure, so the refusal gives them in bytes.
    PromptFile large = ImageFile("shot.png", PromptFiles::kMaxImageBytes + 1);
    EXPECT_EQ(PromptFiles::ImageRefusal(large, api),
              "shot.png is 7,500,001 bytes; the Claude API takes an image of at most 7,500,000 bytes, 10 MB once "
              "encoded. Save a smaller copy, then add it instead.");
    EXPECT_EQ(PromptFiles::ImageRefusal(large, session),
              "shot.png is 7,500,001 bytes; the Claude API takes an image of at most 7,500,000 bytes, 10 MB once "
              "encoded. Save a smaller copy, or save it in the project, where Claude (Subscription) opens it "
              "itself, then add it again.")
        << "an image from outside the project goes as bytes";
    EXPECT_EQ(PromptFiles::ImageRefusal(ImageFile("photo.png", 9'000'000), api),
              "photo.png is 9 MB; the Claude API takes an image of at most 7.5 MB, 10 MB once encoded. Save a "
              "smaller copy, then add it instead.")
        << "sizes that round apart keep the provider's units";
    large.InProject = true;
    EXPECT_TRUE(PromptFiles::ImageRefusal(large, session).empty());
    EXPECT_TRUE(PromptFiles::SendRefusal(std::vector<PromptFile>{large}, session).empty());
    EXPECT_NE(PromptFiles::ImageRefusal(large, api).find("or choose Claude (Subscription), which opens an image in the "
                                                         "project itself"),
              std::string::npos);

    PromptFile wide = ImageFile("wide.png", 1);
    wide.Width = PromptFiles::kMaxImageSide;
    wide.Height = PromptFiles::kMaxImageSide;
    EXPECT_TRUE(PromptFiles::ImageRefusal(wide, api).empty());
    wide.Height = PromptFiles::kMaxImageSide + 1;
    EXPECT_NE(PromptFiles::ImageRefusal(wide, api).find("wide.png is 8000 x 8001 pixels; the Claude API takes an "
                                                        "image of at most 8000 pixels on each side."),
              std::string::npos);
    EXPECT_EQ(PromptFiles::SendRefusal(std::vector<PromptFile>{TextFile("a.txt", 1), wide}, api),
              PromptFiles::ImageRefusal(wide, api));
}

TEST(PromptFilesJoinTests, TheBlocksHoldEachTextFileEscapedAndLeaveImagesOut)
{
    PromptFile notes = TextFile("say \"hi\".txt", 0);
    notes.BlockPath = "project/say \"hi\".txt";
    notes.Bytes = "if a < b && c > d";
    PromptFile second = TextFile("b.txt", 0);
    second.BlockPath = "project/b.txt";
    second.Bytes = "second\n";
    const std::vector<PromptFile> files = {notes, ImageFile("map.png", 4), second};

    const std::string blocks = PromptFiles::Blocks(files);
    EXPECT_EQ(blocks, "<file name=\"say &quot;hi&quot;.txt\" path=\"project/say &quot;hi&quot;.txt\">\n"
                      "if a &lt; b &amp;&amp; c &gt; d\n</file>\n\n"
                      "<file name=\"b.txt\" path=\"project/b.txt\">\nsecond\n</file>");
    EXPECT_TRUE(PromptFiles::Blocks(std::vector<PromptFile>{ImageFile("map.png", 4)}).empty());
}
