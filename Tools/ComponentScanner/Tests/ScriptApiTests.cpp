// The script API scan end to end (--emit-api): the per-module description of a fixture tree
// with every kind of the table, and the named refusal of each declaration the vocabulary does
// not allow. The expected files are the scanner's committed output for Fixtures/ScriptApi/Good.
#include "ApiJsonEmitter.h"
#include "ApiKindResolver.h"
#include "ApiMarkerLines.h"
#include "ComponentScanner.h"
#include "FunctionParser.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string_view>

namespace fs = std::filesystem;

namespace
{

const fs::path kFixture = fs::path(GE_COMPONENT_SCANNER_FIXTURES_DIR) / "ScriptApi";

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

// Every .json file of a directory, by file name.
std::map<std::string, std::string> JsonFiles(const fs::path& dir)
{
    std::map<std::string, std::string> files;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        if (it->path().extension() == ".json")
            files[Utf8Text(it->path().filename())] = ReadFile(it->path());
    return files;
}

std::string ScanProbeDescription(const std::string& headerText, const char* tag)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory(tag));
    const fs::path include = scratch.Path() / "Modules" / "Probe" / "Include" / "Probe";
    fs::create_directories(include);
    std::ofstream(include / "ProbeScriptApi.h", std::ios::binary) << headerText;
    const fs::path apiDir = scratch.Path() / "engine-api";
    std::ostringstream out;
    std::ostringstream err;
    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(scratch.Path() / "Modules"), "--emit-api", Utf8Text(apiDir)}, out, err);
    EXPECT_EQ(0, exitCode) << err.str();
    return ReadFile(apiDir / "Probe.json");
}

std::string HashFieldInJson(const std::string& json)
{
    constexpr std::string_view kHashKey = "\"hash\": \"";
    const std::size_t key = json.find(kHashKey);
    if (key == std::string::npos)
        return {};
    const std::size_t start = key + kHashKey.size();
    return json.substr(start, json.find('"', start) - start);
}

struct Refusal
{
    const char* Case;
    const char* Modules; // the module tree inside the case, "" for the case folder itself
    const char* Search;  // a search root inside the case, or nullptr
    const char* File;    // inside the case folder
    int Line;
    const char* Message;
};

void PrintTo(const Refusal& refusal, std::ostream* os)
{
    *os << refusal.Case;
}

