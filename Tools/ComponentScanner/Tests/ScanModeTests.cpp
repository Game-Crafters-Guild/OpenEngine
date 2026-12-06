// The user modes end to end: --detect-base registers inheritors with include paths relative
// to the scanned root and warns about a component stranded in a .cpp;
// --detect-system-base emits the system registration TU. The expected files are the
// generator's committed output for Fixtures/UserScan.
#include "ComponentScanner.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace GameEngine::ComponentScanner;
namespace fs = std::filesystem;

namespace
{

std::string ReadFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

const fs::path kFixture = fs::path(GE_COMPONENT_SCANNER_FIXTURES_DIR) / "UserScan";

// The path as the UTF-8 text Run takes.
std::string Utf8Text(const fs::path& path)
{
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

} // namespace

TEST(ScanMode, DetectBaseRegistersInheritorsRelativeToTheScannedRoot)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerUser"));
    const fs::path outPath = scratch.Path() / "UserComponentReflection.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", (kFixture / "Components").string(), "--out", outPath.string(), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_EQ(ReadFile(kFixture / "Expected" / "UserComponentReflection.gen.cpp"), ReadFile(outPath));
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=2 skipped=0 sourcewarnings=1"));
    EXPECT_NE(std::string::npos, err.str().find("warning: 'Stray' inherits ComponentBase in"));
}

TEST(ScanMode, DetectSystemBaseEmitsTheSystemRegistrationUnit)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerSystem"));
    const fs::path outPath = scratch.Path() / "UserSystemRegistration.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", (kFixture / "Components").string(), "--out", outPath.string(), "--detect-system-base", "SystemBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_EQ(ReadFile(kFixture / "Expected" / "UserSystemRegistration.gen.cpp"), ReadFile(outPath));
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary systems=2"));
}

TEST(ScanMode, BadUsageIsReportedWithExitCodeTwo)
{
    std::ostringstream out;
    std::ostringstream err;
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--bogus"}, out, err));
    EXPECT_NE(std::string::npos, err.str().find("Unknown argument: --bogus"));

    err.str("");
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--in"}, out, err));
    EXPECT_NE(std::string::npos, err.str().find("Missing value for --in"));

    err.str("");
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--in", (kFixture / "Components").string(), "--emit-dts", "x.d.ts", "--detect-system-base", "SystemBase"}, out, err));
    EXPECT_NE(std::string::npos, err.str().find("do not apply with --detect-system-base"));

    err.str("");
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--in", (kFixture / "DoesNotExist").string()}, out, err));
    EXPECT_NE(std::string::npos, err.str().find("Input directory does not exist"));
}

// The arguments are UTF-8 on every platform: a project under a folder the Windows ANSI code
// page cannot spell still scans.
TEST(ScanMode, ScansARootWhosePathIsNotAscii)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerUtf8"));
    const fs::path root = scratch.Path() / fs::path(u8"プロジェクト") / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Speed.h", std::ios::binary) << "struct Speed : ECS::ComponentBase { float Value; };\n";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(root.parent_path() / "Out.gen.cpp"), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=1 skipped=0"));
    EXPECT_TRUE(fs::exists(root.parent_path() / "Out.gen.cpp"));
}

// A game's own component with an AssetRef<...> field reflects; any other templated field still
// skips its struct with the reason.
TEST(ScanMode, DetectBaseReflectsAnAssetRefFieldAndSkipsOtherTemplates)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerAssetRef"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Pickup.h", std::ios::binary)
        << "struct Pickup : ECS::ComponentBase { GameEngine::Components::AssetRef<AssetType::Audio> Sound; float Radius = 1.0f; };\n"
           "struct Stack : ECS::ComponentBase { Handle<int> Top; };\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=1 skipped=1")) << out.str();
    EXPECT_NE(std::string::npos, ReadFile(outPath).find("GE_REGISTER_COMPONENT_FIELD(Pickup, Sound)"));
    EXPECT_NE(std::string::npos, out.str().find("Stack [Pickup.h] -- field 'Top' type 'Handle<int>' is templated")) << out.str();
}

