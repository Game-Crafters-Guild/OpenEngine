// The mistakes that a module's two scans report: each fixture of kMistakes under Fixtures/ModuleMistakes holds one
// mistake, which one of the two scans reports, once. Fixtures/ValidModules holds correct code near each of them.
#include "ComponentScanner.h"
#include "SystemChecks.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{

const fs::path kFixtures = GE_COMPONENT_SCANNER_FIXTURES_DIR;

// The path as the scanner prints it: UTF-8 with '/' on every platform.
std::string PathText(const fs::path& path)
{
    const std::u8string text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

struct ModuleScan
{
    std::string Messages;
    bool Ok = false;
    // The generated registration of the systems, or empty when the scan wrote none.
    std::string Systems;
};

std::string ReadText(const std::string& path)
{
    std::ifstream file(path);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

// Runs the component scan and the system scan over `sources`, as a module's build does.
ModuleScan ScanModule(const fs::path& sources)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerModule"));
    const std::string components = PathText(scratch.Path() / "Components.gen.cpp");
    const std::string systems = PathText(scratch.Path() / "Systems.gen.cpp");
    std::ostringstream out;
    std::ostringstream err;
    const int componentScan = GameEngine::ComponentScanner::Run(
        {"--in", PathText(sources), "--out", components, "--detect-base", "ComponentBase"}, out, err);
    const int systemScan = GameEngine::ComponentScanner::Run(
        {"--in", PathText(sources), "--out", systems, "--detect-system-base", "SystemBase"}, out, err);
    return ModuleScan{err.str(), componentScan == 0 && systemScan == 0, ReadText(systems)};
}

struct Mistake
{
    const char* Case;
    bool IsError;
    const char* File;
    int Line;
    const char* Message;
};

void PrintTo(const Mistake& mistake, std::ostream* os)
{
    *os << mistake.Case;
}

const Mistake kMistakes[] = {
    {"MisspelledHook", true, "Doors.h", 9,
     "nothing calls 'OnUpdat' of the system 'Game::Doors'. Did you mean the hook 'OnUpdate'? Fix: write `void "
     "OnUpdate(ECS::World& world, float dt)`, or give a function of your own another name."},
    {"SwappedLetters", true, "Doors.h", 7,
     "nothing calls 'OnDestory' of the system 'Doors'. Did you mean the hook 'OnDestroy'? Fix: write `void "
     "OnDestroy(ECS::World& world)`, or give a function of your own another name."},
    {"HookInAnotherCase", true, "Doors.h", 6,
     "nothing calls 'onUpdate' of the system 'Doors'. Did you mean the hook 'OnUpdate'? Fix: write `void "
     "OnUpdate(ECS::World& world, float dt)`, or give a function of your own another name."},
    {"ForwardDeclarationOfTheBase", true, "Doors.h", 8,
     "nothing calls 'OnUpdat' of the system 'Doors'. Did you mean the hook 'OnUpdate'? Fix: write `void "
     "OnUpdate(ECS::World& world, float dt)`, or give a function of your own another name."},
    {"MisspelledHookAfterAMacroCall", true, "Doors.h", 7,
     "nothing calls 'OnUpdat' of the system 'Doors'. Did you mean the hook 'OnUpdate'? Fix: write `void "
     "OnUpdate(ECS::World& world, float dt)`, or give a function of your own another name."},
    {"MisspelledHookOfAnEntitySystem", true, "Doors.h", 7,
     "nothing calls 'OnUpdated' of the system 'Doors'. Did you mean the hook 'OnUpdate'? Fix: write `void "
     "OnUpdate(ECS::World& world, float dt)` in a system of its own, because here it would replace the one that runs 'ForEach', "
     "or give a function of your own another name."},
    {"ForEachBehindAnOwnUpdate", false, "Doors.h", 7,
     "the system 'Doors' never runs its 'ForEach', because its own 'OnUpdate' replaces the one that runs it. Fix: move one of the "
     "two to a system of its own."},
    {"MisspelledFixedUpdate", true, "Doors.h", 7,
     "nothing calls 'OnFixedUpdat' of the system 'Doors'. Did you mean the hook 'OnFixedUpdate'? Fix: write `void "
     "OnFixedUpdate(ECS::World& world, float dt)`, or give a function of your own another name."},
    {"MisspelledFixedUpdateOfAnEntitySystem", true, "Doors.h", 8,
     "nothing calls 'OnFixdUpdate' of the system 'Doors'. Did you mean the hook 'OnFixedUpdate'? Fix: write `void "
     "OnFixedUpdate(ECS::World& world, float dt)` in a system of its own, because here it would replace the one that runs "
     "'ForEach', or give a function of your own another name."},
    {"ForEachBehindAnOwnFixedUpdate", false, "Doors.h", 8,
     "the system 'Doors' never runs its 'ForEach', because its own 'OnFixedUpdate' replaces the one that runs it. Fix: move one of "
     "the two to a system of its own."},
    {"MisspelledFixedUpdateRate", true, "Doors.h", 8,
     "nothing reads 'FixedUpdateRat' of the system 'Game::Doors'. Did you mean the constant 'FixedUpdateRate'? Fix: write `static "
     "constexpr ECS::SystemRate FixedUpdateRate = ...;`, or give a constant of your own another name."},
    {"MisspelledCadence", true, "Doors.h", 6,
     "nothing reads 'cadence' of the system 'Doors'. Did you mean the constant 'Cadence'? Fix: write `static constexpr "
     "ECS::SystemCadence Cadence = ...;`, or give a constant of your own another name."},
    {"MisspelledCadenceBesideAField", true, "Doors.h", 10,
     "nothing reads 'cadence' of the system 'Doors'. Did you mean the constant 'Cadence'? Fix: write `static constexpr "
     "ECS::SystemCadence Cadence = ...;`, or give a constant of your own another name."},
    {"MisspelledCadenceOfAPlainSystem", true, "Doors.h", 6,
     "nothing reads 'cadence' of the system 'Doors', and only an ECS::EntitySystem uses a Cadence. Fix: remove it, and write "
     "OnFixedUpdate for the code that runs in each fixed step, or give a constant of your own another name."},
    {"UncalledFunctionNearAHook", false, "Doors.h", 7,
     "nothing calls 'OnStat' of the system 'Doors'. Did you mean the hook 'OnStart'? Fix: write `void "
     "OnStart(ECS::World& world)`, or give a function of your own another name."},
    {"SystemWithoutAHook", false, "Doors.h", 4,
     "the system 'Doors' has no hook, so the engine never calls it. Fix: declare `void OnStart(ECS::World& world)`, `void "
     "OnUpdate(ECS::World& world, float dt)`, `void OnFixedUpdate(ECS::World& world, float dt)`, `void "
     "OnPostSimulation(ECS::World& world, float dt)` or `void OnDestroy(ECS::World& world)`."},
    {"SystemWithAMacroAndNoHook", false, "Doors.h", 5,
     "the system 'Doors' has no hook, so the engine never calls it. Fix: declare `void OnStart(ECS::World& world)`, `void "
     "OnUpdate(ECS::World& world, float dt)`, `void OnFixedUpdate(ECS::World& world, float dt)`, `void "
     "OnPostSimulation(ECS::World& world, float dt)` or `void OnDestroy(ECS::World& world)`."},
    {"SystemThroughAnOwnBaseAndNoHook", false, "Doors.h", 8,
     "the system 'Doors' has no hook, so the engine never calls it. Fix: declare `void OnStart(ECS::World& world)`, `void "
     "OnUpdate(ECS::World& world, float dt)`, `void OnFixedUpdate(ECS::World& world, float dt)`, `void "
     "OnPostSimulation(ECS::World& world, float dt)` or `void OnDestroy(ECS::World& world)`."},
    {"MisspelledHookThroughAnOwnBase", true, "Doors.h", 11,
     "nothing calls 'OnUpdat' of the system 'Doors'. Did you mean the hook 'OnUpdate'? Fix: write `void "
     "OnUpdate(ECS::World& world, float dt)`, or give a function of your own another name."},
    {"ForEachThroughAnOwnBaseBehindAnOwnUpdate", false, "Doors.h", 13,
     "the system 'Doors' never runs its 'ForEach', because its own 'OnUpdate' replaces the one that runs it. Fix: move one of the "
     "two to a system of its own."},
    {"ForEachThroughABaseInTheStepsBehindAnOwnFixedUpdate", false, "Doors.h", 16,
     "the system 'Doors' never runs its 'ForEach', because its own 'OnFixedUpdate' replaces the one that runs it. Fix: move one of "
     "the two to a system of its own."},
    {"SystemThroughAnOwnBaseInASourceFile", false, "Doors.cpp", 3,
     "the engine never runs the system 'Doors', because the scanner registers a system from a header only. Fix: move it to a "
     "header (.h or .hpp)."},
    {"SystemInASourceFile", false, "Doors.cpp", 5,
     "the engine never runs the system 'Doors', because the scanner registers a system from a header only. Fix: move it to a "
     "header (.h or .hpp)."},
    {"SystemThatIsAClass", false, "Doors.h", 4,
     "the engine never runs the system 'Doors', because it is a class. Fix: declare it as `struct Doors`."},
    {"SystemInsideAStruct", false, "Doors.h", 6,
     "the engine never runs the system 'Doors', because it is inside 'Castle'. Fix: move it out of 'Castle', to a namespace."},
    {"SystemInsideAnAlignedStruct", false, "Doors.h", 6,
     "the engine never runs the system 'Doors', because it is inside 'Castle'. Fix: move it out of 'Castle', to a namespace."},
    {"SystemInAnUnnamedNamespace", false, "Doors.h", 6,
     "the engine never runs the system 'Doors', because it is in an unnamed namespace, in an extern block, or in a namespace "
     "whose name is not ASCII. Fix: move it to a namespace with an ASCII name."},
    {"UnknownMarker", false, "Door.h", 6,
     "unknown marker '@ge-readonyl' has no effect. Fix: write '@ge-readonly', or delete the word."},
    {"UnknownMarkerAfterAQuotedTooltip", false, "Door.h", 6,
     "unknown marker '@ge-rnage' has no effect. Fix: write '@ge-range', or delete the word."},
    {"MarkerLikeNoOther", false, "Door.h", 4,
     "unknown marker '@ge-saved-in-the-cloud' has no effect. Fix: write one of @ge-no-add, @ge-editor-only, "
     "@ge-engine-internal, @ge-readonly, @ge-tag, @ge-hidden, @ge-tooltip, @ge-label, @ge-range, or delete the word."},
    {"MarkerOnASystem", false, "Doors.h", 5,
     "'@ge-no-add' has no effect on the system 'Doors', which is not a component. Fix: move the state to a struct that inherits "
     "ECS::ComponentBase, or delete the marker."},
    {"MarkerOnAPlainStruct", false, "Door.h", 7,
     "'@ge-range' has no effect on 'Door', which does not inherit ECS::ComponentBase. Fix: make it inherit "
     "ECS::ComponentBase and delete its GE_REGISTER_COMPONENT line if it has one, or delete the marker."},
    {"ComponentThatIsAClass", false, "Health.h", 6,
     "the component 'Game::Health' is not registered, because it is a class. Fix: declare it as `struct Health`, or register it "
     "with GE_REGISTER_COMPONENT."},
    {"ComponentInsideAStruct", false, "Inventory.h", 6,
     "the component 'Inventory::Slot' is not registered, because it is inside 'Inventory'. Fix: move it out of 'Inventory', to a "
     "namespace, or register it with GE_REGISTER_COMPONENT."},
    {"ComponentInAnUnnamedNamespace", false, "Health.h", 6,
     "the component 'Health' is not registered, because it is in an unnamed namespace, in an extern block, or in a namespace "
     "whose name is not ASCII. Fix: move it to a namespace with an ASCII name, or register it with GE_REGISTER_COMPONENT."},
    {"ComponentInAnIncludedSource", false, "Health.inl", 1,
     "the component 'Health' is not registered, because the scanner registers a component from a header only. Fix: move it to a "
     "header (.h or .hpp), or register it in this file with GE_REGISTER_COMPONENT."},
    {"EmptyComponent", false, "Locked.h", 6,
     "the struct 'Game::Locked' has no fields and no `// @ge-tag` line, so the editor cannot add it and a scene does not save it. Add "
     "the line above the struct, with `// @ge-no-add` when only code adds it."},
    {"ComponentThroughAnOwnBaseInASourceFile", false, "Health.cpp", 6,
     "the component 'Health' is not registered, because the scanner registers a component from a header only. Fix: move it to a "
     "header (.h or .hpp), or register it in this file with GE_REGISTER_COMPONENT."},
    {"ComponentThroughAnOwnBaseInAMacro", false, "Health.h", 8,
     "macro 'GAME_STAT' declares a struct inheriting ComponentBase, and the scanner does not expand macros, so it registers no "
     "component the macro declares; declare the struct directly in the header, or register it with GE_REGISTER_COMPONENT."},
    {"FieldsInAComponentAndItsBase", false, "Health.h", 10,
     "the component 'Game::Health' is not registered, because 'Game::Health' and 'Game::Stat' each have fields, and a component "
     "has all its fields in one struct. Fix: move the fields to one of them, or make the base a field of the component."},
    {"ComponentWithAVirtualBase", false, "Health.h", 9,
     "the component 'Game::Health' is not registered, because it has a virtual base, and the engine cannot read the fields of such a "
     "struct. Fix: remove the word `virtual`."},
    {"ComponentWithTwoComponentBases", false, "Health.h", 12,
     "the component 'Game::Health' is not registered, because it inherits ECS::ComponentBase more than once, and the engine cannot read "
     "the fields of such a struct. Fix: keep one of the bases, and make the other one a field of the component."},
};

class ModuleMistake : public testing::TestWithParam<Mistake>
{
};

} // namespace

