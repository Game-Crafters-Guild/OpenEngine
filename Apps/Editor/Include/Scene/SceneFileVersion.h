#pragma once

#include <filesystem>
#include <string>

namespace GameEngine::Editor
{

// The text of a scene file, and the time at which the editor read or wrote it.
struct SceneFileVersion
{
    std::string Text;
    std::filesystem::file_time_type Time;
};

} // namespace GameEngine::Editor
