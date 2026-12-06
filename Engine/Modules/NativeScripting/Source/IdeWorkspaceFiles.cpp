#include "IdeWorkspaceFiles.h" // ReadEnvBatchEdits

#include "FileSystem/FileSystem.h"       // ReplaceFileContents, RemoveOrphanedTemporarySiblingsOf
#include "FileSystem/SharedFileRead.h" // ReadFileTextShared
#include "Logger/Logger.h"
#include "NativeScripting/BuildCacheRecord.h" // ToHexDigest
#include "NativeScripting/CMakeInvoker.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cstdlib>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#include <windows.h> // GetEnvironmentVariableW
#endif

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
constexpr const char* kPresetsFileName = "CMakeUserPresets.json";
constexpr const char* kPresetName = "editor";
// CMake 3.21 reads presets of this version.
constexpr int kPresetsVersion = 3;

// A preset expands "$" macros in its strings; "${dollar}" is the literal character.
std::string PresetText(std::string text)
{
    return ReplaceAll(std::move(text), "$", "${dollar}");
}

std::string PresetPath(const std::filesystem::path& path)
{
    return PresetText(PathToUtf8(path));
}

// The editor's marker: the presets format keeps the data of a tool in its `vendor` object.
constexpr const char* kMarkerVendor = "openengine.dev/editor";
constexpr const char* kMarkerKey = "generatedBy";
constexpr const char* kMarkerText = "The editor writes this file. A file without this entry is never replaced.";

// The hash that the record holds, or empty when there is no record.
std::string ReadRecord(const std::filesystem::path& record)
{
    std::string text;
    return ReadFileTextShared(record, text) ? text : std::string{};
}

// True when `text` is presets JSON whose vendor object holds the editor's marker.
bool CarriesEditorMarker(const std::string& text)
{
    const nlohmann::json presets = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (!presets.is_object())
        return false;
    const auto vendor = presets.find("vendor");
    if (vendor == presets.end() || !vendor->is_object())
        return false;
    const auto editor = vendor->find(kMarkerVendor);
    if (editor == vendor->end() || !editor->is_object())
        return false;
    const auto marker = editor->find(kMarkerKey);
    return marker != editor->end() && marker->is_string() && marker->get<std::string>() == kMarkerText;
}

// The whole new text arrives at once (a new file moved over the old one), so a crash leaves the old
// bytes or the new ones. A temporary file that a dead writer left beside the target goes first.
bool WriteWholeFile(const std::filesystem::path& file, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    FileSystem::RemoveOrphanedTemporarySiblingsOf(file);
    return FileSystem::ReplaceFileContents(file, text);
}

// The message of a failed write of `file`, with the fix.
std::string WriteFailure(const std::filesystem::path& file)
{
    return "cannot write " + PathToUtf8(file) + ". Give the editor access to the project folder, then open the "
           "project again.";
}
} // namespace

std::string IdeWorkspaceFiles::BuildPresetsContent(const NativeBuildConfig& config)
{
    nlohmann::ordered_json cacheVariables;
    cacheVariables["CMAKE_BUILD_TYPE"] = config.Config;
    cacheVariables["CMAKE_MAKE_PROGRAM"] = PresetPath(config.BuildLockTool);
    cacheVariables[kNinjaCacheVariable] = PresetPath(config.NinjaExe);
    cacheVariables[kActiveDirCacheVariable] = PresetPath(EffectiveActiveDir(config));
    if (!config.SdkRoot.empty())
        cacheVariables["GAMEENGINE_SDK_DIR"] = PresetPath(config.SdkRoot);

    nlohmann::ordered_json configure;
    configure["name"] = kPresetName;
    configure["displayName"] = "Editor build (" + config.Config + ")";
    configure["description"] = "The build tree of the editor. The running editor loads what this preset builds.";
    configure["generator"] = "Ninja";
    configure["binaryDir"] = PresetPath(CMakeInvoker::BuildTreeDir(config));
    configure["cacheVariables"] = std::move(cacheVariables);
    if (const std::vector<Platform::EnvironmentEdit> edits = ReadEnvBatchEdits(config.MsvcEnvBatch); !edits.empty())
    {
        nlohmann::ordered_json variables = nlohmann::ordered_json::object();
        for (const Platform::EnvironmentEdit& edit : edits)
            variables[edit.Name] = PresetText(*edit.Value);
        configure["environment"] = std::move(variables);
    }

    nlohmann::ordered_json build;
    build["name"] = kPresetName;
    build["displayName"] = "Editor build (" + config.Config + ")";
    build["configurePreset"] = kPresetName;

    nlohmann::ordered_json presets;
    presets["version"] = kPresetsVersion;
    presets["vendor"][kMarkerVendor] = {{kMarkerKey, kMarkerText}};
    presets["configurePresets"] = nlohmann::ordered_json::array({std::move(configure)});
    presets["buildPresets"] = nlohmann::ordered_json::array({std::move(build)});
    return presets.dump(2) + "\n";
}

