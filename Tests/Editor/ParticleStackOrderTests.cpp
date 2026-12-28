// A particle stack that a person edits while another program changes its file. Every short order of the steps of both
// runs against a small model of what each side may expect: the file, the running emitters and the undo history.
#include "Assets/AssetManager.h"
#include "FileSystem/SharedFileRead.h"
#include "Inspectors/Particles/ParticleStack/ParticleStackEditor.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/CompiledParticleStack.h"
#include "Particles/ParticleStack/ParticleStackAuthoring.h"
#include "TestTempDir.h"
#include "Types/ByteBuffer.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using ParticleInspectors::ParticleStackEditor;
using Particles::ParticleStackAsset;
using Particles::StackDocument;

namespace
{
enum class Step
{
    ChangeColor, // the color window opens, or its preview changes
    Apply,
    Cancel,
    Undo,
    Redo,
    EditOtherRow,
    BuildInspectorAgain,
    BreakFile,
    RepairFile,
    ChangeFile,
    UndoAnyway, // only at the end of an order
};

constexpr std::array kSteps = {Step::ChangeColor,  Step::Apply,        Step::Cancel,
                               Step::Undo,         Step::Redo,         Step::EditOtherRow,
                               Step::BuildInspectorAgain, Step::BreakFile, Step::RepairFile, Step::ChangeFile};
constexpr std::array kStepNames = {"change color", "Apply", "Cancel", "Undo", "Redo", "edit another row",
                                   "build the inspector again", "break the file", "repair the file", "change the file",
                                   "Undo Anyway"};
constexpr std::size_t kOrderLength = 4;
constexpr const char* kMerge = "<<<<<<< HEAD\n";

// The parts of a stack that the steps change: the color window sets the lifetime, the other row sets the start of the
// processor, and the other program sets the version, which is in the label of the phase.
struct Content
{
    float Lifetime = 2.0f;
    float Start = 0.0f;
    int Version = 0;

    bool operator==(const Content&) const = default;
};

std::string Text(const Content& content)
{
    return std::format("lifetime {}, start {}, version {}", content.Lifetime, content.Start, content.Version);
}

Content ContentOf(const StackDocument& document)
{
    const Particles::StackPhase& phase = document.Phases.front();
    return {document.Lifetime, phase.Processors.front().Start, std::stoi(phase.Label)};
}

std::string FileText(const Content& content)
{
    return std::format(R"({{"version":1,"entryPhase":1,"lifetime":{},"phases":[{{"id":1,"label":"{}","processors":[)"
                       R"({{"type":"emitRate","id":2,"stage":"emission","start":{}}}]}}]}})",
                       content.Lifetime, content.Version, content.Start);
}

// The content of a file with `text`, or nothing when it does not load.
std::optional<Content> StoredContent(const std::string& text)
{
    StackDocument stored;
    std::vector<Particles::StackDiagnostic> diagnostics;
    if (!Particles::LoadParticleStack({reinterpret_cast<const uint8*>(text.data()), text.size()}, stored, diagnostics))
        return std::nullopt;
    return ContentOf(stored);
}

// What both sides may expect. The file holds the stack's content, or the merge that the editor refused.
struct Model
{
    struct UndoStep
    {
        Content Before;
        Content After;
    };

    Content Stack;
    bool IsRefused = false;
    std::optional<float> Preview;
    bool IsWindowOpen = false;
    std::vector<UndoStep> History;
    std::size_t Applied = 0;

    bool Allows(Step step) const
    {
        switch (step)
        {
        case Step::Apply:
        case Step::Cancel: return IsWindowOpen;
        case Step::Undo: return Applied > 0;
        case Step::Redo: return Applied < History.size();
        case Step::RepairFile: return IsRefused;
        case Step::BreakFile:
        case Step::ChangeFile: return !IsRefused;
        default: return true;
        }
    }

