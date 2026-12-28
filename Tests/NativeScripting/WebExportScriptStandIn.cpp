// A stand-in for Python in WebExportRunnerTests, on every platform. The Web export starts it as
// `<interpreter> <script> --project ... --out <folder> ...`. It writes the start of a dist into the folder after --out,
// then does what the first line of <script> names:
//
//   fail    writes an error line, then exits 1, as a script that stops part way
//   hold    sleeps 30 s, so that the test can cancel the export while the script runs
//   tool    starts ProcessStreamProbe, whose path is the second line, and waits for it: a tool that runs for the
//           milliseconds of the third line, holds content.gepak of the folder and writes tool.pids there

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace
{

constexpr int kUsageError = 2;
constexpr int kScriptFailed = 1;
constexpr std::chrono::seconds kHoldTime{30};

// The folder after "--out", or an empty path.
std::filesystem::path OutputFolder(const std::vector<std::filesystem::path>& arguments)
{
    for (std::size_t index = 1; index + 1 < arguments.size(); ++index)
    {
        if (arguments[index] == "--out")
            return arguments[index + 1];
    }
    return {};
}

// Runs the tool of the "tool" action through the shell and returns its exit code.
int RunTool(const std::string& program, const std::string& milliseconds, const std::filesystem::path& output)
{
    std::string command = "\"" + program + "\" child-tree " + milliseconds + " \"" + (output / "tool.pids").string() +
                          "\" > \"" + (output / "content.gepak").string() + "\"";
#if defined(_WIN32)
    command = "\"" + command + "\""; // cmd.exe removes the first and the last quote of a command
#endif
    return std::system(command.c_str());
}

int Run(const std::vector<std::filesystem::path>& arguments)
{
    const std::filesystem::path output = OutputFolder(arguments);
    if (arguments.size() < 2 || output.empty())
        return kUsageError;
    std::ifstream script(arguments[1]);
    std::string action;
    std::getline(script, action);

    std::error_code error;
    std::filesystem::create_directories(output, error);
    // The manifest last: a test that waits for it knows that the other file is written.
    for (const char* name : {"WebPlayer.html", "player-manifest.json"})
        std::ofstream(output / name, std::ios::binary) << "partial\n";

    if (action == "fail")
    {
        std::fputs("export: 1 built-in shader package(s) failed to cook\n", stderr);
        return kScriptFailed;
    }
    if (action == "hold")
    {
        std::this_thread::sleep_for(kHoldTime);
        return 0;
    }
    if (action == "tool")
    {
        std::string program;
        std::string milliseconds;
        std::getline(script, program);
        std::getline(script, milliseconds);
        return RunTool(program, milliseconds, output);
    }
    return kUsageError;
}

} // namespace

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    return Run(std::vector<std::filesystem::path>(argv, argv + argc));
}