bool IdeWorkspaceFiles::WritePresets(const NativeBuildConfig& config, std::string& outError)
{
    const std::filesystem::path projectDir = EffectiveProjectDir(config);
    const std::filesystem::path presetsFile = projectDir / kPresetsFileName;
    const std::filesystem::path writtenRecord =
        projectDir / ".Cache" / "NativeScripts" / (std::string(kPresetsFileName) + ".written");
    const std::string content = BuildPresetsContent(config);
    const std::string contentHash = ToHexDigest(Hashing::Fnv1a64(content));

    std::error_code ec;
    const bool presetsExist = std::filesystem::exists(presetsFile, ec);
    if (ec)
    {
        outError = "cannot tell whether " + PathToUtf8(presetsFile) + " exists (" + ec.message() +
                   "). Give the editor access to the project folder, then open the project again.";
        return false;
    }
    if (presetsExist)
    {
        std::string existing;
        if (!ReadFileTextShared(presetsFile, existing))
        {
            outError = "cannot read " + PathToUtf8(presetsFile) +
                       ". Close the program that holds the file, or give the editor access to it, then open the "
                       "project again.";
            return false;
        }
        // The marker comes first: a file without it is a user's, and the editor never replaces it.
        if (!CarriesEditorMarker(existing))
        {
            outError = PathToUtf8(presetsFile) + " is a file that the editor did not write, so the editor does not "
                       "replace it, and a build in an IDE stops at the configure check of the generated project. Move "
                       "that file to another folder to get the presets of the editor's build.";
            return false;
        }
        if (existing == content)
        {
            // A cut write can leave the new file with the old record: the record follows the file.
            if (ReadRecord(writtenRecord) == contentHash)
                return true;
            if (WriteWholeFile(writtenRecord, contentHash))
                return true;
            outError = WriteFailure(writtenRecord);
            return false;
        }
        if (ReadRecord(writtenRecord) != ToHexDigest(Hashing::Fnv1a64(existing)))
        {
            Logger::Log::Warning("[NativeScripting] {} is not the file that the editor wrote, so the editor keeps "
                                 "it. Build in an IDE can then build a tree that the editor does not load. Delete the "
                                 "file to get the presets of the editor's build again.",
                                 PathToUtf8(presetsFile));
            return true;
        }
    }
    if (!WriteWholeFile(presetsFile, content))
    {
        outError = WriteFailure(presetsFile);
        return false;
    }
    if (!WriteWholeFile(writtenRecord, contentHash))
    {
        outError = WriteFailure(writtenRecord);
        return false;
    }
    Logger::Log::Info("[NativeScripting] wrote the IDE presets of the editor's build: {}", PathToUtf8(presetsFile));
    return true;
}

