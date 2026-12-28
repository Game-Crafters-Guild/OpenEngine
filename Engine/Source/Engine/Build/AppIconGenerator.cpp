#include "Engine/Build/AppIconGenerator.h"

#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Core/Engine.h"
#include "FileSystem/SharedFileRead.h"
#include "Image/Decode.h"
#include "Image/Encode.h"
#include "Image/ImageHeader.h"
#include "Image/Resample.h"
#include "Logger/Logger.h"
#include "Core/ApplicationPaths.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace GameEngine {

namespace {

std::string ToLowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

struct RgbaImage
{
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;
};

static bool LoadRgbaImage(const fs::path& path, RgbaImage& out, std::string& error)
{
    ByteBuffer fileBytes;
    if (!ReadFileBytesShared(path, fileBytes))
    {
        error = "Failed to read icon image: " + PathToNativeUtf8(path);
        return false;
    }
    Image::Image8 decoded = Image::Decode8(fileBytes, PathToNativeUtf8(path), Image::DecodeChannels::Rgba);
    if (!decoded.Valid)
    {
        error = "Failed to decode icon image: " + PathToNativeUtf8(path);
        return false;
    }
    out.width = static_cast<int>(decoded.Width);
    out.height = static_cast<int>(decoded.Height);
    out.pixels = std::move(decoded.Pixels);
    return true;
}

// One square icon size, filtered in linear light with alpha weighting.
static bool ResampleIcon(const RgbaImage& source, int size, RgbaImage& out)
{
    out.width = size;
    out.height = size;
    out.pixels.resize(static_cast<size_t>(size) * static_cast<size_t>(size) * 4u);
    return Image::ResampleRgba8(source.pixels, static_cast<uint32_t>(source.width),
                                static_cast<uint32_t>(source.height), out.pixels, static_cast<uint32_t>(size),
                                static_cast<uint32_t>(size), Image::ResampleColorSpace::Srgb);
}

static bool WriteWindowsIco(const fs::path& icoPath, const RgbaImage& source, std::string& error)
{
    static constexpr int kSizes[] = {16, 32, 48, 256};
    std::vector<std::vector<uint8_t>> pngBlobs;
    pngBlobs.reserve(std::size(kSizes));

    for (const int size : kSizes)
    {
        RgbaImage resized;
        if (!ResampleIcon(source, size, resized))
        {
            error = "Failed to resample the ICO icon";
            return false;
        }
        std::vector<uint8_t> png = Image::EncodePng(resized.pixels, static_cast<uint32_t>(resized.width),
                                                    static_cast<uint32_t>(resized.height));
        if (png.empty())
        {
            error = "Failed to encode ICO PNG payload";
            return false;
        }
        pngBlobs.push_back(std::move(png));
    }

    std::ofstream out(icoPath, std::ios::binary);
    if (!out.is_open())
    {
        error = "Failed to write " + PathToNativeUtf8(icoPath);
        return false;
    }

    const uint16_t reserved = 0;
    const uint16_t type = 1;
    const uint16_t count = static_cast<uint16_t>(pngBlobs.size());
    out.write(reinterpret_cast<const char*>(&reserved), sizeof(reserved));
    out.write(reinterpret_cast<const char*>(&type), sizeof(type));
    out.write(reinterpret_cast<const char*>(&count), sizeof(count));

    const uint32_t headerSize = 6u + static_cast<uint32_t>(count) * 16u;
    uint32_t offset = headerSize;
    for (size_t i = 0; i < pngBlobs.size(); ++i)
    {
        const int size = kSizes[i];
        uint8_t width = size >= 256 ? 0 : static_cast<uint8_t>(size);
        uint8_t height = width;
        uint8_t colorCount = 0;
        uint8_t reservedByte = 0;
        uint16_t planes = 1;
        uint16_t bitCount = 32;
        const uint32_t bytesInRes = static_cast<uint32_t>(pngBlobs[i].size());
        out.write(reinterpret_cast<const char*>(&width), 1);
        out.write(reinterpret_cast<const char*>(&height), 1);
        out.write(reinterpret_cast<const char*>(&colorCount), 1);
        out.write(reinterpret_cast<const char*>(&reservedByte), 1);
        out.write(reinterpret_cast<const char*>(&planes), sizeof(planes));
        out.write(reinterpret_cast<const char*>(&bitCount), sizeof(bitCount));
        out.write(reinterpret_cast<const char*>(&bytesInRes), sizeof(bytesInRes));
        out.write(reinterpret_cast<const char*>(&offset), sizeof(offset));
        offset += bytesInRes;
    }
    for (const auto& blob : pngBlobs)
        out.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));

    return out.good();
}

