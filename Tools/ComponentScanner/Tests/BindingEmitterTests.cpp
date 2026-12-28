// The binding generators end to end (--emit-native, --emit-csharp): the native and the C# binding of
// a fixture script API with every shape the generators emit, byte for byte against the committed
// files of Fixtures/Bindings/Expected, the refusal of each declaration they cannot emit, the
// escape of a C# doc summary, and the throw of a read of an id that the index does not hold.
#include "BindingRules.h"
#include "CSharpBindingEmitter.h"
#include "ComponentScanner.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace
{

const fs::path kFixture = fs::path(GE_COMPONENT_SCANNER_FIXTURES_DIR) / "Bindings";

std::string ReadFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::string Utf8Text(const fs::path& path)
{
    const std::u8string text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

} // namespace

TEST(ScriptBindings, NativeAndCSharpBindingsOfTheProbeAreTheGoldens)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerBindings"));
    const fs::path native = scratch.Path() / "native";
    const fs::path csharp = scratch.Path() / "csharp";
    fs::create_directories(native);
    std::ofstream(native / "Removed.script.gen.cpp") << "";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(kFixture / "Good"), "--emit-api", Utf8Text(scratch.Path() / "api"), "--emit-native",
         Utf8Text(native), "--emit-csharp", Utf8Text(csharp)},
        out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    for (const char* file : {"Probe.script.gen.h", "Probe.script.gen.cpp"})
        EXPECT_EQ(ReadFile(kFixture / "Expected" / file), ReadFile(native / file)) << file;
    EXPECT_EQ(ReadFile(kFixture / "Expected" / "Probe.g.cs"), ReadFile(csharp / "Probe.g.cs"));
    EXPECT_FALSE(fs::exists(native / "Removed.script.gen.cpp")) << "a module that is gone leaves no binding behind";
}

// The slice-1 fixture holds every kind of the description; the generators refuse the ones they do
// not emit, with the header's path as the scanner prints it, the line and the fix, and write nothing.
TEST(ScriptBindings, RefusesWhatTheGeneratorsDoNotEmit)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerBindings"));
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(fs::path(GE_COMPONENT_SCANNER_FIXTURES_DIR) / "ScriptApi" / "Good"), "--emit-api",
         Utf8Text(scratch.Path() / "api"), "--emit-csharp", Utf8Text(scratch.Path() / "csharp")},
        out, err);

    EXPECT_EQ(1, exitCode);
    const std::string text = err.str();
    const std::string header =
        Utf8Text(fs::path(GE_COMPONENT_SCANNER_FIXTURES_DIR) / "ScriptApi" / "Good" / "Kinds" / "Include" / "Kinds" / "KindsScriptApi.h");
    EXPECT_EQ(text.find("the String kind"), std::string::npos) << "the generators emit text";
    EXPECT_EQ(text.find("the ColorLinear kind"), std::string::npos) << "the generators emit a linear color";
    EXPECT_NE(text.find("error: " + header + ":85: the binding generators do not emit the Span kind (parameter `weights`). Fix: "
                        "use a kind of the crossing the generators emit (docs/scripting/exposing-a-function.mdx), or leave the "
                        "declaration unmarked"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("error: " + header + ":122: the binding generators emit a span of results of records or entities only "
                        "(parameter `weights` holds Float). Fix: write the results as a marked record, or as entities"),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find("parameter `found`"), std::string::npos) << "the generators emit a span of records";
    EXPECT_NE(text.find("error: " + header + ":131: the binding generators emit a RenderLayerMask as a parameter or a return value "
                        "only (field `layers` of `Listener`). Fix: hold the mask's bits as a std::uint32_t field"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find("the binding generators emit events with no @ge-context (`ContactBegin`)"), std::string::npos) << text;
    EXPECT_FALSE(fs::exists(scratch.Path() / "api")) << "a refused scan writes nothing";
    EXPECT_FALSE(fs::exists(scratch.Path() / "csharp"));
}

// A member of Entity hides an extension property of its name, so a module named like one has no view.
TEST(ScriptBindings, RefusesAModuleWhoseViewAMemberOfEntityHides)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerBindings"));
    const fs::path modules = kFixture / "Refusals" / "HiddenView";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(modules), "--emit-api", Utf8Text(scratch.Path() / "api"), "--emit-csharp",
         Utf8Text(scratch.Path() / "csharp")},
        out, err);

    EXPECT_EQ(1, exitCode);
    const std::string header = Utf8Text(modules / "Bad" / "Include" / "Bad" / "IsValidScriptApi.h");
    EXPECT_NE(err.str().find("error: " + header + ":12: the view of an entity of the script module `IsValid`, `entity.IsValid`, "
                             "is hidden by the member `Entity.IsValid`. Fix: rename the header: each <Name>ScriptApi.h is "
                             "the <Name> script module, and its view of an entity is `entity.<Name>`"),
              std::string::npos)
        << err.str();
    const std::string eventOnly = Utf8Text(modules / "Bad" / "Include" / "Bad" / "NoneScriptApi.h");
    EXPECT_NE(err.str().find("error: " + eventOnly + ":26: the view of an entity of the script module `None`, `entity.None`, "
                             "is hidden by the member `Entity.None`"),
              std::string::npos)
        << "a module whose view comes from its event alone is refused too\n"
        << err.str();
    EXPECT_FALSE(fs::exists(scratch.Path() / "csharp"));
}