TEST_P(ModuleMistake, IsReportedOnceWithTheLineAndTheFix)
{
    const Mistake& mistake = GetParam();
    const fs::path sources = kFixtures / "ModuleMistakes" / mistake.Case;

    const ModuleScan scan = ScanModule(sources);

    const std::string expected = (mistake.IsError ? "error: " : "warning: ") + PathText(sources / mistake.File) + ":" +
                                 std::to_string(mistake.Line) + ": " + mistake.Message + "\n";
    EXPECT_EQ(expected + (mistake.IsError ? "The systems have errors; nothing was written.\n" : ""), scan.Messages);
    EXPECT_EQ(!mistake.IsError, scan.Ok);
    EXPECT_EQ(mistake.IsError, scan.Systems.empty());
}

INSTANTIATE_TEST_SUITE_P(Fixtures, ModuleMistake, testing::ValuesIn(kMistakes),
                         [](const testing::TestParamInfo<Mistake>& info) { return std::string(info.param.Case); });

// A second declaration of the name is no use of the first one.
TEST(ModuleMistakes, TheSameSlipInTwoSystemsIsReportedInEach)
{
    const ModuleScan scan = ScanModule(kFixtures / "ModuleMistakes" / "SameSlipInTwoSystems");

    for (const char* system : {"Doors", "Gates"})
        EXPECT_NE(scan.Messages.find(std::string("nothing reads 'FixedUpdateRates' of the system '") + system + "'"),
                  std::string::npos)
            << scan.Messages;
    EXPECT_FALSE(scan.Ok);
}

