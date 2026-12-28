#include "Assets/SceneAsset.h"

#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <filesystem>

namespace GameEngine
{

bool SceneAsset::Load()
{
    const std::filesystem::path& p = GetPath();
    String text;
    const OptionalFileRead read = ReadOptionalFileText(p, text);
    if (read != OptionalFileRead::Whole)
    {
        Logger::Log::Error("SceneAsset: {} '{}'",
                           read == OptionalFileRead::Absent ? "file does not exist" : "failed to open/read",
                           PathToUtf8(p));
        return false;
    }
    m_Text = std::move(text);
    return true;
}

bool SceneAsset::LoadFromData(std::span<const uint8> data)
{
    m_Text.assign(reinterpret_cast<const char*>(data.data()), data.size());
    return true;
}

void SceneAsset::Unload()
{
    m_Text.clear();
    m_Text.shrink_to_fit();
}

} // namespace GameEngine