const Refusal kRefusals[] = {
    {"Overload", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 14,
     "`Play` overloads the marked function of line 10. Fix: give each function its own name"},
    {"VectorParameter", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "parameter `sounds`: `std::vector<std::int32_t>` is a standard container, which cannot cross. Fix: take "
     "std::span<const T> for a list, or std::string_view for text"},
    {"IfdefGroup", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 11,
     "the marked declaration is inside the `#ifdef _WIN32` group of line 8, and the description is the same on every "
     "platform. Fix: move the declaration out of the group; a platform difference belongs in the function body"},
    {"MarkerAboveBlankLine", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 9,
     "the marker has no declaration directly below it: a blank line ends the run. Fix: put the marker on the line "
     "directly above the declaration, or delete it"},
    {"EnumWithoutUnderlyingType", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "the enum class `Mode` has no explicit underlying type. Fix: write one: `enum class Mode : std::uint8_t`"},
    {"RecordUnknownField", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 13,
     "field `offset`: `glm::vec3` is not in the kinds. Fix: use a kind of the table "
     "(docs/contributing/script-api-markers.mdx), or mark the type in this module's <Module>ScriptApi.h: a struct or an "
     "enum class with // @ge-script, a handle alias with // @ge-script-handle"},
    {"MarkerOutsideScriptApi", "", nullptr, "Bad/Include/Bad/Sound.h", 9,
     "a script marker outside a Bad script API header. Fix: move the declaration to Include/Bad/BadScriptApi.h (or "
     "another Include/Bad/*ScriptApi.h); only those headers are read for script markers"},
    {"Template", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "a template cannot be bound. Fix: declare one function per type it serves, each with its own name"},
    {"InstanceMethod", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 12,
     "`const` after the parameter list makes this a member function the binding cannot call. Fix: declare a free "
     "function whose first parameter is the object, marked @ge-context"},
    {"Ambiguous", "", nullptr, "Gamma/Include/Gamma/GammaScriptApi.h", 10,
     "parameter `hit`: `Hit` names Alpha.Hit and Beta.Hit. Fix: qualify the name (`GameEngine::Alpha::Script::Hit` or "
     "`GameEngine::Beta::Script::Hit`), or rename one of the types"},
    {"AmbiguousThree", "", nullptr, "Gamma/Include/Gamma/GammaScriptApi.h", 10,
     "parameter `hit`: `Hit` names Alpha.Hit, Beta.Hit and Delta.Hit. Fix: qualify the name "
     "(`GameEngine::Alpha::Script::Hit`, `GameEngine::Beta::Script::Hit` or `GameEngine::Delta::Script::Hit`), or "
     "rename one of the types"},
    {"TripleSlash", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 8,
     "a marker on a `///` line is documentation. Fix: write the marker on its own `//` line"},
    {"MisspelledMarker", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 8,
     "`@ge-any-thead` is not a script API marker. Fix: use one of the markers: @ge-script, @ge-script-handle, @ge-script-event, "
     "@ge-script-try, @ge-context, @ge-engine-thread, @ge-any-thread, @ge-script-flags"},
    {"SearchRoot", "Modules", "Search", "Search/Core/Application.h", 9,
     "a script marker outside a module's script API header. Fix: move the declaration to a module's "
     "Include/<Module>/<Module>ScriptApi.h"},
    {"DefaultOutOfRange", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "parameter `scale`: the default `1e400` is outside the range of the parameter's kind. Fix: write a value the kind "
     "can hold"},
    {"MatrixInitializer", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 12,
     "the matrix field `matrix` has an initializer the description cannot read. Fix: leave the field without an "
     "initializer (the identity)"},
    {"WorldPositionInitializer", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 12,
     "the world position field `at` has an initializer that the C# WorldPosition cannot take. Fix: leave the field "
     "without an "
     "initializer (the origin)"},
    {"TextViewReturn", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "return type: a returned `std::string_view` can outlive the text it views. Fix: return std::string"},
    {"SpanCountReturn", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "a function that writes a span returns the number of results, as std::int32_t. Fix: return std::int32_t: the number "
     "of results there are, which is more than the span holds when it is too short"},
    {"PointerOut", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "parameter `value`: `float*` is an address. Fix: take T& for the value the function writes"},
    {"QualifiedHandleName", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "the alias has no plain name. Fix: write `using Name = StrongHandle<NameTag>;`"},
    {"FlagsOnStruct", "", nullptr, "Bad/Include/Bad/BadScriptApi.h", 10,
     "@ge-script-flags marks an enum class whose values combine with |. Fix: remove it, or put it on a marked enum class"},
    {"DuplicateModule", "", nullptr, "Beta/Include/Beta/SoundScriptApi.h", 1,
     "the script module `Sound` is already declared by Alpha/SoundScriptApi.h. Fix: rename one of the headers: each "
     "<Name>ScriptApi.h is the <Name> script module"},
};

class ScriptApiRefusal : public testing::TestWithParam<Refusal>
{
};

} // namespace

// One file per script module, named by its header: Events/ClockScriptApi.h is the Clock module.
TEST(ScriptApi, DescribesEveryKindOfTheTableOneFilePerModule)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerApi"));
    const fs::path apiDir = scratch.Path() / "engine-api";
    fs::create_directories(apiDir);
    std::ofstream(apiDir / "Removed.json") << "{}";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(kFixture / "Good"), "--emit-api", Utf8Text(apiDir)}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_EQ(JsonFiles(kFixture / "Expected"), JsonFiles(apiDir));
    EXPECT_NE(std::string::npos,
              out.str().find("ComponentScanner.api modules=5 functions=15 records=6 enums=1 handles=2 events=1 refused=0"));
}