TEST(ScriptBindings, SummaryEscapesWhatXmlTextReserves)
{
    std::string out;
    GameEngine::ComponentScanner::CSharpBindingEmitter::EmitSummary(out, "a < b && c > d, \"quoted\", it's kept", "");
    EXPECT_EQ(out, "/// <summary>\n/// a &lt; b &amp;&amp; c &gt; d, \"quoted\", it's kept\n/// </summary>\n");
}

// A type id that the index does not hold is a broken invariant: the read throws and names the id.
TEST(ScriptBindings, ATypeTheIndexDoesNotHoldThrowsAndNamesTheId)
{
    using namespace GameEngine::ComponentScanner;
    const ApiType record{ApiKind::Record, "Probe.Missing", {}};
    try
    {
        BindingRules::CSharpPublicType(record, BindingRules::Index{});
        FAIL() << "a read of a missing id returned";
    }
    catch (const std::out_of_range& error)
    {
        EXPECT_NE(std::string(error.what()).find("`Probe.Missing`"), std::string::npos) << error.what();
    }
}

// A documented record field gets a <summary> with XML text escaped directly above its [FieldOffset];
// an undocumented field gets none.
TEST(ScriptBindings, RecordFieldDocReachesCSharpSummaryAndEscapesXml)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerFieldSummary"));
    const fs::path include = scratch.Path() / "Modules" / "Probe" / "Include" / "Probe";
    fs::create_directories(include);
    std::ofstream(include / "ProbeScriptApi.h", std::ios::binary)
        << "#pragma once\n"
        << "namespace GameEngine::Probe::Script\n"
        << "{\n"
        << "/// Distance attenuation settings.\n"
        << "// @ge-script\n"
        << "struct Falloff\n"
        << "{\n"
        << "    /// Distance in meters; must be > 0 & < max.\n"
        << "    float minDistance = 1.0f;\n"
        << "    /// Steepness multiplier.\n"
        << "    ///\n"
        << "    /// Clamped to at least 0.\n"
        << "    float rolloff = 1.0f;\n"
        << "    float weight = 0.5f;\n"
        << "};\n"
        << "} // namespace GameEngine::Probe::Script\n";
    const fs::path apiDir = scratch.Path() / "api";
    const fs::path csharpDir = scratch.Path() / "csharp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(scratch.Path() / "Modules"), "--emit-api", Utf8Text(apiDir), "--emit-csharp",
         Utf8Text(csharpDir)},
        out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    const std::string text = ReadFile(csharpDir / "Probe.g.cs");
    EXPECT_NE(std::string::npos,
              text.find("        /// <summary>\n"
                        "        /// Distance in meters; must be &gt; 0 &amp; &lt; max.\n"
                        "        /// </summary>\n"
                        "        [FieldOffset(0)]\n"
                        "        public float MinDistance = 1f;\n"))
        << text;
    EXPECT_NE(std::string::npos,
              text.find("        /// <summary>\n"
                        "        /// Steepness multiplier.\n"
                        "        /// Clamped to at least 0.\n"
                        "        /// </summary>\n"
                        "        [FieldOffset(4)]\n"
                        "        public float Rolloff = 1f;\n"))
        << text;
    EXPECT_NE(std::string::npos,
              text.find("        public float Rolloff = 1f;\n"
                        "        [FieldOffset(8)]\n"
                        "        public float Weight = 0.5f;\n"))
        << text;
}
