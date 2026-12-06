// ForestBenchGenerate <project root> [--largest]
// Writes the ForestBench content below <project root>: the 1,000 to 100,000 tree scenes, the prop scene
// and the building scene, or with --largest the 400,000 tree scene. The models, textures, materials and
// prefabs come with either.

#include "ForestBenchContent.h"

#include "Logger/Logger.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace
{

constexpr std::string_view kUsage = "usage: ForestBenchGenerate <project root> [--largest]";

int Generate(int argc, char** argv)
{
    using namespace GameEngine;
    if (argc < 2 || argc > 3)
    {
        Logger::Log::Error("{}", kUsage);
        return 2;
    }
    ForestBench::SceneSet scenes = ForestBench::SceneSet::Default;
    if (argc == 3)
    {
        if (std::string_view(argv[2]) != "--largest")
        {
            Logger::Log::Error("unknown option '{}'; {}", argv[2], kUsage);
            return 2;
        }
        scenes = ForestBench::SceneSet::Largest;
    }
    std::string error;
    if (!ForestBench::WriteGeneratedFiles(std::filesystem::path(argv[1]), ForestBench::GenerateForestBench(scenes), error))
    {
        Logger::Log::Error("ForestBenchGenerate: {}", error);
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    Logger::Log::Initialize(Logger::Log::Config{});
    const int result = Generate(argc, argv);
    Logger::Log::Shutdown();
    return result;
}