    void Commit(const Content& after)
    {
        if (IsRefused)
            return;
        History.resize(Applied);
        History.push_back({Stack, after});
        ++Applied;
        Stack = after;
    }

    // `value` is new in each step, so no edit repeats the value that the stack has.
    void Take(Step step, int value)
    {
        const auto chosen = static_cast<float>(value);
        // A preview goes on over the person's own edit of another row, over an undo that changes nothing, and when the
        // inspector is built again. Each other step ends it.
        const std::optional<float> preview = Preview;
        Preview.reset();
        switch (step)
        {
        case Step::ChangeColor:
            IsWindowOpen = true;
            if (!IsRefused)
                Preview = chosen;
            break;
        case Step::Apply:
            IsWindowOpen = false;
            Commit({chosen, Stack.Start, Stack.Version});
            break;
        case Step::Cancel: IsWindowOpen = false; break;
        // An undo and a redo change nothing in a file that another program broke or changed since the step.
        case Step::Undo:
            if (IsRefused || Stack != History[Applied - 1].After)
                Preview = preview;
            else
                Stack = History[--Applied].Before;
            break;
        case Step::Redo:
            if (IsRefused || Stack != History[Applied].Before)
                Preview = preview;
            else
                Stack = History[Applied++].After;
            break;
        case Step::UndoAnyway: Stack = History[--Applied].Before; break;
        case Step::EditOtherRow:
            Commit({Stack.Lifetime, chosen, Stack.Version});
            Preview = preview;
            break;
        case Step::BuildInspectorAgain: Preview = preview; break;
        case Step::BreakFile: IsRefused = true; break;
        case Step::RepairFile:
        case Step::ChangeFile:
            IsRefused = false;
            Stack.Version = value;
            break;
        }
    }
};

// The editor with one selected stack, driven by the same steps.
class Session
{
  public:
    explicit Session(const std::filesystem::path& folder)
        : m_File(folder / "Sparks.particlestack")
    {
        WriteFile(FileText({}));
        m_Stack = std::make_shared<ParticleStackAsset>(GUID::Generate(), m_File);
        EXPECT_TRUE(m_Stack->Load());
        m_Assets.RegisterLoadedAsset(m_Stack->GetGUID(), m_Stack);
        m_Inspector = MakeEditor();
    }

    ~Session() { m_Assets.UnregisterLoadedAsset(m_Stack->GetGUID()); }

    void Take(Step step, int value)
    {
        const std::string before = ReadFile();
        TakeStep(step, value);
        // The file watcher reports each write, also one of the editor itself.
        if (ReadFile() != before)
            (void)m_Stack->Reload();
    }

    // What differs from `model`, or an empty text.
    std::string Compare(const Model& model) const
    {
        const std::string file = ReadFile();
        const bool isMerge = file.starts_with(kMerge);
        if (isMerge != model.IsRefused)
            return model.IsRefused ? "the file lost the merge" : "the file still holds the merge";
        if (!isMerge)
        {
            const std::optional<Content> stored = StoredContent(file);
            if (!stored)
                return "the file does not load";
            if (*stored != model.Stack)
                return std::format("the file has {}, expected {}", Text(*stored), Text(model.Stack));
        }
        if (!m_Stack->Document() || !m_Stack->Compiled())
            return "the emitters lost the stack";
        if (ContentOf(*m_Stack->Document()) != model.Stack)
            return std::format("the rows show {}, expected {}", Text(ContentOf(*m_Stack->Document())),
                               Text(model.Stack));
        Content running = model.Stack;
        running.Lifetime = model.Preview.value_or(running.Lifetime);
        if (ContentOf(*m_Stack->Compiled()->Document) != running)
            return std::format("the emitters run {}, expected {}", Text(ContentOf(*m_Stack->Compiled()->Document)),
                               Text(running));
        if (m_Undo.GetUndoCount() != model.Applied || m_Undo.CanRedo() != (model.Applied < model.History.size()))
            return std::format("{} steps to undo, expected {}", m_Undo.GetUndoCount(), model.Applied);
        return {};
    }