namespace
{
// UTF-16 `units` as UTF-8, through the standard library's conversion as in Types/PathUtils.h. Half of a surrogate
// pair is an error, because that conversion throws for one.
std::optional<std::string> Utf16ToUtf8(const std::u16string& units, std::string& outError)
{
    if (const std::size_t at = FindUnpairedSurrogate(std::u16string_view(units)); at != units.size())
    {
        outError = "UTF-16 unit " + std::to_string(at) + " is half of a surrogate pair without its other half";
        return std::nullopt;
    }
    const std::u8string utf8 = std::filesystem::path(units).u8string();
    return std::string(utf8.begin(), utf8.end());
}

// This process's value of `name` as UTF-8, or nothing when it is not set. Windows reads it wide: std::getenv gives
// the bytes of the ANSI code page there.
std::optional<std::string> InheritedValue(const std::string& name)
{
#if defined(_WIN32)
    const std::wstring wideName = PathFromUtf8(name).native();
    std::wstring value(::GetEnvironmentVariableW(wideName.c_str(), nullptr, 0), L'\0');
    if (value.empty())
        return std::nullopt;
    const DWORD written = ::GetEnvironmentVariableW(wideName.c_str(), value.data(), static_cast<DWORD>(value.size()));
    if (written >= value.size())
        return std::nullopt;
    value.resize(written);
    std::string error;
    return Utf16ToUtf8(std::u16string(value.begin(), value.end()), error);
#else
    const char* value = std::getenv(name.c_str());
    return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
#endif
}

// UTF-16LE `bytes` as UTF-8 text. Nullopt with `outError` for an odd count of bytes or half of a surrogate pair.
std::optional<std::string> Utf16LeToUtf8(std::string_view bytes, std::string& outError)
{
    if (bytes.size() % 2 != 0)
    {
        outError = "an odd count of bytes (" + std::to_string(bytes.size()) + ") is not UTF-16LE text";
        return std::nullopt;
    }
    std::u16string units(bytes.size() / 2, u'\0');
    for (std::size_t unit = 0; unit < units.size(); ++unit)
    {
        const auto low = static_cast<unsigned char>(bytes[2 * unit]);
        const auto high = static_cast<unsigned char>(bytes[2 * unit + 1]);
        units[unit] = static_cast<char16_t>(low | (high << 8));
    }
    return Utf16ToUtf8(units, outError);
}

// The probe's output after the line of kProbeStartWord, as UTF-8. The search is over the bytes, so code-page text in
// front of that line is dropped at an odd or an even count of bytes. Nullopt with `outError` when there is no such
// line or the bytes from it on are not UTF-16LE text.
std::optional<std::string> EnvironmentAfterStartLine(std::string_view probeOutput, std::string& outError)
{
    std::string startWord;
    for (const char letter : kProbeStartWord)
        startWord.append({letter, '\0'}); // UTF-16LE of an ASCII word
    const std::size_t start = probeOutput.find(startWord);
    if (start == std::string_view::npos)
    {
        outError = "the probe printed no start line (" + std::string(kProbeStartWord) + ") before the environment";
        return std::nullopt;
    }
    std::optional<std::string> text = Utf16LeToUtf8(probeOutput.substr(start), outError);
    if (!text)
        return std::nullopt;
    const std::size_t lineEnd = text->find('\n');
    text->erase(0, lineEnd == std::string::npos ? text->size() : lineEnd + 1);
    return text;
}
} // namespace

std::optional<std::string> CompilerEnvironmentBatch(std::string_view probeOutput, std::string& outError)
{
    const std::optional<std::string> text = EnvironmentAfterStartLine(probeOutput, outError);
    if (!text)
        return std::nullopt;
    std::string batch = "@echo off\n";
    bool includeHasUcrt = false;
    bool libPresent = false;
    for (std::string_view line : Split(*text, '\n'))
    {
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        const std::size_t equals = line.find('=');
        if (equals == std::string_view::npos || equals == 0)
            continue;
        const std::string_view name = line.substr(0, equals);
        const std::string_view value = line.substr(equals + 1);
        if (value.find('"') != std::string_view::npos)
            continue; // one `set "NAME=value"` line cannot hold a quote in the value
        if (EqualsIgnoreCase(name, "INCLUDE") && ContainsIgnoreCase(value, "ucrt"))
            includeHasUcrt = true;
        else if (EqualsIgnoreCase(name, "LIB") && !value.empty())
            libPresent = true;
        batch.append("set \"").append(name).append("=").append(value).append("\"\n");
    }
    if (!includeHasUcrt || !libPresent)
    {
        outError = "the compiler environment has no UCRT folder in INCLUDE or no LIB: the vcvars run was partial";
        return std::nullopt;
    }
    return batch;
}

std::vector<Platform::EnvironmentEdit> ReadEnvBatchEdits(const std::filesystem::path& envBatch)
{
    std::vector<Platform::EnvironmentEdit> edits;
    std::string text;
    if (envBatch.empty() || !ReadFileTextShared(envBatch, text))
        return edits;
    if (!IsValidUtf8(text))
    {
        Logger::Log::Error("[NativeScripting] the compiler environment file {} is not UTF-8, so the build does not use "
                           "it. Start the editor again: it captures the compiler environment again.",
                           PathToUtf8(envBatch));
        return edits;
    }
    constexpr std::string_view kPrefix = "set \"";
    for (std::string_view line : Split(text, '\n'))
    {
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.size() <= kPrefix.size() + 1 || !line.starts_with(kPrefix) || !line.ends_with('"'))
            continue;
        const std::string_view assignment = line.substr(kPrefix.size(), line.size() - kPrefix.size() - 1);
        const std::size_t equals = assignment.find('=');
        if (equals == std::string_view::npos || equals == 0)
            continue;
        std::string name(assignment.substr(0, equals));
        std::string value(assignment.substr(equals + 1));
        if (InheritedValue(name) == value)
            continue;
        edits.push_back({std::move(name), std::move(value)});
    }
    return edits;
}

} // namespace NativeScripting
} // namespace GameEngine
