// AnimationBenchGenerate <project root>
// Writes the AnimationBench content below <project root>: the character models, the graphs and the three crowd
// scenes.

#include "AnimationBenchContent.h"

#include "Logger/Logger.h"

#include <filesystem>
#include <string>

namespace
{

int Generate(int argc, char** argv)
{
    namespace AnimationBench = GameEngine::AnimationBench;
    namespace ForestBench = GameEngine::ForestBench;
    if (argc != 2)
    {
        Logger::Log::Error("usage: AnimationBenchGenerate <project root>");
        return 2;
    }
    std::string error;
    if (!ForestBench::WriteGeneratedFiles(std::filesystem::path(argv[1]), AnimationBench::GenerateAnimationBench(), error))
    {
        Logger::Log::Error("AnimationBenchGenerate: {}", error);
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