static bool WriteWindowsResourceScript(const fs::path& rcPath)
{
    std::ofstream out(rcPath);
    if (!out.is_open())
        return false;
    out << "// Auto-generated by GameEngine build pipeline\n";
    out << "#include <windows.h>\n\n";
    out << "1 ICON \"AppIcon.ico\"\n";
    return out.good();
}

struct MacIconsetEntry
{
    const char* fileName;
    int pixelSize;
};

static bool WriteMacIconset(const fs::path& iconsetDir, const RgbaImage& source, std::string& error)
{
    static constexpr MacIconsetEntry kEntries[] = {
        {"icon_16x16.png", 16},
        {"icon_16x16@2x.png", 32},
        {"icon_32x32.png", 32},
        {"icon_32x32@2x.png", 64},
        {"icon_128x128.png", 128},
        {"icon_128x128@2x.png", 256},
        {"icon_256x256.png", 256},
        {"icon_256x256@2x.png", 512},
        {"icon_512x512.png", 512},
        {"icon_512x512@2x.png", 1024},
    };

    std::error_code ec;
    fs::create_directories(iconsetDir, ec);
    for (const MacIconsetEntry& entry : kEntries)
    {
        RgbaImage resized;
        if (!ResampleIcon(source, entry.pixelSize, resized) ||
            !Image::WritePngFile(iconsetDir / entry.fileName, resized.pixels, static_cast<uint32_t>(resized.width),
                                 static_cast<uint32_t>(resized.height)))
        {
            error = "Failed to write macOS iconset PNG";
            return false;
        }
    }
    return true;
}

static bool ConvertIconsetToIcns([[maybe_unused]] const fs::path& iconsetDir, const fs::path& icnsPath, std::vector<std::string>& warnings,
                                 std::string& error)
{
    std::error_code ec;
    if (fs::exists(icnsPath, ec))
        fs::remove(icnsPath, ec);

#if defined(__APPLE__)
    const ShellProcessResult iconResult = RunProcessCaptured(
        "iconutil", {"-c", "icns", iconsetDir.string(), "-o", icnsPath.string()});
    if (iconResult.exitCode != 0)
    {
        error = "iconutil failed (exit " + std::to_string(iconResult.exitCode) + "): " + iconResult.output;
        return false;
    }
    return fs::exists(icnsPath, ec);
#else
    (void)warnings;
    error = "macOS .icns generation requires building on macOS (iconutil not available)";
    return false;
#endif
}

static bool WriteLinuxIconTree(const fs::path& linuxRoot, const std::string& iconName, const RgbaImage& source,
                               std::string& error)
{
    static constexpr int kSizes[] = {16, 32, 48, 64, 128, 256, 512};
    for (const int size : kSizes)
    {
        RgbaImage resized;
        if (!ResampleIcon(source, size, resized))
        {
            error = "Failed to resample a Linux icon";
            return false;
        }
        const fs::path pngPath =
            linuxRoot / ("hicolor/" + std::to_string(size) + "x" + std::to_string(size) + "/apps/" + iconName + ".png");
        std::error_code ec;
        fs::create_directories(pngPath.parent_path(), ec);
        if (!Image::WritePngFile(pngPath, resized.pixels, static_cast<uint32_t>(resized.width),
                                 static_cast<uint32_t>(resized.height)))
        {
            error = "Failed to write Linux icon PNG";
            return false;
        }
    }
    return true;
}

static std::string BuildCmakeIconSection()
{
    return R"(set(_GE_ICON_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/icons")
if(WIN32 AND EXISTS "${_GE_ICON_ROOT}/Windows/AppIcon.rc")
    target_sources(Player PRIVATE "${_GE_ICON_ROOT}/Windows/AppIcon.rc")
