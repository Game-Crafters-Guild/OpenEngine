// The material inspector's Remove Unused Values over the real undo service: one step that takes
// exactly the values the shader does not use out of the material file, followed by undo and redo.
// The fixture runs the rendering loop; Tests/Editor/CMakeLists.txt says why it is registered late.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "Inspectors/MaterialInspector.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "ScopedFileRangeHold.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "UI/Controls/Button.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UndoRedo/UndoRedoService.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

// The permission bits that let a file be written.
constexpr std::filesystem::perms kWriteBits =
    std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;

// A material file as an author writes it by hand: a few properties, one array on one line, and
// fields outside "properties" that the editor's own save would drop or reorder.
constexpr const char* kAuthoredFile = R"({
  "alphaMode": "Opaque",
  "doubleSided": false,
  "lightingModel": "StandardPBR",
  "materialName": "Glass",
  "properties": {
    "tint": [0.8, 0.9, 1.0],
    "specularIor": 1.33,
    "enableTransmission": true,
    "transmissionWeight": 1.0,
    "transmissionColor": [0.2, 0.6, 0.9]
  },
  "schemaVersion": 3,
  "surfaceShader": "tinted.glsl",
  "textures": {}
}
)";

// The authored file without the three values the surface does not declare, byte for byte.
constexpr const char* kFileAfterRemove = R"({
  "alphaMode": "Opaque",
  "doubleSided": false,
  "lightingModel": "StandardPBR",
  "materialName": "Glass",
  "properties": {
    "tint": [0.8, 0.9, 1.0],
    "enableTransmission": true
  },
  "schemaVersion": 3,
  "surfaceShader": "tinted.glsl",
  "textures": {}
}
)";

void SendClick(Button& button)
{
    UIEvent event{};
    event.Id = kEventButtonClick;
    event.Target = &button;
    event.CurrentTarget = &button;
    button.DispatchEvent(event);
}

// The first button under `root`, depth first, whose text is `text`.
Button* FindButton(UIElement& root, const std::string& text)
{
    if (auto* button = dynamic_cast<Button*>(&root); button && button->GetText() == text)
        return button;
    for (const auto& child : root.GetChildren())
        if (auto* found = FindButton(*child, text))
            return found;
    return nullptr;
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void WriteText(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream output(path, std::ios::binary);
    output << text;
}

// Counts the error lines that hold `needle`. The logger owns the sink; only the callback goes.
class ErrorLineCounter
{
public:
    explicit ErrorLineCounter(std::string needle) : m_Needle(std::move(needle))
    {
        // An uninitialized logger writes its fallback line and reaches no sink.
        Logger::Log::Initialize({Logger::LogLevel::Debug, false});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback([this](const Logger::LogMessage& message) { Count(message); });
    }
    ~ErrorLineCounter() { m_Sink->UnregisterCallback(m_CallbackId); }

    int Lines() const
    {
        Logger::Log::Flush();
        return m_Count.load();
    }

private:
    void Count(const Logger::LogMessage& message)
    {
        if (message.Level == Logger::LogLevel::Error && message.Message.find(m_Needle) != std::string::npos)
            ++m_Count;
    }

    std::string m_Needle;
    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
    std::atomic<int> m_Count{0};
};

} // namespace

// A material on a surface that declares only `tint`, whose file turns transmission on and sets three
// values the forward adapter reads and the surface does not declare. The surface's declarations are
// read through the render services, so the inspector shows the unused-values line.
class MaterialInspectorRemoveUnusedValuesTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        auto& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_RenderServices.Initialize(m_Device));
        ASSERT_TRUE(engine.EnableRenderingLoop(&m_RenderServices));
        // The staged shaders: the forward adapter's reads join the surface's declarations.
        const std::filesystem::path shaders = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaders)) << shaders.string();
        Rendering::MaterialBuildContext context{};
        context.AdapterShaderDir = shaders;
        context.CacheRoot = m_Dir.Path() / "ShaderCache";
        context.IncludeDirs = {shaders};
        m_RenderServices.Materials().SetMaterialBuildContext(context);

        WriteText(m_Dir.Path() / "tinted.glsl", "// @property color tint default=1,1,1\n"
                                                "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n"
                                                "{\n"
                                                "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                                                "    o.baseColor = Props.tint;\n"
                                                "    return o;\n"
                                                "}\n");
        m_Path = m_Dir.Path() / "Glass.material";
        WriteText(m_Path, kAuthoredFile);
        m_Material = std::make_unique<MaterialAsset>(GUID::Generate(), m_Path);
        ASSERT_TRUE(m_Material->Load());
        Rebuild();
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::permissions(m_Path, kWriteBits, std::filesystem::perm_options::add, error);
        m_Root.RemoveAllChildren();
        m_History.Clear();
        m_Material.reset();
        if (!m_Device)
            return;
        EngineCore::GetInstance().DisableRenderingLoop();
        m_RenderServices.Shutdown();
    }

    // Builds the inspector again, as its deferred rebuild does in the editor.
    void Rebuild()
    {
        m_Root.RemoveAllChildren();
        BuildMaterialInspectorUI(&m_Root, m_Material.get(), {}, {}, &m_History);
    }

    // The Remove Unused Values button of the line, or null when the inspector shows no line.
    Button* FindRemove() { return FindButton(m_Root, "Remove Unused Values"); }

    TestUtils::ScopedTempDir m_Dir{TestUtils::MakeUniqueTempDirectory("ge_remove_unused_values")};
    std::filesystem::path m_Path;
    Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices m_RenderServices;
    std::unique_ptr<MaterialAsset> m_Material;
    Editor::UndoRedoService m_History;
    UIElement m_Root;
};

