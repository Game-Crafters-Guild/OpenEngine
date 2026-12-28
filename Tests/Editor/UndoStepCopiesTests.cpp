// A step of the undo history copies an entity or the whole world only through Editor::StepCapture, which first gives
// each new row of the Hierarchy its place. A step that copies by itself brings an object of the same frame back as the
// last row, and no test of another step sees it. So this test reads the sources of the editor (GE_EDITOR_SOURCE_DIR).

#include "SourceScan.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using GameEngine::EditorTesting::IsIdentifierCharacter;
using GameEngine::EditorTesting::LineOfOffset;
using GameEngine::EditorTesting::ReadSourceFile;
using GameEngine::EditorTesting::StripCommentsAndLiterals;

namespace
{

// The one file that copies: it holds StepCapture.
constexpr std::string_view kCopyingFile = "Source/UndoRedo/EntityComponentsEdit.cpp";
constexpr std::string_view kWorldCopy = "SerializeWorld";
constexpr std::string_view kComponentList = "GetSignature";
constexpr std::string_view kComponentCopy = "CaptureComponentBytes";
constexpr std::string_view kPlace = "HierarchyOrder";
constexpr std::string_view kCommit = "CommitAlreadyApplied";
constexpr std::array<std::string_view, 3> kPlaceGivers{"StepCapture", "MakeSceneEntity", "GivePlacesToNewRows"};
// A loop that copies the components of a list stands this close behind the list, in the same function.
constexpr std::size_t kLoopReach = 600;

std::vector<std::size_t> FindIdentifier(const std::string& code, std::string_view name)
{
    std::vector<std::size_t> found;
    for (std::size_t at = code.find(name); at != std::string::npos; at = code.find(name, at + 1))
    {
        const std::size_t end = at + name.size();
        const bool starts = at == 0 || !IsIdentifierCharacter(code[at - 1]);
        if (starts && (end >= code.size() || !IsIdentifierCharacter(code[end])))
            found.push_back(at);
    }
    return found;
}

// The read of a place: GetComponent<HierarchyOrder>, with or without a namespace.
bool IsReadOfAPlace(const std::string& code, std::size_t place)
{
    constexpr std::string_view kRead = "GetComponent<";
    const std::size_t open = code.rfind('<', place);
    if (open == std::string::npos || open + 1 < kRead.size() ||
        code.compare(open + 1 - kRead.size(), kRead.size(), kRead) != 0)
        return false;
    return std::all_of(code.begin() + static_cast<std::ptrdiff_t>(open) + 1,
                       code.begin() + static_cast<std::ptrdiff_t>(place),
                       [](char c) { return c == ':' || IsIdentifierCharacter(c); });
}

// The offsets in `code`, which has no comments, of what a step copies by itself.
std::vector<std::size_t> FindOwnCopies(const std::string& code)
{
    std::vector<std::size_t> copies = FindIdentifier(code, kWorldCopy);
    for (const std::size_t list : FindIdentifier(code, kComponentList))
    {
        const std::size_t end = std::min(code.find("\n}", list), list + kLoopReach);
        if (code.find(kComponentCopy, list) < end)
            copies.push_back(list);
    }
    const bool givesPlaces = std::ranges::any_of(kPlaceGivers, [&code](std::string_view name)
                                                 { return !FindIdentifier(code, name).empty(); });
    if (!givesPlaces && !FindIdentifier(code, kCommit).empty())
    {
        for (const std::size_t place : FindIdentifier(code, kPlace))
            if (IsReadOfAPlace(code, place))
                copies.push_back(place);
    }
    return copies;
}

} // namespace

TEST(UndoStepCopies, EachStepOfTheEditorCopiesThroughStepCapture)
{
    const std::filesystem::path editor(GE_EDITOR_SOURCE_DIR);
    std::string found;
    bool readTheCopyingFile = false;
    for (const char* folder : {"Include", "Source"})
    {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(editor / folder))
        {
            const std::filesystem::path& path = entry.path();
            if (!entry.is_regular_file() || (path.extension() != ".cpp" && path.extension() != ".h"))
                continue;
            const std::string text = ReadSourceFile(path);
            ASSERT_FALSE(text.empty()) << "could not read " << path;
            if (text.find(kWorldCopy) == std::string::npos && text.find(kComponentList) == std::string::npos &&
                text.find(kPlace) == std::string::npos)
                continue;
            const std::string code = StripCommentsAndLiterals(text);
            const std::vector<std::size_t> copies = FindOwnCopies(code);
            const std::string file = path.lexically_relative(editor).generic_string();
            if (file == kCopyingFile)
            {
                readTheCopyingFile = !copies.empty();
                continue;
            }
            for (const std::size_t copy : copies)
                found += "\n  " + file + ":" + std::to_string(LineOfOffset(code, copy));
        }
    }
    EXPECT_TRUE(readTheCopyingFile) << "the scan does not find the copies in " << kCopyingFile;
    EXPECT_TRUE(found.empty()) << "copy with Editor::StepCapture, so a new row keeps its place through an undo:"
                               << found;
}

TEST(UndoStepCopies, TheScanFindsAStepThatCopiesByItself)
{
    const auto linesOf = [](const std::string& source)
    {
        const std::string code = StripCommentsAndLiterals(source);
        std::vector<std::size_t> lines;
        for (const std::size_t copy : FindOwnCopies(code))
            lines.push_back(LineOfOffset(code, copy));
        return lines;
    };
    using Lines = std::vector<std::size_t>;
    EXPECT_EQ(linesOf("constexpr int kMany = 1'000;\n// SerializeWorld()\nauto bytes = world.SerializeWorld();\n"),
              Lines{3});
    EXPECT_EQ(linesOf("void Copy()\n{\n    for (auto type : archetype->GetSignature().GetComponents())\n"
                      "        world.CaptureComponentBytes(entity, type, bytes);\n}\n"),
              Lines{3});
    EXPECT_EQ(linesOf("auto types = archetype->GetSignature().GetComponents();\n}\nvoid Other()\n{\n"
                      "    world.CaptureComponentBytes(entity, type, bytes);\n}\n"),
              Lines{});
    const std::string readsAPlace = "state.Order = *world.GetComponent<Components::HierarchyOrder>(zone);\n"
                                    "undo.CommitAlreadyApplied(std::move(command), notify);\n";
    EXPECT_EQ(linesOf(readsAPlace), Lines{1});
    EXPECT_EQ(linesOf("const StepCapture step(world);\n" + readsAPlace), Lines{});
}