// A game's component naming an enum the game declares in a header outside the scanned folder, under
// an include root it passes, gets the enum's name table the same way an engine component does.
TEST(ScanMode, DetectBaseResolvesAnEnumFromAnIncludedHeaderUnderAnIncludeRoot)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerEnumRoot"));
    const fs::path root = scratch.Path() / "Components";
    const fs::path includeRoot = scratch.Path() / "Include";
    fs::create_directories(root);
    fs::create_directories(includeRoot / "Shared");
    std::ofstream(includeRoot / "Shared" / "Faction.h", std::ios::binary)
        << "#pragma once\nnamespace Game { enum class Faction : uint8 { Neutral = 0, Raiders = 2 }; }\n";
    std::ofstream(root / "Allegiance.h", std::ios::binary)
        << "#include \"Shared/Faction.h\"\nstruct Allegiance : ECS::ComponentBase { Game::Faction Side = Game::Faction::Neutral; };\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", Utf8Text(root), "--enum-include-root", Utf8Text(includeRoot),
                                                            "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"},
                                                           out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    const std::string generated = ReadFile(outPath);
    EXPECT_NE(std::string::npos, generated.find("GE_REFLECT_ENUM_TABLE_VALUE(\"Raiders\", 2)")) << generated;
    EXPECT_NE(std::string::npos, generated.find("GE_REFLECT_ENUM_FIELD(Allegiance, Side, Faction)")) << generated;
}

// A marker warning in an included enum header names that header and its line, not the component header.
TEST(ScanMode, MarkerWarningInAnIncludedHeaderNamesThatHeaderAndLine)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerEnumWarn"));
    const fs::path root = scratch.Path() / "Components";
    const fs::path includeRoot = scratch.Path() / "Include";
    fs::create_directories(root);
    fs::create_directories(includeRoot / "Shared");
    std::ofstream(includeRoot / "Shared" / "Faction.h", std::ios::binary)
        << "#pragma once\nnamespace Game { enum class Faction : uint8 {\n    Neutral = 0, ///< @ge-label Nobody\n"
           "    Raiders = 2 }; }\n";
    std::ofstream(root / "Allegiance.h", std::ios::binary)
        << "#include \"Shared/Faction.h\"\nstruct Allegiance : ECS::ComponentBase { Game::Faction Side = Game::Faction::Neutral; };\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", Utf8Text(root), "--enum-include-root", Utf8Text(includeRoot),
                                                            "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"},
                                                           out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, err.str().find("Faction.h:3: a marker in a documentation comment")) << err.str();
}

// A struct that a field of another component holds (one value, an array, or a chain of `using`
// aliases) is an element: it registers with no Add Component creator and is typed NoAdd, with no
// marker. The owner may be a skipped component (here one with a field-injection macro).
TEST(ScanMode, AStructAComponentFieldHoldsIsNotAddable)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerElement"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Route.h", std::ios::binary) << "namespace GameEngine::Components {\n"
                                                         "struct DayKeys { float Noon; };\n"
                                                         "struct Stop { uint32 Index; };\n"
                                                         "struct Rule { uint32 Mask; };\n"
                                                         "struct Gate { uint32 Width; };\n"
                                                         "using RouteGate = Gate;\n"
                                                         "using ExitGate = RouteGate;\n"
                                                         "struct Route { DayKeys Keys; Stop Stops[4] = {}; ExitGate Exit; float Speed; };\n"
                                                         "struct RuleSet {\n"
                                                         "    GE_RULE_FIELDS\n"
                                                         "    bool Armed = false;\n"
                                                         "    Rule Rules[2] = {};\n"
                                                         "};\n"
                                                         "}\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    const fs::path dtsPath = scratch.Path() / "components.d.ts";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--emit-dts", Utf8Text(dtsPath)}, out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=5 skipped=1")) << out.str();
    const std::string generated = ReadFile(outPath);
    for (const char* element : {"DayKeys", "Stop", "Rule", "Gate"})
        EXPECT_NE(std::string::npos, generated.find(std::string("GE_REGISTER_COMPONENT_END_NO_ADD(GameEngine::Components::") + element + ")"))
            << element << "\n" << generated;
    EXPECT_NE(std::string::npos, generated.find("GE_REGISTER_COMPONENT_END(GameEngine::Components::Route)")) << generated;
    const std::string dts = ReadFile(dtsPath);
    EXPECT_NE(std::string::npos, dts.find("export declare const Stop: ComponentType<Stop> & NoAdd;")) << dts;
    EXPECT_NE(std::string::npos, dts.find("export declare const Route: ComponentType<Route>;")) << dts;
}