// Remove Unused Values takes exactly the values the shader does not use out of the file, as one
// undo step named for what it does: every other byte of the file stays. Undo writes the file back
// and redo takes the values out again; the line is gone after the removal and back after the undo.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveIsOneStepThatUndoAndRedoFollow)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr) << "the inspector shows no unused-values line for the test material";

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadText(m_Path), kFileAfterRemove) << "Remove changed more of the file than the three values";
    ASSERT_EQ(m_History.GetUndoCount(), 1u);
    EXPECT_EQ(m_History.GetNextUndoStep().Title, "Glass: Remove Unused Values");
    Rebuild();
    EXPECT_EQ(FindRemove(), nullptr) << "the line is still shown after the removal";

    m_History.Undo();
    EXPECT_EQ(ReadText(m_Path), kAuthoredFile) << "undo did not write the file back";
    Rebuild();
    EXPECT_NE(FindRemove(), nullptr) << "the line is not back after the undo";

    m_History.Redo();
    EXPECT_EQ(ReadText(m_Path), kFileAfterRemove);
}

// Remove reads the file at the click: a value written on disk since the inspector loaded the
// material stays in the file.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveKeepsAnEditMadeOnDiskSinceTheLoad)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    std::string edited = kAuthoredFile;
    const std::string tint = R"("tint": [0.8, 0.9, 1.0],)";
    edited.replace(edited.find(tint), tint.size(), R"("tint": [0.5, 0.5, 0.5],)");
    WriteText(m_Path, edited);

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_NE(ReadText(m_Path).find(R"("tint": [0.5, 0.5, 0.5])"), std::string::npos)
        << "Remove wrote the loaded document over an edit made on disk";
}

// The file of the material was deleted, and another material got its name: Remove takes no value out of the other file.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveStaysOutOfTheFileThatTookTheNameOfADeletedMaterial)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    AssetMetadata metadata{};
    metadata.Guid = GUID::Generate();
    metadata.Type = AssetType::Material;
    metadata.Name = m_Path.stem().string();
    metadata.Extension = m_Path.extension().string();
    metadata.Path = m_Path;
    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.RegisterAssetMetadata(metadata)) << "the asset that has the path now";
    ErrorLineCounter errors("another file has its name now");

    SendClick(*remove);
    m_History.CommitPendingEdit();
    registry.UnregisterAsset(metadata.Guid);
    EXPECT_EQ(ReadText(m_Path), kAuthoredFile);
    EXPECT_EQ(m_History.GetUndoCount(), 0u);
    EXPECT_EQ(errors.Lines(), 1);
}

// A file that cannot be written: Remove records no undo step, the line stays, and the log holds one
// error that names the file.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnAFileThatCannotBeWrittenSaysSo)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    // Every write bit goes: on Windows the file turns read-only only when none is left.
    std::filesystem::permissions(m_Path, kWriteBits, std::filesystem::perm_options::remove);
    ErrorLineCounter errors(m_Path.filename().string());

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadText(m_Path), kAuthoredFile);
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(errors.Lines(), 1) << "the failed write left no error that names the file";
    Rebuild();
    EXPECT_NE(FindRemove(), nullptr) << "the line is gone although the file still holds the values";
}