TEST_P(ScriptApiRefusal, NamesTheLineAndTheFixAndWritesNothing)
{
    const Refusal& refusal = GetParam();
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerApiRefusal"));
    const fs::path apiDir = scratch.Path() / "engine-api";
    const fs::path tree = kFixture / "Refusals" / refusal.Case;
    std::vector<std::string> args{"--api-modules", Utf8Text(tree / refusal.Modules), "--emit-api", Utf8Text(apiDir)};
    if (refusal.Search != nullptr)
        args.insert(args.end(), {"--api-search", Utf8Text(tree / refusal.Search)});
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(args, out, err);

    const std::string expected =
        "error: " + Utf8Text(tree / refusal.File) + ":" + std::to_string(refusal.Line) + ": " + refusal.Message + "\n";
    EXPECT_EQ(1, exitCode);
    EXPECT_EQ(expected + "The script API description cannot be generated; nothing was written.\n", err.str());
    EXPECT_FALSE(fs::exists(apiDir));
}

INSTANTIATE_TEST_SUITE_P(Fixtures, ScriptApiRefusal, testing::ValuesIn(kRefusals),
                         [](const testing::TestParamInfo<Refusal>& info) { return std::string(info.param.Case); });

// A module's hash holds the size of an entity, so the binding table refuses a binding built for another width.
TEST(ScriptApi, TheModuleHashHoldsTheSizeOfAnEntity)
{
    using namespace GameEngine::ComponentScanner;
    ApiFunction function;
    function.Name = "Push";
    function.CppName = "GameEngine::Probe::Script::Push";
    function.Params.push_back({"entity", ApiType{ApiKind::Entity, {}, {}}, false, std::nullopt});
    ApiModule module;
    module.Name = "Probe";
    module.Functions.push_back(function);

    const std::string entityKey = "entity:Entity[" + std::to_string(ApiKindResolver::SizeOf(ApiKind::Entity)) + "]";
    EXPECT_NE(std::string::npos, ApiJsonEmitter::ModuleHashInput(module).find(entityKey)) << ApiJsonEmitter::ModuleHashInput(module);
}

TEST(ScriptApi, RunsAsItsOwnInvocation)
{
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--emit-api", "engine-api"}, out, err));
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--api-modules", Utf8Text(kFixture / "Good"), "--emit-api", "engine-api",
                                                    "--in", Utf8Text(kFixture)},
                                                   out, err));
    EXPECT_NE(std::string::npos, err.str().find("--emit-api <dir> takes --api-modules <dir>"));
}

// A vertical tab and a form feed are C++ white space: a line of markers between them is a comment-only marker line,
// and a doc line between them keeps its words.
TEST(ScriptApi, MarkerAndDocLinesBetweenVerticalTabsAndFormFeedsAreRead)
{
    using namespace GameEngine::ComponentScanner;
    const LineMarkers line = ApiMarkerLines::ReadLine("\f//\v@ge-script\f@ge-context\v");
    EXPECT_TRUE(line.CommentOnly);
    EXPECT_EQ((std::vector<Marker>{Marker::Script, Marker::Context}), line.Markers);
    EXPECT_EQ("Fills a value.\nAnd more.", ApiMarkerLines::JoinDoc({"\vFills a value.\f", "\f\v", "\vAnd more.\f"}));
}

// A vertical tab and a form feed are C++ white space: around a parameter's type and its `const` and `&` they go.
TEST(ScriptApi, AParameterTypeBetweenVerticalTabsAndFormFeedsResolves)
{
    using namespace GameEngine::ComponentScanner;
    const std::vector<ApiNamedType> named;
    DeclarationProblem problem;
    const std::optional<ApiParamShape> shape =
        ApiKindResolver::ResolveParameter("\vconst\ffloat\v&\f", ApiLookup{named, "GameEngine::Probe::Script"}, problem);
    ASSERT_TRUE(shape.has_value()) << problem.Problem;
    EXPECT_EQ(ApiKind::Float, shape->Type.Kind);
    EXPECT_FALSE(shape->Out);
}

