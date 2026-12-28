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

// The path as the scanner prints it: UTF-8 with '/' on every platform.
std::string PathText(const fs::path& path)
{
    const std::u8string text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

// A committed output of the fixture. "{components}" in it is the scanned root, which the #line directives name.
std::string ExpectedFile(const char* name)
{
    constexpr std::string_view kComponents = "{components}";
    std::string expected = ReadFile(kFixture / "Expected" / name);
    for (std::size_t at = expected.find(kComponents); at != std::string::npos; at = expected.find(kComponents))
        expected.replace(at, kComponents.size(), PathText(kFixture / "Components"));
    return expected;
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
    EXPECT_EQ(ExpectedFile("UserComponentReflection.gen.cpp"), ReadFile(outPath));
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=2 skipped=0 elements=0"));
    EXPECT_EQ("warning: " + PathText(kFixture / "Components" / "Stray.cpp") +
                  ":1: the component 'Stray' is not registered, because the scanner registers a component from a header only. "
                  "Fix: move it to a header (.h or .hpp), or register it in this file with GE_REGISTER_COMPONENT.\n",
              err.str());
}

TEST(ScanMode, DetectSystemBaseEmitsTheSystemRegistrationUnit)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerSystem"));
    const fs::path outPath = scratch.Path() / "UserSystemRegistration.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run({"--in", (kFixture / "Components").string(), "--out", outPath.string(), "--detect-system-base", "SystemBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_EQ(ExpectedFile("UserSystemRegistration.gen.cpp"), ReadFile(outPath));
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary systems=3"));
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

// A game's own component with an AssetRef<...> field reflects, and one with another template does not.
TEST(ScanMode, DetectBaseReflectsAnAssetRefFieldAndRefusesOtherTemplates)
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

    EXPECT_EQ(1, exitCode) << err.str();
    EXPECT_NE(std::string::npos, err.str().find("Pickup.h:2: the component 'Stack' is not registered, because it has the field "
                                                "'Top', which is a template.")) << err.str();
    EXPECT_EQ(std::string::npos, err.str().find("Pickup.h:1:")) << err.str();
}

// The compiler counts the members of a component. Its error is on the line of each member that the scan cannot read, also of one
// in a base, or on the line of the component when the scan read each member that it saw.
TEST(ScanMode, TheGeneratedFileCountsTheMembersOfEachComponent)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerCount"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Base.h", std::ios::binary) << "struct Hinged : ECS::ComponentBase\n{\n    FIELD(float, Angle);\n};\n";
    std::ofstream(root / "Door.h", std::ios::binary) << "struct Door : Hinged\n{\n    float Mass;\n    union { int A; float B; };\n};\n"
                                                        "struct Gate : ECS::ComponentBase { int First; int Last; };\n"
                                                        "// @ge-tag\n"
                                                        "struct Locked : ECS::ComponentBase {};\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    const std::string generated = ReadFile(outPath);
    const std::string door = "#line 4 \"" + PathText(root / "Door.h") + "\"\n";
    const std::string hinged = "#line 3 \"" + PathText(root / "Base.h") + "\"\n";
    const std::string gate = "#line 6 \"" + PathText(root / "Door.h") + "\"\n";
    const std::string locked = "#line 8 \"" + PathText(root / "Door.h") + "\"\n";
    const auto check = [](const std::string& members, const std::string& component) {
        const std::string function = "ge_write_each_member_as_a_type_and_a_name_without_a_macro_or_an_if";
        return "template <class ge_component> auto " + function + "(ge_component* ge_value) { [[maybe_unused]] auto& [" + members +
               "] = *ge_value; } using ge_checked = decltype(" + function + "(static_cast<::" + component + "*>(nullptr)));\n";
    };
    EXPECT_NE(std::string::npos, generated.find(door + check("ge_member_0", "Door"))) << generated;
    EXPECT_NE(std::string::npos, generated.find(hinged + check("ge_member_0", "Door"))) << generated;
    EXPECT_NE(std::string::npos, generated.find(gate + check("ge_member_0, ge_member_1", "Gate"))) << generated;
    EXPECT_NE(std::string::npos, generated.find(locked + "static_assert(::std::is_empty_v<::Locked>, ")) << generated;
}

// The compiler stops at the member. A message that asks for a `@ge-tag` line would have the user hide a member that is lost.
TEST(ScanMode, AComponentWithOnlyAMemberThatTheScannerCannotReadIsCounted)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerUnread"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Door.h", std::ios::binary) << "struct Door : ECS::ComponentBase\n{\n    struct { int A; } Place;\n};\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_EQ("", err.str());
    const std::string place = "#line 3 \"" + PathText(root / "Door.h") + "\"\n";
    EXPECT_NE(std::string::npos, ReadFile(outPath).find(place + "static_assert(::std::is_empty_v<::Door>, "));
}