  private:
    void TakeStep(Step step, int value)
    {
        const auto chosen = static_cast<float>(value);
        const auto setColor = [chosen](StackDocument& document) { document.Lifetime = chosen; };
        switch (step)
        {
        case Step::ChangeColor:
            if (!m_ColorWindow)
                m_ColorWindow = m_Inspector;
            m_ColorWindow->Preview("Color", setColor);
            break;
        case Step::Apply: std::exchange(m_ColorWindow, nullptr)->Commit("Color", setColor, false); break;
        case Step::Cancel: std::exchange(m_ColorWindow, nullptr)->CancelPreview(); break;
        case Step::Undo: m_Undo.Undo(); break;
        case Step::Redo: m_Undo.Redo(); break;
        case Step::UndoAnyway:
            if (!m_Undo.Undo() && m_Undo.GetRefusal())
                m_Undo.ReplayAnyway(*m_Undo.GetRefusal());
            break;
        case Step::EditOtherRow:
            m_Inspector->Commit("Start", [chosen](StackDocument& document)
                                { document.Phases.front().Processors.front().Start = chosen; }, false);
            break;
        case Step::BuildInspectorAgain: m_Inspector = MakeEditor(); break;
        case Step::BreakFile: WriteFile(kMerge + ReadFile()); break;
        case Step::RepairFile:
        case Step::ChangeFile:
        {
            // The other program works on the file, so it knows nothing of a preview.
            std::string file = ReadFile();
            if (file.starts_with(kMerge))
                file.erase(0, std::string_view(kMerge).size());
            Content content = StoredContent(file).value_or(Content{});
            content.Version = value;
            WriteFile(FileText(content));
            break;
        }
        }
    }

    std::shared_ptr<ParticleStackEditor> MakeEditor()
    {
        return std::make_shared<ParticleStackEditor>(*m_Stack, &m_Assets, &m_Undo, std::function<void()>{});
    }

    void WriteFile(const std::string& text) const { std::ofstream(m_File, std::ios::binary) << text; }

    std::string ReadFile() const
    {
        String text;
        EXPECT_TRUE(ReadFileTextShared(m_File, text));
        return std::string(text);
    }

    std::filesystem::path m_File;
    AssetManager m_Assets;
    std::shared_ptr<ParticleStackAsset> m_Stack;
    Editor::UndoRedoService m_Undo;
    // The rows of the inspector that is shown now. The color window keeps the editor that it was opened from.
    std::shared_ptr<ParticleStackEditor> m_Inspector;
    std::shared_ptr<ParticleStackEditor> m_ColorWindow;
};

// Runs `order`, then repairs a broken file and undoes everything, also over the changes of the other program. Returns
// the first difference from the model.
std::string RunOrder(const std::vector<Step>& order, const std::filesystem::path& folder)
{
    Session session(folder);
    Model model;
    int value = 10;
    std::string done;
    const auto take = [&](Step step)
    {
        ++value;
        done += std::string(done.empty() ? "" : ", ") + kStepNames[static_cast<std::size_t>(step)];
        session.Take(step, value);
        model.Take(step, value);
        const std::string difference = session.Compare(model);
        return difference.empty() ? std::string() : done + ": " + difference;
    };
    for (const Step step : order)
        if (std::string difference = take(step); !difference.empty())
            return difference;
    if (model.IsRefused)
        if (std::string difference = take(Step::RepairFile); !difference.empty())
            return difference;
    while (model.Applied > 0)
        if (std::string difference = take(Step::UndoAnyway); !difference.empty())
            return difference;
    return {};
}

// Appends each order of `length` more steps that a person and another program can take.
void AppendOrders(const Model& model, std::vector<Step>& order, std::size_t length,
                  std::vector<std::vector<Step>>& orders)
{
    if (length == 0)
    {
        orders.push_back(order);
        return;
    }
    for (const Step step : kSteps)
    {
        if (!model.Allows(step))
            continue;
        Model next = model;
        next.Take(step, static_cast<int>(order.size()) + 10);
        order.push_back(step);
        AppendOrders(next, order, length - 1, orders);
        order.pop_back();
    }
}
} // namespace