TEST(ModuleMistakes, AValidModuleGivesNoMessage)
{
    for (const char* module : {"Doors", "OwnSystemBase", "OwnDerivedSystemBase", "OwnExportedSystemBase", "OwnBases",
                               "ComponentsThatNoScanRegisters", "SystemForms"})
    {
        const ModuleScan scan = ScanModule(kFixtures / "ValidModules" / module);

        EXPECT_EQ("", scan.Messages) << module;
        EXPECT_TRUE(scan.Ok) << module;
    }
}

// The compiler cannot see the type of a private member, so the scanner asks for the engine's Cadence only by its type. It does
// not ask for a type named Cadence.
TEST(ModuleMistakes, ACadenceOfAnotherTypeIsNotCheckedAsTheEnginesConstant)
{
    const std::string systems = ScanModule(kFixtures / "ValidModules" / "Doors").Systems;
    const auto isChecked = [&systems](const char* system) {
        return systems.find("CadenceIsPublic<Game::" + std::string(system) + ">") != std::string::npos;
    };
    EXPECT_TRUE(isChecked("DoorSteps"));
    EXPECT_TRUE(isChecked("DoorWalks"));
    EXPECT_FALSE(isChecked("DoorKnocks"));
    EXPECT_FALSE(isChecked("DoorHammers"));

    const std::string forms = ScanModule(kFixtures / "ValidModules" / "SystemForms").Systems;
    for (const char* system : {"PrivateAlias", "PrivateTypedef", "PrivateStruct"})
    {
        EXPECT_NE(forms.find("CadenceIsReadable<Forms::" + std::string(system) + ">"), std::string::npos) << system;
        EXPECT_EQ(forms.find("CadenceIsPublic<Forms::" + std::string(system) + ">"), std::string::npos) << system;
    }
}

// A hook that only the engine has makes the "no hook" warning false for each system that has only that hook.
TEST(ModuleMistakes, TheScannerKnowsEveryHookOfTheEngine)
{
    const std::string text =
        ReadText(PathText(fs::path(GE_ENGINE_MODULES_DIR) / "NativeScripting/Include/NativeScripting/UserSystemRegistry.h"));
    const std::regex hook(R"(virtual\s+void\s+(\w+)\(\s*ECS::World\s*&)");
    std::vector<std::string> unknown;
    int hooks = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), hook); it != std::sregex_iterator(); ++it, ++hooks)
        if (GameEngine::ComponentScanner::SystemChecks::FindHook((*it)[1].str()) == nullptr)
            unknown.push_back((*it)[1]);
    EXPECT_GE(hooks, 4);
    EXPECT_EQ(std::vector<std::string>{}, unknown) << "Add each to kHooks in SystemChecks.cpp.";
}