endif()
if(APPLE AND EXISTS "${_GE_ICON_ROOT}/Mac/AppIcon.icns")
    set_target_properties(Player PROPERTIES MACOSX_BUNDLE_ICON_FILE AppIcon.icns)
    set(_GE_PLAYER_ICNS "${_GE_ICON_ROOT}/Mac/AppIcon.icns")
    target_sources(Player PRIVATE "${_GE_PLAYER_ICNS}")
    set_source_files_properties("${_GE_PLAYER_ICNS}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
endif()
)";
}

enum class IconBundleKind
{
    Windows,
    Mac,
    Linux
};

static IconBundleKind IconKindForPlatform(const std::string& platformName)
{
    const std::string plat = ToLowerAscii(platformName);
    if (plat == "windows")
        return IconBundleKind::Windows;
    if (plat == "mac")
        return IconBundleKind::Mac;
    return IconBundleKind::Linux;
}

static constexpr int kMinDefaultIconDimensionPx = 128;

static int MaxIconDimension(const fs::path& imagePath)
{
    const Image::ImageHeader header = Image::ReadImageHeader(imagePath);
    if (!header.Valid || !header.WithinDecoderLimits)
        return 0;
    return static_cast<int>(std::max(header.Width, header.Height));
}

static bool IconMeetsPreviewQuality(const fs::path& imagePath)
{
    return MaxIconDimension(imagePath) >= kMinDefaultIconDimensionPx;
}

#if defined(__APPLE__)
static fs::path ExportMacIcnsToCachedPng(const fs::path& icnsPath)
{
    std::error_code ec;
    if (!fs::is_regular_file(icnsPath, ec))
        return {};

    static fs::path s_CachedPath;
    static fs::file_time_type s_SourceWriteTime{};

    const fs::file_time_type sourceTime = fs::last_write_time(icnsPath, ec);
    if (!s_CachedPath.empty() && fs::is_regular_file(s_CachedPath, ec) && s_SourceWriteTime == sourceTime)
        return s_CachedPath;

    const fs::path outPath = fs::temp_directory_path() / "GameEngineEditorAppIconPreview.png";
    const ShellProcessResult sipsResult = RunProcessCaptured(
        "sips", {"-s", "format", "png", icnsPath.string(), "-z", "512", "512", "--out", outPath.string()});
    if (sipsResult.exitCode != 0 || !fs::is_regular_file(outPath, ec))
        return {};

    s_CachedPath = outPath;
    s_SourceWriteTime = sourceTime;
    return outPath;
}
#endif // __APPLE__

} // namespace

fs::path ResolveDefaultEditorApplicationIconPath(const fs::path& editorSdkPath, const fs::path& runtimeDepsPath)
{
    std::error_code ec;
    const auto tryFile = [&](const fs::path& path) -> fs::path {
        if (!path.empty() && fs::is_regular_file(path, ec))
            return path;
        return {};
    };

    fs::path sdkRoot = editorSdkPath;
    fs::path runtimeRoot = runtimeDepsPath;
    if (sdkRoot.empty() || runtimeRoot.empty())
    {
        const fs::path exeDir = ApplicationPaths::GetExecutableDirectory();
        if (sdkRoot.empty())
            sdkRoot = exeDir / "SDK";
        if (runtimeRoot.empty())
            runtimeRoot = exeDir;
    }

    const auto useIfQuality = [&](const fs::path& path) -> fs::path {
        const fs::path file = tryFile(path);
        if (!file.empty() && IconMeetsPreviewQuality(file))
            return file;
        return {};
    };

    if (auto icon = useIfQuality(sdkRoot / "AppIcon.png"); !icon.empty())
        return icon;
    if (auto icon = useIfQuality(runtimeRoot / "AppIcon.png"); !icon.empty())
        return icon;

#if defined(__APPLE__)
    const fs::path bundleIcns = runtimeRoot / ".." / "Resources" / "AppIcon.icns";
    if (auto png = ExportMacIcnsToCachedPng(bundleIcns); !png.empty())
        return png;
#endif

    if (auto icon = tryFile(sdkRoot / "AppIcon.png"); !icon.empty())
        return icon;
    if (auto icon = tryFile(runtimeRoot / "AppIcon.png"); !icon.empty())
        return icon;

    return {};
}