// `const` is a whole word: a span of a type whose name only starts with those letters is a span the function writes,
// and the name keeps all its letters.
TEST(ScriptApi, ASpanOfATypeWhoseNameStartsWithConstIsWritten)
{
    using namespace GameEngine::ComponentScanner;
    const std::vector<ApiNamedType> named{{ApiKind::Record, "Probe.Value", "GameEngine::Probe::Script::constants::Value"}};
    const ApiLookup lookup{named, "GameEngine::Probe::Script"};
    for (const std::string_view text : {"std::span<constants::Value>", "std::span<const constants::Value>"})
    {
        DeclarationProblem problem;
        const std::optional<ApiParamShape> shape = ApiKindResolver::ResolveParameter(text, lookup, problem);
        ASSERT_TRUE(shape.has_value()) << text << ": " << problem.Problem;
        ASSERT_EQ(ApiKind::Span, shape->Type.Kind) << text;
        ASSERT_EQ(1u, shape->Type.Element.size()) << text;
        EXPECT_EQ("Probe.Value", shape->Type.Element[0].TypeId) << text;
        EXPECT_EQ(text == "std::span<constants::Value>", shape->Out) << text;
    }
}

// `const` followed by any C++ white space, by `::` or by nothing is read as const. The parameter reader turns a tab or a
// new line into one space before the span reader runs, so those two cases pin the whole path from the parameter text.
TEST(ScriptApi, ASpanElementConstBeforeWhiteSpaceScopeOrTheEndIsRead)
{
    using namespace GameEngine::ComponentScanner;
    const std::vector<ApiNamedType> named{{ApiKind::Record, "Probe.Value", "GameEngine::Probe::Script::Value"}};
    const ApiLookup lookup{named, "GameEngine::Probe::Script"};
    {
        // A rooted name has no space after `const` once the text is collapsed: "const::GameEngine::...".
        DeclarationProblem problem;
        const std::optional<ApiParamShape> shape =
            ApiKindResolver::ResolveParameter("std::span<const ::GameEngine::Probe::Script::Value>", lookup, problem);
        ASSERT_TRUE(shape.has_value()) << problem.Problem;
        EXPECT_EQ("Probe.Value", shape->Type.Element.at(0).TypeId);
        EXPECT_FALSE(shape->Out);
    }
    for (const std::string_view text : {"std::span<const\tfloat>", "std::span<const\nfloat>"})
    {
        DeclarationProblem problem;
        const std::optional<ApiParamShape> shape = ApiKindResolver::ResolveParameter(text, lookup, problem);
        ASSERT_TRUE(shape.has_value()) << problem.Problem;
        EXPECT_EQ(ApiKind::Float, shape->Type.Element.at(0).Kind);
        EXPECT_FALSE(shape->Out);
    }
    // A span of `const` alone is read only, so the element it names is empty.
    DeclarationProblem problem;
    EXPECT_FALSE(ApiKindResolver::ResolveParameter("std::span<const>", lookup, problem).has_value());
    EXPECT_EQ("`` is not in the kinds", problem.Problem);
}

// A `const` after the element type also makes the span read only.
TEST(ScriptApi, ASpanElementWithATrailingConstIsReadOnly)
{
    using namespace GameEngine::ComponentScanner;
    const std::vector<ApiNamedType> named{{ApiKind::Record, "Probe.Value", "GameEngine::Probe::Script::constants::Value"},
                                          {ApiKind::Record, "Probe.Nonconst", "GameEngine::Probe::Script::Nonconst"}};
    const ApiLookup lookup{named, "GameEngine::Probe::Script"};
    for (const auto& [text, kind] : {std::pair<std::string_view, ApiKind>{"std::span<float const>", ApiKind::Float},
                                     std::pair<std::string_view, ApiKind>{"std::span<constants::Value const>", ApiKind::Record}})
    {
        DeclarationProblem problem;
        const std::optional<ApiParamShape> shape = ApiKindResolver::ResolveParameter(text, lookup, problem);
        ASSERT_TRUE(shape.has_value()) << text << ": " << problem.Problem;
        ASSERT_EQ(ApiKind::Span, shape->Type.Kind) << text;
        EXPECT_EQ(kind, shape->Type.Element.at(0).Kind) << text;
        EXPECT_FALSE(shape->Out) << text;
    }
    // A name that only ends in the letters `const` is a span the function writes, and the name keeps all its letters.
    DeclarationProblem problem;
    const std::optional<ApiParamShape> shape = ApiKindResolver::ResolveParameter("std::span<Nonconst>", lookup, problem);
    ASSERT_TRUE(shape.has_value()) << problem.Problem;
    EXPECT_EQ("Probe.Nonconst", shape->Type.Element.at(0).TypeId);
    EXPECT_TRUE(shape->Out);
}

