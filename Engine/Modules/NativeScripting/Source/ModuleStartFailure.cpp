#include "ModuleStartFailure.h"

#include "Logger/Backtrace.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <span>
#include <vector>

namespace GameEngine
{
namespace NativeScripting
{

namespace
{
std::string NameOfException(std::uint32_t code)
{
    // The codes of winnt.h and of the C++ runtime of MSVC.
    static constexpr struct
    {
        std::uint32_t Code;
        const char* Name;
    } kNames[] = {
        {0xC0000005u, "an access violation, such as a use of a null pointer"},
        {0xC00000FDu, "a stack overflow, such as a function that calls itself without an end"},
        {0xC0000094u, "a division by zero"},
        {0x80000003u, "a breakpoint or a failed check"},
        {0xE06D7363u, "a C++ exception that nothing catches"},
    };
    const auto* const known = std::ranges::find(kNames, code, [](const auto& entry) { return entry.Code; });
    return (known != std::end(kNames) ? known->Name : "a system exception") + std::string(" (0x") + FormatHex(code, 8) +
           ")";
}

#if defined(_WIN32)
bool IsBelow(const std::string& file, const std::filesystem::path& folder)
{
    return !RelativePathUnderRoot(FoldPathCaseForCompare(PathFromUtf8(file)), FoldPathCaseForCompare(folder)).empty();
}

std::string DescribePlace(const GE_ModuleStartFailure& failure, const std::filesystem::path& image,
                          const std::filesystem::path& sourceDir)
{
    const std::vector<Logger::BacktraceFrame> frames =
        Logger::ResolveBacktrace(std::span(failure.Frames, failure.FrameCount));
    auto place = std::ranges::find_if(
        frames, [&sourceDir](const Logger::BacktraceFrame& frame) { return IsBelow(frame.File, sourceDir); });
    if (place == frames.end())
        place = std::ranges::find_if(frames, [module = PathToUtf8(image.filename())](const Logger::BacktraceFrame& frame)
                                     { return frame.Module == module && !frame.File.empty(); });
    if (place == frames.end())
        return {};
    return " in '" + place->Symbol + "', " + place->File + "(" + std::to_string(place->Line) + ")";
}
#endif
} // namespace

std::string DescribeModuleStartFailure(const GE_ModuleStartFailure& failure,
                                       [[maybe_unused]] const std::filesystem::path& image,
                                       [[maybe_unused]] const std::filesystem::path& sourceDir)
{
    if (failure.Code == 0)
        return "its DllMain refused the load";
    std::string text = "its start code failed with " + NameOfException(failure.Code);
#if defined(_WIN32)
    text += DescribePlace(failure, image, sourceDir);
#endif
    return text + ". Start code is each constructor of a component or of a global object";
}

} // namespace NativeScripting
} // namespace GameEngine
