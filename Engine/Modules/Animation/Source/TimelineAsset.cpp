#include "Animation/TimelineAsset.h"

#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineSerializer.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Serialization/JsonRead.h"
#include "Types/PathUtils.h"

#include <format>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace GameEngine::Animation
{

namespace
{

// The compiled timeline of `text`, or null with `outError` saying why the file is refused.
std::shared_ptr<const CompiledTimeline> Compile(std::string_view text, std::string& outError)
{
    nlohmann::json document;
    std::string parseError;
    if (!Serialization::ParseJson(text, document, parseError))
    {
        outError = std::format("it is not JSON ({}); fix the text at that place", parseError);
        return nullptr;
    }
    auto compiled = std::make_shared<CompiledTimeline>();
    if (!LoadTimelineFromJson(document, compiled->Content, &outError))
        return nullptr;
    compiled->Duration = GetTimelineDuration(compiled->Content);
    return compiled;
}

std::string_view TextOf(std::span<const uint8> data)
{
    return std::string_view(reinterpret_cast<const char*>(data.data()), data.size());
}

} // namespace

TimelineAsset::TimelineAsset(const ::GameEngine::GUID& guid, const std::filesystem::path& path)
    : ::GameEngine::Asset(guid, ::GameEngine::AssetType::Timeline, path)
{
}

bool TimelineAsset::Load()
{
    SetState(AssetState::Loading);
    String text;
    if (!ReadFileTextShared(GetPath(), text))
    {
        Logger::Log::Error("Timeline: '{}' is not loaded: the file cannot be read", PathToUtf8(GetPath()));
        return Adopt(nullptr);
    }
    return LoadFromData(std::span<const uint8>(reinterpret_cast<const uint8*>(text.data()), text.size()));
}

bool TimelineAsset::LoadFromData(std::span<const uint8> data)
{
    SetState(AssetState::Loading);
    std::string error;
    std::shared_ptr<const CompiledTimeline> compiled = Compile(TextOf(data), error);
    if (!compiled)
        Logger::Log::Error("Timeline: '{}' is not loaded: {}", PathToUtf8(GetPath()), error);
    return Adopt(std::move(compiled));
}

void TimelineAsset::Unload()
{
    m_Compiled.reset();
    SetState(AssetState::Unloaded);
}

bool TimelineAsset::ReloadFromData(std::span<const uint8> data)
{
    std::string error;
    std::shared_ptr<const CompiledTimeline> compiled = Compile(TextOf(data), error);
    if (!compiled)
    {
        Logger::Log::Error("Timeline: '{}' is not reloaded: {}; the timeline that loaded before stays",
                           PathToUtf8(GetPath()), error);
        return false;
    }
    return Adopt(std::move(compiled));
}

bool TimelineAsset::Adopt(std::shared_ptr<const CompiledTimeline> compiled)
{
    m_Compiled = std::move(compiled);
    SetState(m_Compiled ? AssetState::Loaded : AssetState::Failed);
    return m_Compiled != nullptr;
}

} // namespace GameEngine::Animation