// A vertical tab and a form feed are C++ white space: around a handle alias's name and target they go.
TEST(ScriptApi, AHandleAliasBetweenVerticalTabsAndFormFeedsIsRead)
{
    using namespace GameEngine::ComponentScanner;
    DeclarationProblem problem;
    const std::optional<ParsedAlias> alias =
        FunctionParser::ParseAlias("\vusing\fVoice\v=\fStrongHandle<VoiceTag>\v;\n", 1, problem);
    ASSERT_TRUE(alias.has_value()) << problem.Problem;
    EXPECT_EQ("Voice", alias->Name);
    EXPECT_EQ("StrongHandle<VoiceTag>", alias->Target);
}

// A word that starts with `operator` makes the declaration an operator, which is refused.
TEST(ScriptApi, AnOperatorDeclarationIsRefusedAsAnOperator)
{
    using namespace GameEngine::ComponentScanner;
    DeclarationProblem problem;
    EXPECT_FALSE(FunctionParser::ParseFunction("bool operator==(std::int32_t a, std::int32_t b);\n", 0, problem).has_value());
    EXPECT_EQ("an operator or a friend declaration cannot be bound", problem.Problem);
}

// The words of a return type keep one space between each pair, and `static` and `inline` go.
TEST(ScriptApi, AReturnTypeOfSeveralWordsKeepsOneSpaceBetweenThem)
{
    using namespace GameEngine::ComponentScanner;
    DeclarationProblem problem;
    const std::optional<ParsedFunction> function =
        FunctionParser::ParseFunction("static inline unsigned \t long  long Count();\n", 0, problem);
    ASSERT_TRUE(function.has_value()) << problem.Problem;
    EXPECT_EQ("unsigned long long", function->ReturnType);
    EXPECT_EQ("Count", function->Name);
}

// A tail that starts with `->` after the parameter list is a trailing return type, which is refused.
TEST(ScriptApi, ATrailingReturnTypeIsRefusedAsATrailingReturnType)
{
    using namespace GameEngine::ComponentScanner;
    DeclarationProblem problem;
    EXPECT_FALSE(FunctionParser::ParseFunction("float Get() -> float;\n", 0, problem).has_value());
    EXPECT_EQ("a trailing return type cannot be bound", problem.Problem);
}

// A vertical tab and a form feed are C++ white space: a field's and a parameter's default between them keep their
// value in the description.
TEST(ScriptApi, DefaultsBetweenVerticalTabsAndFormFeedsKeepTheirValue)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerApiBlanks"));
    const fs::path include = scratch.Path() / "Modules" / "Probe" / "Include" / "Probe";
    fs::create_directories(include);
    std::ofstream(include / "ProbeScriptApi.h", std::ios::binary) << "#pragma once\n"
                                                                     "namespace GameEngine::Probe::Script\n"
                                                                     "{\n"
                                                                     "/// A gain.\n"
                                                                     "// @ge-script\n"
                                                                     "struct Gain\n"
                                                                     "{\n"
                                                                     "    float value =\v1.5f\f;\n"
                                                                     "};\n"
                                                                     "/// Sets the gain.\n"
                                                                     "// @ge-script\n"
                                                                     "void SetGain(float gain =\f2.5f\v);\n"
                                                                     "} // namespace GameEngine::Probe::Script\n";
    const fs::path apiDir = scratch.Path() / "engine-api";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(scratch.Path() / "Modules"), "--emit-api", Utf8Text(apiDir)}, out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    const std::string description = ReadFile(apiDir / "Probe.json");
    EXPECT_NE(std::string::npos, description.find("\"default\": \"1.5\"")) << description;
    EXPECT_NE(std::string::npos, description.find("\"default\": \"2.5\"")) << description;
}

