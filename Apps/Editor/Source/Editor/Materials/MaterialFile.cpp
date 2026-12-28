#include "Editor/Materials/MaterialFile.h"
#include "MaterialFileReadQueueForTests.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/MaterialXImport.h"
#include "Core/Engine.h"
#include "Editor/Entities/EntityMaterialTextureAssign.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/TaskTypes.h"
#include "Logger/Logger.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Serialization/JsonRead.h"
#include "Serialization/JsonTextEdit.h"
#include "Types/ByteBuffer.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <format>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace GameEngine::Editor::MaterialRows
{

namespace
{

using Json = nlohmann::json;
constexpr const char* kPropertiesKey = "properties";
constexpr const char* kTexturesKey = "textures";
constexpr const char* kTextureGuidKey = "guid";
constexpr const char* kTexturePathKey = "path";

// One member that the edit sets (Value holds its save-form value) or erases (no Value), in the
// object that `Path` names from the root.
struct MemberEdit
{
    std::vector<std::string> Path;
    std::string Key;
    std::optional<Json> Value;
};

// A value as one line of JSON text. Every float of a material is a float32, so a number is written
// with the shortest text that reads back to the same float, with a point so that it reads as a float.
std::string ValueText(const Json& value)
{
    switch (value.type())
    {
    case Json::value_t::boolean:
        return value.get<bool>() ? "true" : "false";
    case Json::value_t::number_integer:
        return std::to_string(value.get<std::int64_t>());
    case Json::value_t::number_unsigned:
        return std::to_string(value.get<std::uint64_t>());
    case Json::value_t::number_float:
    {
        const double number = value.get<double>();
        if (!std::isfinite(number))
            return "null";
        std::string text = FormatFloat(static_cast<float>(number));
        if (text.find_first_of(".eE") == std::string::npos)
            text += ".0";
        return text;
    }
    case Json::value_t::string:
        return Serialization::JsonStringLiteral(value.get_ref<const std::string&>());
    case Json::value_t::array:
    {
        std::vector<std::string> elements;
        for (const Json& element : value)
            elements.push_back(ValueText(element));
        return "[" + Join(elements, ", ") + "]";
    }
    case Json::value_t::object:
    {
        std::vector<std::string> members;
        for (const auto& member : value.items())
            members.push_back(Serialization::JsonStringLiteral(member.key()) + ": " + ValueText(member.value()));
        return "{" + Join(members, ", ") + "}";
    }
    default:
        return "null";
    }
}

// True when the load gives `key` the edited value with the key absent from the file: the load fills
// the StandardPBR defaults, so writing such a key adds a line that changes nothing.
bool LoadFillsSameValue(const MaterialDocument& edited, const std::string& key)
{
    if (edited.lightingModel != Rendering::LightingModel::kStandardPBRName)
        return false;
    const auto value = edited.properties.find(key);
    if (value == edited.properties.end())
        return false;
    MaterialDocument filled = edited;
    filled.properties.erase(key);
    filled.FillMissingStandardPBRDefaults();
    const auto fill = filled.properties.find(key);
    return fill != filled.properties.end() && fill->second == value->second;
}

// The member `key` of the object that `path` names in the file, or null when the file does not hold it.
const Json* FileMember(const Json& file, const std::vector<std::string>& path, const std::string& key)
{
    const Json* object = &file;
    for (const std::string& step : path)
    {
        const auto found = object->find(step);
        if (found == object->end())
            return nullptr;
        object = &*found;
    }
    const auto found = object->find(key);
    return found == object->end() ? nullptr : &*found;
}

// The edits that turn `loaded` into `edited`, member by member. An object that both hold and the
// file holds as an object, or not at all, is compared key by key, so its other keys stay untouched.
void CollectEdits(const Json& file, const Json& loaded, const Json& edited, std::vector<std::string>& path,
                  const MaterialDocument& editedDocument, std::vector<MemberEdit>& out)
{
    for (const auto& member : edited.items())
    {
        const std::string& key = member.key();
        const Json& value = member.value();
        const auto before = loaded.find(key);
        if (before != loaded.end() && *before == value)
            continue;
        const Json* fileMember = FileMember(file, path, key);
        if (before != loaded.end() && before->is_object() && value.is_object() &&
            (!fileMember || fileMember->is_object()))
        {
            path.push_back(key);
            CollectEdits(file, *before, value, path, editedDocument, out);
            path.pop_back();
            continue;
        }
        if (!fileMember && path.size() == 1 && path[0] == kPropertiesKey && LoadFillsSameValue(editedDocument, key))
            continue;
        out.push_back({path, key, std::optional<Json>(std::in_place, value)});
    }
    for (const auto& member : loaded.items())
        if (!edited.contains(member.key()))
            out.push_back({path, member.key(), std::nullopt});
}

// Takes from `loaded` each GUID that the load found for a path and that the file does not hold, so the edits write
// it beside the path. When the file holds another path by now, the GUID is not that path's, and it stays out.
void TakeFoundTextureGuids(const Json& file, Json& loaded)
{
    const auto textures = loaded.find(kTexturesKey);
    if (textures == loaded.end())
        return;
    for (auto& [slot, value] : textures->items())
    {
        const Json* inFile = FileMember(file, {kTexturesKey}, slot);
        const auto path = value.is_object() ? value.find(kTexturePathKey) : value.end();
        if (!inFile || path == value.end() || !value.contains(kTextureGuidKey))
            continue;
        if (*inFile == *path)
            value = Json(*path); // the file holds the bare path: an edit writes the whole member
        else if (inFile->is_object() && inFile->value(kTextureGuidKey, Json("")) == "" &&
                 inFile->value(kTexturePathKey, Json()) == *path)
            value.erase(kTextureGuidKey);
    }
}

// The material as the editor writes it, with the path companions of its texture slots filled.
Json SaveForm(const MaterialDocument& document)
{
    MaterialDocument enriched = document;
    BackfillMaterialTexturePaths(enriched);
    return SerializeMaterialDocument(enriched);
}

// The material that `text` loads as, or nothing when the loader refuses the text. The scratch asset
// has the path of the asset, so a file without "materialName" loads with its name.
std::optional<MaterialDocument> LoadText(std::string_view text, const MaterialAsset& asset)
{
    MaterialAsset scratch(GUID::Null(), asset.GetPath());
    if (!scratch.LoadFromData(std::span(reinterpret_cast<const uint8*>(text.data()), text.size())))
        return std::nullopt;
    return scratch.GetDocument();
}

// The save form of the material that `text` loads as, or nothing when the loader refuses the text.
std::optional<Json> LoadedSaveForm(std::string_view text, const MaterialAsset& asset)
{
    const std::optional<MaterialDocument> document = LoadText(text, asset);
    if (!document)
        return std::nullopt;
    return SaveForm(*document);
}

constexpr std::string_view kCannotRead =
    "the file could not be read. Check that it exists, that it can be read, and that no other program holds it, "
    "then make the edit again";
// A read the engine cannot do: it has no file read queue, or its file reads stopped. Both happen only while the
// Editor starts or closes, so there is nothing on disk for the user to check.
constexpr std::string_view kCannotReadWhileClosing =
    "the file could not be read because the Editor is closing. Restart the Editor, then make the edit again";
constexpr std::string_view kFileOfAnotherAsset =
    "the file of this material was deleted, and another file has its name now. Select the material again, then make "
    "the edit again";
constexpr std::string_view kCannotWriteFix =
    "Check that it is not read-only or open in another program, then make the edit again before you close the Editor";
constexpr std::string_view kNotJsonFix = "Fix the file's JSON in a text editor, then make the edit again";
constexpr std::string_view kDoesNotLoad =
    "the file on disk does not load as a material. Fix the file in a text editor, then make the edit again";
constexpr std::string_view kDoesNotLoadAsEdited =
    "the edited file would not load as the edited material, so the file is left as it is. Make the edit in a text "
    "editor";

// The fix for a refused text edit. The text is valid JSON here: EditText checks it before any edit.
std::string RefusalFix(Serialization::JsonTextRefusal refusal)
{
    switch (refusal)
    {
    case Serialization::JsonTextRefusal::KeyWrittenTwice:
        return "Remove one of the two in a text editor, then make the edit again";
    case Serialization::JsonTextRefusal::TooDeep:
        return std::format("Nest the file's objects and arrays at most {} levels deep in a text editor, then make "
                           "the edit again",
                           Serialization::kEditNestingLimit);
    case Serialization::JsonTextRefusal::ResultDiffers:
        return "Make the edit in a text editor";
    case Serialization::JsonTextRefusal::None:
    case Serialization::JsonTextRefusal::NotJson:
    case Serialization::JsonTextRefusal::ObjectMissing:
    case Serialization::JsonTextRefusal::NotAnObject:
        break;
    }
    return "Fix the file in a text editor, then make the edit again";
}

// Why the text cannot take an edit in place, with the fix. A key written twice is named with its object.
std::string RefusalReason(const Serialization::JsonTextEditResult& refused)
{
    return Serialization::DescribeRefusal(refused) + ". " + RefusalFix(refused.Refusal);
}

// Applies one edit to the text, or returns why it cannot. An absent object holds nothing to erase.
std::string ApplyEdit(std::string& text, const MemberEdit& edit)
{
    Serialization::JsonTextEditResult result =
        edit.Value ? Serialization::SetObjectMember(text, edit.Path, edit.Key, ValueText(*edit.Value))
                   : Serialization::RemoveObjectMembers(text, edit.Path, std::span(&edit.Key, 1));
    if (!edit.Value && result.Refusal == Serialization::JsonTextRefusal::ObjectMissing)
        return {};
    if (!result)
        return RefusalReason(result);
    text = std::move(result.Text);
    return {};
}

// Applies the edits to the text. Returns why an edit cannot be made in place, or nothing.
std::string ApplyEdits(std::string& text, const std::vector<MemberEdit>& edits)
{
    for (const MemberEdit& edit : edits)
        if (std::string reason = ApplyEdit(text, edit); !reason.empty())
            return reason;
    return {};
}

// The JSON pointer of the object that `path` names from the root of a save form.
Json::json_pointer ObjectPointer(const std::vector<std::string>& path)
{
    Json::json_pointer pointer;
    for (const std::string& step : path)
        pointer /= step;
    return pointer;
}

// Applies the edits to a save form, as ApplyEdit applies them to the text.
void ApplyEditsToForm(Json& form, const std::vector<MemberEdit>& edits)
{
    for (const MemberEdit& edit : edits)
    {
        const Json::json_pointer object = ObjectPointer(edit.Path);
        if (edit.Value)
            form[object / edit.Key] = *edit.Value;
        else if (form.contains(object) && form.at(object).is_object())
            form.at(object).erase(edit.Key);
    }
}

// True when the save form holds the value of every member that the edits set. A value that does
// not load as itself, such as a NaN, fails.
bool HoldsEdits(const Json& form, const std::vector<MemberEdit>& edits)
{
    for (const MemberEdit& edit : edits)
    {
        if (!edit.Value)
            continue;
        // nlohmann's != is false when one side is a NaN, so the test uses ==.
        const Json::json_pointer member = ObjectPointer(edit.Path) / edit.Key;
        const bool holds = form.contains(member) && form.at(member) == *edit.Value;
        if (!holds)
            return false;
    }
    return true;
}

// Applies the edit from the asset's document to `edited` to the file's text, or returns why it
// cannot. The text must load as the file's current material with the same edit, so a change on
// disk that the editor has not loaded yet stays, and a key that both change takes the edit's value.
std::string EditText(std::string& text, const MaterialAsset& asset, const MaterialDocument& edited)
{
    // The caller passes text that starts with '{', so valid JSON is an object.
    Json file;
    std::string parseError;
    if (!Serialization::ParseJson(text, file, parseError))
        return "the file is not valid JSON (" + parseError + "). " + std::string(kNotJsonFix);
    const std::optional<Json> currentForm = LoadedSaveForm(text, asset);
    if (!currentForm)
        return std::string(kDoesNotLoad);
    Json loadedForm = SaveForm(asset.GetDocument());
    const Json editedForm = SaveForm(edited);
    if (loadedForm != editedForm)
        TakeFoundTextureGuids(file, loadedForm);
    std::vector<MemberEdit> edits;
    std::vector<std::string> objectPath;
    CollectEdits(file, loadedForm, editedForm, objectPath, edited, edits);
    if (std::string reason = ApplyEdits(text, edits); !reason.empty())
        return reason;

    Json expectedText = *currentForm;
    ApplyEditsToForm(expectedText, edits);
    const std::optional<MaterialDocument> expected = LoadText(expectedText.dump(), asset);
    if (!expected)
        return std::string(kDoesNotLoadAsEdited);
    const Json expectedForm = SaveForm(*expected);
    if (!HoldsEdits(expectedForm, edits))
        return std::string(kDoesNotLoadAsEdited);

    // An Unlit file has no fill, so a change to Unlit writes the values that the fill gave.
    std::optional<Json> writtenForm = LoadedSaveForm(text, asset);
    if (writtenForm && *writtenForm != expectedForm)
    {
        std::vector<MemberEdit> fillEdits;
        CollectEdits(Json::parse(text, nullptr, false), *writtenForm, expectedForm, objectPath, *expected, fillEdits);
        if (std::string reason = ApplyEdits(text, fillEdits); !reason.empty())
            return reason;
        writtenForm = LoadedSaveForm(text, asset);
    }
    if (!writtenForm || *writtenForm != expectedForm)
        return std::string(kDoesNotLoadAsEdited);
    return {};
}

// The queue SetFileReadQueueForTests set, if any.
std::optional<FileSystem::FileReadQueue*>& FileReadQueueForTests()
{
    static std::optional<FileSystem::FileReadQueue*> queue;
    return queue;
}

// Reads the whole file as one snapshot on the engine's file read queue, Awaited, and waits for it. A file
// that shrinks fails in the read ("Short read"); one that grows has a larger size in Facts than in Bytes.
// A read the queue cancels is Failed, so a save never takes it for an absent file.
FileSystem::FileReadResult ReadMaterialFile(const std::filesystem::path& path)
{
    FileSystem::FileReadResult result;
    FileSystem::FileReadQueue* const reads =
        FileReadQueueForTests().value_or(EngineCore::GetInstance().GetFileReadQueue());
    if (!reads)
    {
        result.Error = std::string(kCannotReadWhileClosing);
        return result;
    }
    const FileSystem::FileRead request{
        .Path = &path,
        .Offset = 0,
        .Bytes = FileSystem::FileRead::kToEnd,
        .Retry = FileSystem::ReadRetry::None,
    };
    auto done = std::make_shared<std::promise<void>>();
    std::future<void> readEnded = done->get_future();
    reads->Submit({&request, 1}, {&result, 1}, ::JobSystem::JobPriority::Awaited, nullptr,
                  [done] { done->set_value(); });
    readEnded.wait();
    if (result.Status == FileSystem::FileReadStatus::Cancelled)
    {
        result.Status = FileSystem::FileReadStatus::Failed;
        result.Error = std::string(kCannotReadWhileClosing);
    }
    if (result.Status == FileSystem::FileReadStatus::Complete &&
        (result.Facts.Size < 0 || static_cast<std::size_t>(result.Facts.Size) != result.Bytes.Size()))
    {
        result.Status = FileSystem::FileReadStatus::Failed;
        result.Bytes = ByteBuffer();
    }
    return result;
}

// Writes `text` as the whole file, or returns why it cannot.
std::string ReplaceMaterialFile(const std::filesystem::path& path, std::string_view text)
{
    std::string reason;
    if (FileSystem::ReplaceFileContents(path, text, &reason))
        return {};
    return std::format("the file cannot be written: {}. {}", reason, kCannotWriteFix);
}

// Writes the edit, or returns why it cannot.
std::string TryWriteMaterialEdit(const MaterialAsset& asset, const MaterialDocument& edited)
{
    if (HasFileOfAnotherAsset(asset))
        return std::string(kFileOfAnotherAsset);
    const std::filesystem::path& path = asset.GetPath();
    const FileSystem::FileReadResult current = ReadMaterialFile(path);
    if (current.Status == FileSystem::FileReadStatus::Failed)
        return current.Error == kCannotReadWhileClosing ? current.Error : std::string(kCannotRead);
    std::string text;
    if (current.Status == FileSystem::FileReadStatus::Complete && current.Bytes.Size() > 0)
        text.assign(reinterpret_cast<const char*>(current.Bytes.Data()), current.Bytes.Size());
    const std::string_view content = TrimWhitespaceView(text);
    if (!content.starts_with('{'))
    {
        // The write takes the place of the whole file, so a file that does not load keeps what it holds.
        const AssetManager::ScopedThreadAssetManager assets(EngineCore::GetInstance().TryGetAssetManager());
        if (!content.empty() && !LoadText(text, asset))
            return std::string(kDoesNotLoad);
        if (edited.shaderLocked && LowerCaseExtension(path) == ".mtlx")
            return WriteMaterialX(path.string(), edited) ? std::string()
                                                         : std::format("the file cannot be written. {}", kCannotWriteFix);
        return ReplaceMaterialFile(path, SerializeMaterialDocumentForSave(edited));
    }

    const std::string original = text;
    if (std::string reason = EditText(text, asset, edited); !reason.empty())
        return reason;
    if (text == original)
        return {};
    return ReplaceMaterialFile(path, text);
}

} // namespace

bool ReadMaterialFileSnapshot(const std::filesystem::path& path, std::vector<std::uint8_t>& outBytes)
{
    outBytes.clear();
    const FileSystem::FileReadResult result = ReadMaterialFile(path);
    if (result.Status != FileSystem::FileReadStatus::Complete)
        return false;
    if (result.Bytes.Size() > 0)
        outBytes.assign(result.Bytes.begin(), result.Bytes.end());
    return true;
}

std::vector<std::string> ReadMaterialFilePropertyKeys(const std::filesystem::path& path)
{
    std::vector<std::uint8_t> bytes;
    if (!ReadMaterialFileSnapshot(path, bytes))
        return {};
    const nlohmann::ordered_json file = nlohmann::ordered_json::parse(bytes.begin(), bytes.end(), nullptr, false);
    if (!file.is_object())
        return {};
    const auto properties = file.find(kPropertiesKey);
    if (properties == file.end() || !properties->is_object())
        return {};
    std::vector<std::string> keys;
    for (const auto& item : properties->items())
        keys.push_back(item.key());
    return keys;
}

bool HasFileOfAnotherAsset(const MaterialAsset& asset)
{
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets || asset.GetGUID().IsNull())
        return false;
    const AssetRegistry& registry = assets->GetRegistry();
    const GUID owner = registry.GetAssetGUID(asset.GetPath());
    if (owner.IsNull())
        return false;
    // The GUID of a renamed file changes when a new file gets its first name, and the loaded asset keeps the old one.
    // So the asset that is loaded for the path answers before the GUIDs do.
    const SharedPtr<Asset> loaded = assets->GetAsset(owner);
    if (loaded.get() == &asset)
        return false;
    if (loaded && loaded->GetGUID() != asset.GetGUID())
        return true;
    return registry.ResolveSessionAlias(owner) != registry.ResolveSessionAlias(asset.GetGUID());
}

bool WriteMaterialEdit(const MaterialAsset& asset, const MaterialDocument& edited)
{
    std::string reason;
    try
    {
        reason = TryWriteMaterialEdit(asset, edited);
    }
    catch (const std::exception& exception)
    {
        reason = exception.what();
    }
    if (reason.empty())
        return true;
    Logger::Log::Error("Material: could not save '{}': {}.", asset.GetPath().Shown(), reason);
    return false;
}

void ReloadMaterial(MaterialAsset& asset)
{
    if (HasFileOfAnotherAsset(asset))
        return;
    const AssetManager::ScopedThreadAssetManager assets(EngineCore::GetInstance().TryGetAssetManager());
    (void)asset.Reload();
}

void SetFileReadQueueForTests(std::optional<FileSystem::FileReadQueue*> queue)
{
    FileReadQueueForTests() = queue;
}

} // namespace GameEngine::Editor::MaterialRows