#if defined(_WIN32)
// Another program holds the file, so it can be neither written from the middle of the text that Remove
// writes nor replaced: Remove records no undo step, the file keeps its bytes, and one error names the file.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnAFileAnotherProgramHoldsSaysSo)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    const TestUtils::ScopedFileRangeHold hold(m_Path, std::string(kFileAfterRemove).size() / 2);
    ASSERT_TRUE(hold.IsHeld());
    ErrorLineCounter errors(m_Path.filename().string());

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadText(m_Path), kAuthoredFile) << "the failed removal changed the file";
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(errors.Lines(), 1) << "the failed write left no error that names the file";
}
#endif

// A file that is gone since the line was built: Remove records no undo step and logs one error that
// says the file could not be read, not that its JSON is wrong.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnAFileThatCannotBeReadSaysSo)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    ASSERT_TRUE(std::filesystem::remove(m_Path));
    ErrorLineCounter unread("could not be read");
    ErrorLineCounter json("Fix the file's JSON");

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_FALSE(std::filesystem::exists(m_Path)) << "Remove wrote a file that was gone";
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(unread.Lines(), 1) << "the missing file left no error that says it could not be read";
    EXPECT_EQ(json.Lines(), 0) << "the missing file was reported as wrong JSON";
}

// A folder at the material path does not open as a file: Remove records no undo step and logs
// that the file could not be read, not that its JSON is wrong.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnADirectoryAtTheMaterialPathSaysCouldNotBeRead)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    ASSERT_TRUE(std::filesystem::remove(m_Path));
    ASSERT_TRUE(std::filesystem::create_directory(m_Path));
    ErrorLineCounter unread("could not be read");
    ErrorLineCounter json("Fix the file's JSON");

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_TRUE(std::filesystem::is_directory(m_Path));
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(unread.Lines(), 1) << "the unreadable path left no error that says it could not be read";
    EXPECT_EQ(json.Lines(), 0) << "the unreadable path was reported as wrong JSON";
}

// A file that changed on disk since the line was built, to a shape the edit cannot read, is refused:
// it stays as it is, no undo step is recorded, and the log holds one error that names it. The file is
// valid JSON, so the error does not tell the author to fix its JSON.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnAFileThatIsNoLongerJsonSaysSo)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    const std::string changed = "{\"properties\": [\"specularIor\"]}";
    WriteText(m_Path, changed);
    ErrorLineCounter errors(m_Path.filename().string());
    ErrorLineCounter json("Fix the file's JSON");

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadText(m_Path), changed);
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(errors.Lines(), 1) << "the refused file left no error that names it";
    EXPECT_EQ(json.Lines(), 0) << "a file that is valid JSON was told to fix its JSON";
}

// A file that holds a value twice is refused with a line that names the value and its object, so the
// author knows which copy to remove.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnAFileWithAValueWrittenTwiceNamesIt)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    std::string twice = kAuthoredFile;
    const std::string ior = R"("specularIor": 1.33,)";
    twice.replace(twice.find(ior), ior.size(), R"("specularIor": 1.33, "specularIor": 1.5,)");
    WriteText(m_Path, twice);
    ErrorLineCounter errors("the key \"specularIor\" is written twice in \"properties\"");

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadText(m_Path), twice);
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(errors.Lines(), 1) << "the refusal did not name the value written twice";
}

// A file one level deeper than the edit takes is refused with a line that states the limit and how to
// nest the file within it, and the file stays as it is.
TEST_F(MaterialInspectorRemoveUnusedValuesTests, RemoveOnAFileNestedDeeperThanTheLimitStatesTheLimit)
{
    Button* remove = FindRemove();
    ASSERT_NE(remove, nullptr);
    // The top level and a member 256 arrays deep: 257 levels.
    constexpr std::size_t kMemberDepth = 256;
    std::string deep = kAuthoredFile;
    const std::string doubleSided = R"("doubleSided": false,)";
    deep.replace(deep.find(doubleSided), doubleSided.size(),
                 R"("doubleSided": false, "deep": )" + std::string(kMemberDepth, '[') +
                     std::string(kMemberDepth, ']') + ",");
    WriteText(m_Path, deep);
    ErrorLineCounter errors("more than 256 levels deep. Nest the file's objects and arrays at most 256 levels deep in a "
                            "text editor, then try again.");

    SendClick(*remove);
    m_History.CommitPendingEdit();
    EXPECT_EQ(ReadText(m_Path), deep);
    EXPECT_EQ(m_History.GetUndoCount(), 0u) << "a removal that wrote nothing is an undo step";
    EXPECT_EQ(errors.Lines(), 1) << "the refusal did not state the nesting limit and its fix";
}