// A line of vertical tabs and form feeds is a blank line: a marker above it has no declaration and is refused.
TEST(ScriptApi, AMarkerAboveALineOfVerticalTabsAndFormFeedsIsRefused)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerApiBlankLine"));
    const fs::path include = scratch.Path() / "Modules" / "Probe" / "Include" / "Probe";
    fs::create_directories(include);
    std::ofstream(include / "ProbeScriptApi.h", std::ios::binary) << "#pragma once\n"
                                                                     "namespace GameEngine::Probe::Script\n"
                                                                     "{\n"
                                                                     "/// Plays a sound.\n"
                                                                     "// @ge-script\n"
                                                                     "\v\f\n"
                                                                     "void Play(std::int32_t sound);\n"
                                                                     "} // namespace GameEngine::Probe::Script\n";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--api-modules", Utf8Text(scratch.Path() / "Modules"), "--emit-api", Utf8Text(scratch.Path() / "engine-api")}, out, err);

    EXPECT_EQ(1, exitCode);
    EXPECT_NE(std::string::npos, err.str().find("ProbeScriptApi.h:5: the marker has no declaration directly below it: a blank line "
                                                "ends the run"))
        << err.str();
}

// A record field's leading /// lines reach the description as "doc", blank-line-separated and plain //
// comments do not, undocumented fields omit "doc", and field docs do not alter the module ABI hash.
TEST(ScriptApi, RecordFieldsCarryTheirDocInTheDescriptionAndIgnoreUnattachedComments)
{
    const std::string documented = ScanProbeDescription("#pragma once\n"
                                                        "namespace GameEngine::Probe::Script\n"
                                                        "{\n"
                                                        "/// Distance attenuation settings.\n"
                                                        "// @ge-script\n"
                                                        "struct Falloff\n"
                                                        "{\n"
                                                        "    /// Distance in meters; finite and > 0 & < max.\n"
                                                        "    float minDistance = 1.0f;\n"
                                                        "    /// Steepness multiplier for the curve.\n"
                                                        "    ///\n"
                                                        "    /// Clamped to at least 0.\n"
                                                        "    float rolloff = 1.0f;\n"
                                                        "    /// Separated by a blank line.\n"
                                                        "\n"
                                                        "    // Plain comment.\n"
                                                        "    bool enabled = true;\n"
                                                        "    float weight = 0.5f;\n"
                                                        "};\n"
                                                        "} // namespace GameEngine::Probe::Script\n",
                                                        "ComponentScannerFieldDoc");

    const std::string undocumented = ScanProbeDescription("#pragma once\n"
                                                          "namespace GameEngine::Probe::Script\n"
                                                          "{\n"
                                                          "/// Distance attenuation settings.\n"
                                                          "// @ge-script\n"
                                                          "struct Falloff\n"
                                                          "{\n"
                                                          "    float minDistance = 1.0f;\n"
                                                          "    float rolloff = 1.0f;\n"
                                                          "    bool enabled = true;\n"
                                                          "    float weight = 0.5f;\n"
                                                          "};\n"
                                                          "} // namespace GameEngine::Probe::Script\n",
                                                          "ComponentScannerNoFieldDoc");

    EXPECT_NE(std::string::npos, documented.find("\"doc\": \"Distance in meters; finite and > 0 & < max.\"")) << documented;
    EXPECT_NE(std::string::npos, documented.find("\"doc\": \"Steepness multiplier for the curve.\\nClamped to at least 0.\""))
        << documented;
    EXPECT_EQ(std::string::npos, documented.find("Separated by a blank line")) << documented;
    EXPECT_EQ(std::string::npos, documented.find("Plain comment")) << documented;

    constexpr std::string_view kDocKey = "\"doc\":";
    std::size_t docCount = 0;
    for (std::size_t pos = 0; (pos = documented.find(kDocKey, pos)) != std::string::npos; pos += kDocKey.size())
        ++docCount;
    EXPECT_EQ(3u, docCount) << "one doc on the record and two on its documented fields\n" << documented;

    const std::string documentedHash = HashFieldInJson(documented);
    ASSERT_FALSE(documentedHash.empty());
    EXPECT_EQ(HashFieldInJson(undocumented), documentedHash) << "field docs must not change the ABI hash";
}