// A component that is not registered is in no scene, so a type that it cannot have stops the build. A registration by hand lists
// the fields that a scene saves.
TEST(ScanMode, AComponentWithAFieldThatItCannotHaveIsAnErrorUnlessItIsRegisteredByHand)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerRefused"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    const std::string health = "struct Health : ECS::ComponentBase\n{\n    float Current = 1.0f;\n    explicit Health(float value) : Current{value} {}\n"
                               "    Widget* Cache = nullptr;\n};\n";
    const fs::path outPath = scratch.Path() / "Out.gen.cpp";
    std::ostringstream out;
    std::ostringstream err;
    const std::vector<std::string> arguments = {"--in", Utf8Text(root), "--out", Utf8Text(outPath), "--detect-base", "ComponentBase"};

    std::ofstream(root / "Health.h", std::ios::binary) << "#pragma once\n" << health;
    EXPECT_EQ(1, GameEngine::ComponentScanner::Run(arguments, out, err));
    EXPECT_EQ("error: " + PathText(root / "Health.h") + ":2: the component 'Health' is not registered, because it has the field "
              "'Cache', which is a pointer. Fix: register the component with GE_REGISTER_COMPONENT and leave the field out "
              "of its list, or remove the field. A component that no scene saves needs no ECS::ComponentBase.\nThe headers have errors; nothing was written.\n",
              err.str());
    EXPECT_FALSE(fs::exists(outPath));

    err.str("");
    std::ofstream(root / "Health.h", std::ios::binary) << "#pragma once\n" << health << "GE_REGISTER_COMPONENT(Health, Current);\n";
    EXPECT_EQ(0, GameEngine::ComponentScanner::Run(arguments, out, err));
    EXPECT_EQ("", err.str());
}

// GE_REGISTER_COMPONENT does not compile for a struct with a container or a reference, so the error does not offer it for them.
TEST(ScanMode, TheFixOfARefusedFieldFitsItsType)
{
    struct Case
    {
        const char* Field;
        const char* Message;
    };
    constexpr Case kCases[] = {
        {"std::vector<Door*> Doors;", "it has the field 'Doors', which is a template. Fix: use a type that is copied as bytes, such as `char"},
        {"std::string Title;", "it has the field 'Title', which is a type of the standard library. Fix: use a type that is copied"},
        {"std::vector<int>* Kinds;", "it has the field 'Kinds', which is a pointer. Fix: register the component"},
        {"int& Total;", "it has the field 'Total', which is a reference. Fix: remove the field, or use an ECS::EntityHandle"},
        {"HANDLE_ID Id;", "it has the word 'HANDLE_ID' in capitals, which can be a macro that declares fields. Fix: write the fields"},
    };
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerFixes"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    for (const Case& refused : kCases)
    {
        std::ofstream(root / "Hall.h", std::ios::binary) << "struct Hall : ECS::ComponentBase { int First; " << refused.Field << " };\n";
        std::ostringstream out;
        std::ostringstream err;

        const int exitCode = GameEngine::ComponentScanner::Run(
            {"--in", Utf8Text(root), "--out", Utf8Text(scratch.Path() / "Out.gen.cpp"), "--detect-base", "ComponentBase"}, out, err);

        EXPECT_EQ(1, exitCode) << refused.Field;
        EXPECT_NE(std::string::npos, err.str().find(refused.Message)) << err.str();
    }
}

// An empty struct has a message of its own, so the report does not count it as skipped.
TEST(ScanMode, DetectBaseDoesNotCountAnEmptyStructAsSkipped)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerEmpty"));
    const fs::path root = scratch.Path() / "Components";
    fs::create_directories(root);
    std::ofstream(root / "Door.h", std::ios::binary) << "struct Open : ECS::ComponentBase {};\n"
                                                        "// @ge-tag\n"
                                                        "struct Locked : ECS::ComponentBase {};\n";
    std::ostringstream out;
    std::ostringstream err;

    const int exitCode = GameEngine::ComponentScanner::Run(
        {"--in", Utf8Text(root), "--out", Utf8Text(scratch.Path() / "Out.gen.cpp"), "--detect-base", "ComponentBase"}, out, err);

    EXPECT_EQ(0, exitCode) << err.str();
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=1 skipped=0")) << out.str();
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

// A struct that a field of another component holds (one value, an array, or a chain of `using`
// aliases) is an element: it registers with no Add Component creator and as a part of others, and is typed NoAdd,
// with no marker. The owner may be a skipped component (here one with a field-injection macro).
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
    const std::string heldMark = "GE_REFLECT_COMPONENT_HELD_BY_OTHERS(GameEngine::Components::";
    for (const char* element : {"DayKeys", "Stop", "Rule", "Gate"})
    {
        EXPECT_NE(std::string::npos, generated.find(std::string("GE_REGISTER_COMPONENT_END_NO_ADD(GameEngine::Components::") + element + ")"))
            << element << "\n" << generated;
        EXPECT_NE(std::string::npos, generated.find(heldMark + element + ");"))
            << element << "\n" << generated;
    }
    EXPECT_EQ(std::string::npos, generated.find(heldMark + "Route)")) << generated;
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
    EXPECT_NE(std::string::npos, out.str().find("ComponentScanner.summary reflected=2 skipped=0 elements=1"))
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