// An alias declared with two targets names neither: a field that names it marks no struct.
TEST(ScanMode, AFieldThatNamesAnAmbiguousAliasMarksNoElement)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerAmbiguous"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Lamp.h", std::ios::binary) << "namespace GameEngine::Components { struct Lamp { float Glow; }; }\n"
                                                        "namespace Indoor { using Fixture = GameEngine::Components::Lamp; }\n";
    std::ofstream(root / "Square.h", std::ios::binary) << "namespace GameEngine::Components {\n"
                                                          "struct Post { float Height; };\n"
                                                          "using Fixture = Post;\n"
                                                          "struct Square { Fixture Corner; float Size; };\n"
                                                          "}\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", Utf8Text(root), "--out", Utf8Text(outPath)}, out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    const std::string generated = ReadFile(outPath);
    for (const char* component : {"Lamp", "Post", "Square"})
        EXPECT_NE(std::string::npos, generated.find(std::string("GE_REGISTER_COMPONENT_END(GameEngine::Components::") + component + ")"))
            << component << "\n" << generated;
}

// A game's component that another game component holds is not addable either, and the summary
// counts it for the editor's log. A struct registered with GE_REGISTER_COMPONENT, with no
// ComponentBase, is not the scanner's, so a field that holds it leaves it addable.
TEST(ScanMode, DetectBaseRegistersAHeldComponentAsNotAddable)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerHeld"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Spawner.h", std::ios::binary) << "struct EnemyHealth : ECS::ComponentBase { float Current = 100.0f; };\n"
                                                           "struct Armor { float Value = 1.0f; };\n"
                                                           "GE_REGISTER_COMPONENT(Armor, Value);\n"
                                                           "struct Spawner : ECS::ComponentBase { EnemyHealth Template; Armor Plate; };\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"}, out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=2 skipped=0 sourcewarnings=0 elements=1"))
        << out.str();
    const std::string generated = ReadFile(outPath);
    EXPECT_NE(std::string::npos, generated.find("GE_REGISTER_COMPONENT_END_NO_ADD(EnemyHealth)")) << generated;
    EXPECT_NE(std::string::npos, generated.find("GE_REGISTER_COMPONENT_END(Spawner)")) << generated;
    EXPECT_EQ(std::string::npos, generated.find("(Armor)")) << generated;
}

// A vertical tab and a form feed are C++ white space: around the words of an #include line they go, and the
// included header's enum gets its name table.
TEST(ScanMode, AnIncludeLineWithVerticalTabsAndFormFeedsIsFollowed)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerIncludeBlanks"));
    const fs::path root = scratch.Path() / "Components";
    const fs::path includeRoot = scratch.Path() / "Include";
    fs::create_directories(root);
    fs::create_directories(includeRoot / "Shared");
    std::ofstream(includeRoot / "Shared" / "Faction.h", std::ios::binary)
        << "#pragma once\nnamespace Game { enum class Faction : uint8 { Neutral = 0, Raiders = 2 }; }\n";
    std::ofstream(root / "Allegiance.h", std::ios::binary)
        << "\v#\finclude\v\"Shared/Faction.h\"\f\nstruct Allegiance : ECS::ComponentBase { Game::Faction Side = Game::Faction::Neutral; };\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", Utf8Text(root), "--enum-include-root", Utf8Text(includeRoot),
                                                            "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"},
                                                           out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    const std::string generated = ReadFile(outPath);
    EXPECT_NE(std::string::npos, generated.find("GE_REFLECT_ENUM_FIELD(Allegiance, Side, Faction)")) << generated;
}

// A vertical tab and a form feed are C++ white space: around an alias's target they go, so a field that names the
// alias holds the struct, and the struct is not addable.
TEST(ScanMode, AnAliasTargetBetweenVerticalTabsAndFormFeedsNamesItsStruct)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerAliasBlanks"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Route.h", std::ios::binary) << "namespace GameEngine::Components {\n"
                                                         "struct Gate { uint32 Width; };\n"
                                                         "using RouteGate =\vGate\f;\n"
                                                         "struct Route { RouteGate Exit; float Speed; };\n"
                                                         "}\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", Utf8Text(root), "--out", Utf8Text(outPath)}, out, err);

    ASSERT_EQ(0, exitCode) << err.str();
    const std::string generated = ReadFile(outPath);
    EXPECT_NE(std::string::npos, generated.find("GE_REGISTER_COMPONENT_END_NO_ADD(GameEngine::Components::Gate)")) << generated;
}

// A vertical tab before the template argument of an AssetRef is C++ white space: the field still reflects.
TEST(ScanMode, AnAssetRefWithAVerticalTabBeforeItsArgumentReflects)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerAssetRefBlanks"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Pickup.h", std::ios::binary)
        << "struct Pickup : ECS::ComponentBase { GameEngine::Components::AssetRef\v<AssetType::Audio> Sound; };\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=1 skipped=0")) << out.str();
}