fs::path ResolveApplicationIconSourcePath(const BuildSettings& settings)
{
    std::error_code ec;

    if (const std::optional<fs::path> authored = PathFromUtf8IfValid(settings.applicationIconPath);
        authored && !authored->empty())
    {
        const fs::path& candidate = *authored;
        if (candidate.is_absolute() && fs::is_regular_file(candidate, ec))
            return candidate;

        if (!settings.projectRoot.empty())
        {
            const fs::path fromProject = settings.projectRoot / candidate;
            if (fs::is_regular_file(fromProject, ec))
                return fromProject;
        }

        if (EngineCore::GetInstance().IsInitialized())
        {
            const fs::path fromAssets = EngineCore::GetInstance().GetResolvedAssetRoot() / candidate;
            if (fs::is_regular_file(fromAssets, ec))
                return fromAssets;
        }
    }

    return ResolveDefaultEditorApplicationIconPath(settings.editorSDKPath, settings.runtimeDepsPath);
}

AppIconGenerationResult GenerateApplicationIcons(const BuildSettings& settings, const fs::path& playerProjectDir)
{
    AppIconGenerationResult result;
    result.cmakeIconSection = "# No application icon configured\n";

    const fs::path sourcePath = ResolveApplicationIconSourcePath(settings);
    if (sourcePath.empty())
        return result;

    RgbaImage source{};
    if (!LoadRgbaImage(sourcePath, source, result.error))
    {
        result.success = false;
        return result;
    }

    const IconBundleKind kind = IconKindForPlatform(settings.platformName);
    const fs::path iconsRoot = playerProjectDir / "icons";
    std::error_code ec;

    switch (kind)
    {
        case IconBundleKind::Windows:
        {
            const fs::path winDir = iconsRoot / "Windows";
            fs::create_directories(winDir, ec);
            if (!WriteWindowsIco(winDir / "AppIcon.ico", source, result.error))
                return result;
            if (!WriteWindowsResourceScript(winDir / "AppIcon.rc"))
            {
                result.error = "Failed to write AppIcon.rc";
                return result;
            }
            break;
        }
        case IconBundleKind::Mac:
        {
            const fs::path macDir = iconsRoot / "Mac";
            const fs::path iconsetDir = macDir / "AppIcon.iconset";
            if (!WriteMacIconset(iconsetDir, source, result.error))
                return result;
            std::string icnsError;
            if (!ConvertIconsetToIcns(iconsetDir, macDir / "AppIcon.icns", result.warnings, icnsError))
            {
                result.warnings.push_back(icnsError);
                result.warnings.push_back(
                    "macOS .icns was not embedded; build the Mac target on macOS or copy AppIcon.icns manually.");
            }
            break;
        }
        case IconBundleKind::Linux:
        {
            std::string safeName = settings.playerConfig.gameName;
            for (char& c : safeName)
            {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_')
                    c = '_';
            }
            if (safeName.empty())
                safeName = "player";
            const fs::path linuxDir = iconsRoot / "Linux";
            if (!WriteLinuxIconTree(linuxDir, ToLowerAscii(safeName), source, result.error))
                return result;
            break;
        }
    }

    result.cmakeIconSection = BuildCmakeIconSection();
    result.success = true;
    Logger::Log::Info("Build: Generated application icons for platform '{}' from '{}'",
                      settings.platformName, PathToNativeUtf8(sourcePath));
    return result;
}

bool PackageLinuxIconsToStaging(const BuildSettings& settings, const fs::path& stagingDir)
{
    const IconBundleKind kind = IconKindForPlatform(settings.platformName);
    if (kind != IconBundleKind::Linux)
        return true;

    const fs::path linuxIcons = settings.projectRoot / ".Build" / "Player" / "icons" / "Linux" / "hicolor";
    std::error_code ec;
    if (!fs::is_directory(linuxIcons, ec))
        return true;

    const fs::path dstRoot = stagingDir / "share" / "icons";
    for (const auto& entry : fs::recursive_directory_iterator(linuxIcons, ec))
    {
        if (!entry.is_regular_file())
            continue;
        const fs::path rel = fs::relative(entry.path(), linuxIcons, ec);
        const fs::path dst = dstRoot / rel;
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(entry.path(), dst, fs::copy_options::overwrite_existing, ec);
    }
    Logger::Log::Info("Build: Packaged Linux application icons into staging");
    return true;
}

} // namespace GameEngine