// An open color window, an undo, another row and another program can meet in any order. The file keeps what the other
// program wrote until a person changes it, the emitters run what the inspector shows, and Undo Anyway leads back to the
// start.
TEST(ParticleStackOrders, EachShortOrderKeepsTheFileTheEmittersAndTheHistory)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_particle_stack_orders")};
    std::vector<std::vector<Step>> orders;
    std::vector<Step> order;
    AppendOrders({}, order, kOrderLength, orders);
    ASSERT_GT(orders.size(), 900u) << "control: the orders were not made";
    std::size_t wrong = 0;
    std::string first;
    for (const std::vector<Step>& steps : orders)
    {
        const std::string difference = RunOrder(steps, folder.Path());
        if (difference.empty())
            continue;
        if (++wrong <= 5)
            first += "\n  " + difference;
    }
    EXPECT_EQ(wrong, 0u) << "of " << orders.size() << " orders; the first ones:" << first;
}

// A drag has no window that keeps its editor. A new selection in the middle of it ends the preview, and leaves a later
// preview of another editor alone.
TEST(ParticleStackOrders, APreviewEndsWithItsEditor)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_particle_stack_editor_end")};
    const std::filesystem::path file = folder.Path() / "Sparks.particlestack";
    std::ofstream(file, std::ios::binary) << FileText({});
    ParticleStackAsset stack(GUID::Generate(), file);
    ASSERT_TRUE(stack.Load());
    const auto running = [&stack] { return ContentOf(*stack.Compiled()->Document); };
    const auto setLifetime = [](StackDocument& document) { document.Lifetime = 7.0f; };
    const auto setStart = [](StackDocument& document) { document.Phases.front().Processors.front().Start = 3.0f; };
    auto first = std::make_unique<ParticleStackEditor>(stack, nullptr, nullptr, std::function<void()>{});
    first->Preview("Lifetime", setLifetime);
    ASSERT_FLOAT_EQ(running().Lifetime, 7.0f) << "control: the emitters show the preview";
    first.reset();
    EXPECT_FLOAT_EQ(running().Lifetime, 2.0f) << "the emitters keep the preview of an editor that is gone";

    first = std::make_unique<ParticleStackEditor>(stack, nullptr, nullptr, std::function<void()>{});
    ParticleStackEditor second(stack, nullptr, nullptr, {});
    first->Preview("Lifetime", setLifetime);
    second.Preview("Start", setStart);
    first.reset();
    EXPECT_FLOAT_EQ(running().Start, 3.0f) << "the end of one editor took the later preview of another one";
}

// A stack that a load refused has no content. The reload of its repaired file makes it whole, and an edit is saved.
TEST(ParticleStackOrders, AStackThatDidNotLoadCanBeEditedAfterItsRepair)
{
    const TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("ge_particle_stack_repair")};
    const std::filesystem::path file = folder.Path() / "Sparks.particlestack";
    std::ofstream(file, std::ios::binary) << kMerge;
    ParticleStackAsset stack(GUID::Generate(), file);
    ASSERT_FALSE(stack.Load());
    std::ofstream(file, std::ios::binary) << FileText({});
    ASSERT_EQ(stack.Reload(), ReloadOutcome::Reloaded);
    EXPECT_TRUE(stack.IsLoaded());
    ParticleStackEditor(stack, nullptr, nullptr, {}).Commit("Lifetime", [](StackDocument& document)
                                                            { document.Lifetime = 7.0f; }, false);
    ParticleStackAsset stored(GUID::Generate(), file);
    ASSERT_TRUE(stored.Load());
    EXPECT_FLOAT_EQ(stored.Document()->Lifetime, 7.0f);
}
