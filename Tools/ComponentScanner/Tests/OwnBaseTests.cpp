// Components and systems that inherit the engine's base through a base of the module's own are registered.
#include "ComponentScanner.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace
{

class OwnBases : public ::testing::Test
{
protected:
    const GameEngine::TestUtils::ScopedTempDir m_Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("OwnBases")};
    const fs::path m_Module = m_Folder.Path() / "Module";
    const fs::path m_Generated = m_Folder.Path() / "Out.gen.cpp";
    std::ostringstream m_Out;
    std::ostringstream m_Err;
    // The value of --build-file-list, when the test gives one.
    std::string m_BuildFiles;
    // The value of --skip-folder, when the test gives one.
    std::string m_SkippedFolder;
    // A folder of the module for --enum-include-root, when the test gives one.
    std::string m_IncludeFolder;

    static std::string Text(const fs::path& path)
    {
        const std::u8string text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }

    void Write(std::string_view name, std::string_view text) const
    {
        fs::create_directories((m_Module / name).parent_path());
        std::ofstream(m_Module / name, std::ios::binary) << text;
    }

    std::string Scan(const char* mode, const char* base)
    {
        std::vector<std::string> args{"--in", Text(m_Module), "--out", Text(m_Generated), "--enum-include-root",
                                      Text(m_Folder.Path() / "Include"), mode, base};
        if (!m_BuildFiles.empty())
        {
            const fs::path list = m_Folder.Path() / "build_files.txt";
            std::ofstream(list, std::ios::binary) << m_BuildFiles;
            args.insert(args.end(), {"--build-file-list", Text(list)});
        }
        if (!m_SkippedFolder.empty())
            args.insert(args.end(), {"--skip-folder", m_SkippedFolder});
        if (!m_IncludeFolder.empty())
            args.insert(args.end(), {"--enum-include-root", Text(m_Module / m_IncludeFolder)});
        EXPECT_EQ(0, GameEngine::ComponentScanner::Run(args, m_Out, m_Err)) << m_Err.str();
        std::ifstream in(m_Generated, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    // The registration lines of the component scan: "Health.Current", and "Health" for a tag.
    std::vector<std::string> Components() { return Matches(Scan("--detect-base", "ComponentBase"), R"(GE_REGISTER_(?:TAG_COMPONENT|COMPONENT_FIELD)\(([\w:]+)(?:, (\w+))?\))"); }

    std::vector<std::string> Systems() { return Matches(Scan("--detect-system-base", "SystemBase"), R"(ECS::Detail::RegisterSystem<([\w:]+)>)"); }

    // What the generated registration asks the compiler: "Bases.h:3 OnUpdateFits<Doors>". `concepts` is an expression for the names
    // of the concepts, and without one the checks are those of the hooks and the constants.
    std::vector<std::string> Checks(const std::string& concepts = R"((?!CanBeCreated|IsNotAbstract|HasAnUpdateHook|Runs|Overrides|ForEachFits)\w+)")
    {
        std::vector<std::string> checks;
        const std::string text = Scan("--detect-system-base", "SystemBase");
        const std::regex expression(R"~(#line (\d+) "[^"]*/([^"/]+)"\nstatic_assert\(::GameEngine::ECS::Detail::((?:)~" + concepts +
                                    R"~()<[\w:, ]+>))~");
        for (auto it = std::sregex_iterator(text.begin(), text.end(), expression); it != std::sregex_iterator(); ++it)
            checks.push_back((*it)[2].str() + ":" + (*it)[1].str() + " " + (*it)[3].str());
        return checks;
    }

private:
    static std::vector<std::string> Matches(const std::string& text, const char* pattern)
    {
        const std::regex expression(pattern);
        std::vector<std::string> found;
        for (auto it = std::sregex_iterator(text.begin(), text.end(), expression); it != std::sregex_iterator(); ++it)
            found.push_back((*it)[1].str() + ((*it).size() > 2 && (*it)[2].matched ? "." + (*it)[2].str() : ""));
        return found;
    }
};

using Names = std::vector<std::string>;

} // namespace

// The base is in another header, a base of a base, a template, a class or an alias.
TEST_F(OwnBases, AComponentIsRegisteredWithItsOwnFieldsOrWithThoseOfItsBase)
{
    Write("Bases.h", "namespace Core {\n"
                     "struct Marked : ECS::ComponentBase {};\n"
                     "struct Stat : ECS::ComponentBase { float Current; float Maximum; };\n"
                     "template <class Self> struct Versioned : public Marked { int Version; };\n"
                     "class Weighted : public ECS::ComponentBase { public: float Weight; };\n"
                     "using Component = ECS::ComponentBase;\n"
                     "typedef Versioned<int> Numbered;\n"
                     "}\n");
    Write("Health.h", "#include \"Bases.h\"\n"
                      "struct Mana : Core::Marked { float Value; };\n"
                      "struct Health : Core::Stat {};\n"
                      "struct Save : Core::Versioned< Save > {};\n"
                      "struct Stone : Core::Weighted {};\n"
                      "struct Door : Core::Component { float Angle; };\n"
                      "struct Key : Core::Numbered {};\n"
                      "// @ge-tag\n"
                      "struct Locked : Core::Marked {};\n");

    EXPECT_EQ((Names{"Core::Stat.Current", "Core::Stat.Maximum", "Mana.Value", "Health.Current", "Health.Maximum", "Save.Version",
                     "Stone.Weight", "Door.Angle", "Key.Version", "Locked"}),
              Components());
    EXPECT_EQ("", m_Err.str());
}

// The fields keep what their own header says of them: the markers, and the scope in which their types are looked up.
TEST_F(OwnBases, AnInheritedFieldKeepsItsMarkersAndTheNamesOfItsEnum)
{
    fs::create_directories(m_Folder.Path() / "Include");
    std::ofstream(m_Folder.Path() / "Include" / "Mode.h") << "namespace Core { enum class Mode : uint8 { Off, On }; }\n"
                                                             "namespace Sim { enum class Mode : uint8 { Left }; enum class Phase : uint8 { Day }; }\n";
    std::ofstream(m_Folder.Path() / "Include" / "Other.h") << "namespace Other { enum class Phase : uint8 { Full }; }\n";
    Write("Stat.h", "#include \"Mode.h\"\nusing namespace Sim;\nnamespace Core {\n"
                    "struct Stat : ECS::ComponentBase {\n"
                    "    float Current; // @ge-range 0 1\n"
                    "    Mode State;    // @ge-readonly\n"
                    "    Phase Time;\n"
                    "};\n}\n");
    Write("Health.h", "#include \"Stat.h\"\n#include \"Other.h\"\n\n\n\nstruct Health : Core::Stat {};\n");

    const std::string generated = Scan("--detect-base", "ComponentBase");

    for (const char* line : {"GE_REFLECT_ENUM_FIELD(Health, State, Mode)", "GE_REFLECT_ENUM_FIELD(Health, Time, Phase)", "GE_REFLECT_ENUM_TABLE_VALUE(\"On\", 1)",
                             "GE_REFLECT_FIELD_FLAGS(Health, State,", "GE_REFLECT_FIELD_RANGE(Health, Current,"})
        EXPECT_NE(std::string::npos, generated.find(line)) << line << "\n" << generated;
}

// The word `virtual` can be further away. A component has the standard layout only without it.
TEST_F(OwnBases, AComponentWhoseBasesLeaveNoStandardLayoutIsReported)
{
    Write("Mana.h", "struct Marked : ECS::ComponentBase {};\n"
                    "class Shared : public virtual Marked {};\n"
                    "struct Mana : Shared { float Value; };\n"
                    "struct Rage : Marked, ECS::ComponentBase { float Value; };\n");

    EXPECT_EQ(Names{}, Components());
    EXPECT_NE(std::string::npos, m_Err.str().find("Mana.h:3: the component 'Mana' is not registered, because its base 'Shared' has a "
                                                  "virtual base, "))
        << m_Err.str();
    EXPECT_NE(std::string::npos, m_Err.str().find("Mana.h:4: the component 'Rage' is not registered, because it inherits "
                                                  "ECS::ComponentBase more than once"))
        << m_Err.str();
}

// The macro is in a header or in a source file, and names the type that C++ finds from its line.
TEST_F(OwnBases, AComponentThatTheModuleRegistersIsLeftToItsMacro)
{
    Write("Stats.h", "namespace Game {\n"
                     "struct Stat : ECS::ComponentBase { float Current; float Cache; };\n"
                     "struct Health : Stat {};\n"
                     "struct Mana : Stat {};\n"
                     "struct Rage : Stat {};\n"
                     "GE_REGISTER_COMPONENT(Mana, Current);\n"
                     "}\n"
                     "namespace Other { struct Health : Game::Stat {}; }\n");
    Write("Stats.cpp", "#include \"Stats.h\"\n"
                       "using namespace Game;\n"
                       "GE_REGISTER_COMPONENT_NO_ADD(Health, Current);\n"
                       "using Anger = Game::Rage;\n"
                       "GE_REGISTER_COMPONENT( Anger, Current);\n");

    EXPECT_EQ((Names{"Game::Stat.Current", "Game::Stat.Cache", "Other::Health.Current", "Other::Health.Cache"}), Components());
    EXPECT_EQ("", m_Err.str());
}

// The build leaves out a test folder and its own output, so a macro there registers nothing, and the other mistakes of such a
// source file belong to another build. No list has an .inl file, so its macro still says that a class is registered.
TEST_F(OwnBases, AMacroInAFileThatTheBuildDoesNotCompileLeavesTheComponentToTheScan)
{
    Write("Include/Stats.h", "struct Health : ECS::ComponentBase { float Current; float Cache; };\n"
                             "struct Mana : ECS::ComponentBase { float Current; float Cache; };\n"
                             "class Rage : public ECS::ComponentBase { public: float Current; };\n");
    Write("Source/Rage.inl", "GE_REGISTER_COMPONENT(Rage, Current);\n");
    Write("Source/Mana.cpp", "#include \"Stats.h\"\nGE_REGISTER_COMPONENT(Mana, Current);\n");
    Write("Tests/Stats.cpp", "#include \"Stats.h\"\n"
                             "GE_REGISTER_COMPONENT(Health, Current);\n"
                             "GE_REGISTER_COMPONENT(Mana, Current);\n"
                             "struct Fake : ECS::ComponentBase { float Current; };\n"
                             "struct Fakes : ECS::SystemBase { void OnUpdate(ECS::World& world, float dt) {} };\n");
    Write("Tests/Registered.h", "GE_REGISTER_COMPONENT(Health, Current);\nGE_REGISTER_COMPONENT(Mana, Current);\n");
    m_BuildFiles = "Include/Stats.h\nSource/Mana.cpp\n";

    EXPECT_EQ((Names{"Health.Current", "Health.Cache"}), Components());
    EXPECT_EQ(Names{}, Systems());
    EXPECT_EQ("", m_Err.str());
}

// A file of the build can include a header of a folder that the build leaves out, and then the macro there registers the
// component. The generated unit includes the header too, so the scan needs no registration of its own.
TEST_F(OwnBases, AMacroInAHeaderThatAFileOfTheBuildIncludesRegistersTheComponent)
{
    Write("Stats.h", "struct Health : ECS::ComponentBase { float Current; float Cache; };\n"
                     "struct Mana : ECS::ComponentBase { float Current; float Cache; };\n"
                     "struct Rage : ECS::ComponentBase { float Current; float Cache; };\n");
    Write("Generated/Health.h", "#include \"More/Mana.h\"\nGE_REGISTER_COMPONENT(Health, Current);\n");
    Write("Generated/More/Mana.h", "#include \"../../Stats.h\"\nGE_REGISTER_COMPONENT(Mana, Current);\n");
    Write("Public/Old/Rage.h", "GE_REGISTER_COMPONENT(Rage, Current);\n");
    // The include is right on a file system that ignores letter case.
    const bool ignoresCase = fs::exists(m_Module / "Public" / "Old" / "rage.h");
    Write("Source/Game.cpp", std::string("#include \"Generated/Health.h\"\n#include <Old/") + (ignoresCase ? "rage.h" : "Rage.h") + ">\n");
    m_BuildFiles = "Stats.h\nSource/Game.cpp\n";
    m_IncludeFolder = "Public";

    const std::string generated = Scan("--detect-base", "ComponentBase");
    for (const char* header : {"Generated/Health.h", "Generated/More/Mana.h", "Public/Old/Rage.h"})
        EXPECT_NE(std::string::npos, generated.find("#include \"" + std::string(header) + "\"\n")) << header << "\n" << generated;
    EXPECT_EQ(Names{}, Components());
    EXPECT_EQ("", m_Err.str());
}

// An old copy of a header that no file of the build includes registers nothing. The generated unit does not include it either,
// because its types would replace those of the module.
TEST_F(OwnBases, AMacroInAHeaderThatNoFileOfTheBuildIncludesHasNoEffect)
{
    Write("Include/Health.h", "struct Health : ECS::ComponentBase { float Current; float Cache; };\n"
                              "struct Mana : ECS::ComponentBase { float Current; };\n"
                              "class Fury : public ECS::ComponentBase { public: float Current; };\n");
    Write("Old/Health.h", "struct Health { float Current; };\n"
                          "GE_REGISTER_COMPONENT(Health, Current);\n"
                          "GE_REGISTER_COMPONENT(Mana, Current);\n"
                          "GE_REGISTER_COMPONENT(Fury, Current);\n");
    Write("Old/All.h", "#include \"Health.h\"\n");
    Write("Game.cpp", "#include \"Include/Health.h\"\n// #include \"Old/Health.h\"\nGE_REGISTER_COMPONENT(Mana, Current);\n");
    m_BuildFiles = "Include/Health.h\nGame.cpp\n";

    const std::string generated = Scan("--detect-base", "ComponentBase");
    EXPECT_EQ(std::string::npos, generated.find("Old/Health.h")) << generated;
    const std::string messages = m_Err.str();
    EXPECT_EQ(1, std::count(messages.begin(), messages.end(), '\n')) << messages;
    EXPECT_NE(std::string::npos, messages.find("Include/Health.h:3: the component 'Fury' is not registered, because ")) << messages;
    EXPECT_EQ((Names{"Health.Current", "Health.Cache"}), Components());
}

// No list of the build has an .inl file, so the scan registers the component and names the line.
TEST_F(OwnBases, AMacroInAnInlineFileBesideAComponentThatTheScanRegistersIsReported)
{
    Write("Health.h", "struct Health : ECS::ComponentBase { float Current; };\n"
                      "struct Mana : ECS::ComponentBase { float Current; };\n");
    Write("Health.inl", "\nGE_REGISTER_COMPONENT(Health, Current);\nGE_REGISTER_COMPONENT(Mana, Current);\n");
    Write("Mana.cpp", "#include \"Mana.h\"\nGE_REGISTER_COMPONENT(Mana, Current);\n");
    m_BuildFiles = "Health.h\nMana.cpp\n";

    EXPECT_EQ(Names{"Health.Current"}, Components());
    const std::string messages = m_Err.str();
    EXPECT_EQ(1, std::count(messages.begin(), messages.end(), '\n')) << messages;
    EXPECT_NE(std::string::npos,
              messages.find("/Health.inl:2: this line registers the component 'Health' a second time when a file includes this one, because "
                            "the build looks for a GE_REGISTER_ line only in a header and in a `.cpp` file. Fix: move the line to one of "
                            "them, or delete it."))
        << messages;
}

// No other file of the module includes the header, so without the include the macro would register nothing.
TEST_F(OwnBases, TheGeneratedUnitIncludesAHeaderWhoseMacroRegistersAComponent)
{
    Write("Stats.h", "struct Health : ECS::ComponentBase { float Current; };\n");
    Write("Registered.h", "#include \"Stats.h\"\nGE_REGISTER_COMPONENT(Health, Current);\n");
    m_BuildFiles = "Registered.h\nStats.h\n";

    const std::string generated = Scan("--detect-base", "ComponentBase");
    EXPECT_NE(std::string::npos, generated.find("#include \"Registered.h\"\n")) << generated;
    EXPECT_EQ(std::string::npos, generated.find("Health")) << generated;
}

// The tests of a package at its root are another build, and a folder with a dot holds the output of a tool. The game includes
// headers of the other folders that the build leaves out, and only the first folder with the name holds the tests.
TEST_F(OwnBases, NoScanReadsTheTestsOfAPackageOrAFolderWithADot)
{
    const std::string types = "class Rage : public ECS::ComponentBase { public: float Value; };\n"
                              "struct NAME : ECS::ComponentBase { float Value; };\n"
                              "struct NAMESystem : ECS::SystemBase { void OnUpdate(ECS::World& world, float dt) {} };\n";
    const auto write = [this, &types](const char* file, const char* name, std::size_t from) {
        Write(file, std::regex_replace(types.substr(from), std::regex("NAME"), name));
    };
    const std::size_t registered = types.find("struct");
    write("Tests/Fake.h", "Fake", 0);
    write("Tests/Deep/Mock.h", "Mock", 0);
    write("Tests/Fake.cpp", "FakeSource", 0);
    Write("Tests/Made.inl", "GE_REGISTER_COMPONENT(Made, Value);\n");
    write(".Cache/Old.h", "Old", 0);
    write("Include/.Backup/Older.h", "Older", 0);
    write("Generated/Made.h", "Made", registered);
    write("Include/Tests/Inner.h", "Inner", registered);
    write("Testset/Outer.h", "Outer", registered);
    m_BuildFiles = "Include/Tests/Inner.h\nTestset/Outer.h\n";
    m_SkippedFolder = "tests";

    EXPECT_EQ((Names{"Made.Value", "Inner.Value", "Outer.Value"}), Components());
    EXPECT_EQ((Names{"MadeSystem", "InnerSystem", "OuterSystem"}), Systems());
    EXPECT_EQ("", m_Err.str());
}

TEST_F(OwnBases, AMissingBuildFileListIsAnErrorThatNamesTheFile)
{
    const std::string missing = Text(m_Folder.Path() / "none.txt");
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--in", Text(m_Module), "--build-file-list", missing, "--dry-run"}, m_Out, m_Err));
    EXPECT_EQ("Cannot read the --build-file-list file " + missing + "\n", m_Err.str());
}

TEST_F(OwnBases, AMacroForATypeOfTheSameNameInAnotherNamespaceDoesNotHideTheReport)
{
    Write("Hinges.h", "namespace Game { class Hinge : public ECS::ComponentBase { public: float Angle; }; }\n"
                      "namespace Other { class Hinge : public ECS::ComponentBase { public: float Angle; }; }\n"
                      "GE_REGISTER_COMPONENT(Game::Hinge, Angle);\n");

    EXPECT_EQ(Names{}, Components());
    EXPECT_NE(std::string::npos, m_Err.str().find("the component 'Other::Hinge' is not registered")) << m_Err.str();
    EXPECT_EQ(std::string::npos, m_Err.str().find("'Game::Hinge'")) << m_Err.str();
}

TEST_F(OwnBases, AMacroForATypeOfOneSourceFileDoesNotHideTheReportOfAnother)
{
    Write("Doors.cpp", "namespace { struct Latch : ECS::ComponentBase { float Angle; }; }\nGE_REGISTER_COMPONENT(Latch, Angle);\n");
    Write("Gates.cpp", "struct Latch : ECS::ComponentBase { float Angle; };\n");

    EXPECT_EQ(Names{}, Components());
    EXPECT_NE(std::string::npos, m_Err.str().find("Gates.cpp:1: the component 'Latch' is not registered")) << m_Err.str();
    EXPECT_EQ(std::string::npos, m_Err.str().find("Doors.cpp")) << m_Err.str();
}

TEST_F(OwnBases, ASystemIsRegistered)
{
    Write("Bases.h", "namespace Core {\n"
                     "struct Timed : ECS::SystemBase { void OnStart(ECS::World& world) {} };\n"
                     "template <class Self> struct Ticking : ECS::SystemBase { void OnUpdate(ECS::World& world, float dt) {} };\n"
                     "template <class Self, class Key = int> using Each = ECS::EntitySystem<Self>;\n"
                     "}\n");
    Write("Doors.h", "#include \"Bases.h\"\n"
                     "struct Doors : Core::Timed { void OnUpdate(ECS::World& world, float dt) {} };\n"
                     "struct Gates : Core::Ticking< Gates > {};\n"
                     "struct Locks : public Core::Each<Locks, int> { void ForEach(Door& door, float dt) {} };\n");

    EXPECT_EQ((Names{"Core::Timed", "Doors", "Gates", "Locks"}), Systems());
    EXPECT_EQ("", m_Err.str());
}

// The compiler knows whether the engine can create a system. The error is at the line of the system and names the fix.
TEST_F(OwnBases, ASystemThatTheEngineCannotCreateIsReportedAtItsLine)
{
    Write("Doors.h", "struct Tick : ECS::SystemBase { void OnUpdate(ECS::World& world, float dt) {} };\n"
                     "\n"
                     "struct Doors : Tick { explicit Doors(int count); };\n");

    const std::string text = Scan("--detect-system-base", "SystemBase");
    EXPECT_NE(std::string::npos,
              text.find("/Doors.h\"\nstatic_assert(::GameEngine::ECS::Detail::CanBeCreated<Doors>, \"the engine cannot create the system "
                        "'Doors', because it has no public default constructor. Fix: declare one as public, or give each parameter of its "
                        "constructor a default value.\");"))
        << text;
    EXPECT_NE(std::string::npos, text.find("#line 3 ")) << text;
}

// A system that no other type inherits must run, so it is a mistake when it is abstract. The struct that holds one makes
// the compiler name the function. A base can be a base only, and the type that inherits it can be in a source file. The
// scan does not read a base that is the parameter of a template, so the text has a fix for it.
TEST_F(OwnBases, OnlyASystemThatNoOtherTypeInheritsMustBeOneThatTheEngineCanCreate)
{
    Write("Bases.h", "struct Weapon { virtual void Fire(int count) = 0; };\n"
                     "struct Timed : ECS::SystemBase { explicit Timed(int rate); };\n"
                     "struct Armed : ECS::SystemBase, Weapon { void OnUpdate(ECS::World& world, float dt) {} };\n"
                     "struct Hidden : ECS::SystemBase { protected: Hidden() = default; };\n"
                     "struct Alone : ECS::SystemBase, Weapon { void OnUpdate(ECS::World& world, float dt) {} };\n"
                     "template <class Base> struct Logged : Base { void Fire(int count) override {} };\n"
                     "struct Gun : Logged<Alone> {};\n");
    Write("Doors.h", "#include \"Bases.h\"\n"
                     "struct Doors : Timed { Doors() : Timed(3) {} };\n"
                     "template <class Self> struct Turret : Hidden {};\n");
    Write("Gates.cpp", "#include \"Bases.h\"\nstruct Gates : Armed { void Fire(int count) override {} };\n");

    EXPECT_EQ((Names{"Bases.h:5 IsNotAbstract<Alone>", "Bases.h:5 CanBeCreated<Alone>", "Doors.h:2 IsNotAbstract<Doors>",
                     "Doors.h:2 CanBeCreated<Doors>"}),
              Checks("IsNotAbstract|CanBeCreated"));
    const std::string text = Scan("--detect-system-base", "SystemBase");
    EXPECT_NE(std::string::npos,
              text.find("IsNotAbstract<Alone>, \"the engine cannot create the system 'Alone', because it is abstract: it does not define "
                        "a function that is declared with `= 0`. Fix: define the function in the system with `override`. Make a base "
                        "for the systems of another module a template. A system that inherits this one only through a template argument "
                        "is not registered: inherit it directly.\");\n#line 5\nnamespace { struct ge_system_object_3 { Alone ge_object; }; }\n"))
        << text;
}

// ECS::EntitySystem runs the ForEach of the type that it is given. A struct gives it its own type, so the ForEach and the
// Cadence of a system that inherits the struct have no effect. A ForEach that overrides a virtual one runs.
TEST_F(OwnBases, APerEntitySystemWhoseForEachTheEngineDoesNotRunIsReportedAtThatForEach)
{
    Write("Burn.h", "namespace Core {\n"
                    "struct Burn : ECS::EntitySystem<Burn> { void ForEach(Health& health, float dt) {} };\n"
                    "struct Melt : ECS::EntitySystem<Melt> { virtual void ForEach(Health& health, float dt) {} };\n"
                    "template <class Self> struct Fast : Burn { void ForEach(Health& health, float dt) {} };\n"
                    "template <class Self> class Each : ECS::EntitySystem<Self> { public: void ForEach(Health& health, float dt) {} };\n"
                    "}\n");
    Write("Fire.h", "#include \"Burn.h\"\n"
                    "struct FastBurn : Core::Burn {\n"
                    "    float PerSecond = 1.0f;\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "};\n"
                    "struct StepBurn : Core::Burn {\n"
                    "    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;\n"
                    "};\n"
                    "struct FarBurn : Core::Fast<FarBurn> {};\n"
                    "struct EachBurn : Core::Each<EachBurn> {};\n"
                    "struct CopyBurn : ECS::EntitySystem<FastBurn> { void ForEach(Health& health, float dt) {} };\n"
                    "struct TwoBurn : Core::Burn, ECS::EntitySystem<TwoBurn> { void ForEach(Health& health, float dt) {} };\n"
                    "struct ColdMelt : Core::Melt { void ForEach(Health& health, float dt) override {} };\n"
                    "struct WarmMelt : Core::Melt { void ForEach(Health& health, float dt) {} };\n"
                    "struct OwnBurn : Core::Burn {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt) { ForEach(m_Health, dt); }\n"
                    "};\n"
                    "struct ClockBurn : Core::Burn {\n"
                    "    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;\n"
                    "    void OnUpdate(ECS::World& world, float dt) {}\n"
                    "};\n");

    EXPECT_EQ((Names{"Burn.h:2 RunsItsForEach<Core::Burn>", "Burn.h:3 RunsItsForEach<Core::Melt>", "Fire.h:4 RunsItsForEach<FastBurn>",
                     "Fire.h:7 RunsItsForEach<StepBurn>", "Fire.h:9 RunsItsForEach<FarBurn>", "Fire.h:10 RunsItsForEach<EachBurn>",
                     "Fire.h:11 RunsItsForEach<CopyBurn>", "Fire.h:12 HasAnUpdateHook<TwoBurn>",
                     "Fire.h:20 RunsItsForEach<ClockBurn>"}),
              Checks("(?:Runs|HasAnUpdateHook)\\w*"));
    const std::string text = Scan("--detect-system-base", "SystemBase");
    const std::string makeATemplate = "Fix: make the base a template, `template <class Self> struct Burn : ECS::EntitySystem<Self>`, and "
                                      "inherit `Core::Burn<";
    for (const std::string& message :
         {"\"the engine never runs the 'ForEach' of the system 'FastBurn', because its base 'Core::Burn' does not give "
          "ECS::EntitySystem the type 'FastBurn'. " + makeATemplate + "FastBurn>` as public.\"",
          "\"the engine never uses the 'Cadence' of the system 'StepBurn', because its base 'Core::Burn' does not give "
          "ECS::EntitySystem the type 'StepBurn'. " + makeATemplate + "StepBurn>` as public.\"",
          std::string("\"the engine never runs the 'ForEach' of the system 'CopyBurn', because it does not give ECS::EntitySystem its own "
                      "type. Fix: inherit `ECS::EntitySystem<CopyBurn>` as public.\""),
          std::string("of the system 'EachBurn', because its base 'Core::Each' does not give ECS::EntitySystem the type 'EachBurn', or "
                      "inherits it as private. Fix: inherit `Core::Each<EachBurn>` as public, and in 'Core::Each' inherit "
                      "`ECS::EntitySystem<Self>` as public.\""),
          std::string("\"the engine never runs the 'ForEach' of the system 'TwoBurn', because it inherits ECS::EntitySystem more than once. "
                      "Fix: inherit it once, and move the other work to a system of its own.\"")})
        EXPECT_NE(std::string::npos, text.find(message)) << message << "\n" << text;
    EXPECT_EQ("", m_Err.str());
}

// The engine runs a struct with a ForEach on its own. A system that only inherits it would run the same ForEach a second time.
// The engine runs no class, and a system with a hook of its own in place of the one that runs the ForEach does not run it.
TEST_F(OwnBases, ASystemThatOnlyInheritsAPerEntitySystemIsReported)
{
    Write("Burn.h", "struct Burn : ECS::EntitySystem<Burn> { void ForEach(Health& health, float dt) {} };\n"
                    "class Quiet : public ECS::EntitySystem<Quiet> { public: void ForEach(Health& health, float dt) {} };\n"
                    "struct Glow : Burn {};\n"
                    "struct Ember : Glow { void OnStart(ECS::World& world) {} };\n"
                    "struct Whisper : Quiet {};\n"
                    "struct Watch : Burn { void OnUpdate(ECS::World& world, float dt) {} };\n"
                    "struct Drip : ECS::EntitySystem<Drip> {\n"
                    "    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "};\n"
                    "struct Pour : Drip { void OnFixedUpdate(ECS::World& world, float dt) {} };\n"
                    "struct Leak : Drip { void OnUpdate(ECS::World& world, float dt) {} };\n"
                    "struct Heater { virtual void ForEach(Health& health, float dt) = 0; };\n"
                    "struct Stove : Burn, Heater { void ForEach(Health& health, float dt) override {} };\n"
                    "struct Timed : ECS::SystemBase { void OnStart(ECS::World& world) {} };\n"
                    "struct Kettle : Burn, Timed {};\n");

    EXPECT_EQ((Names{"Burn.h:1 RunsItsForEach<Burn>", "Burn.h:3 RunsForEachOnce<Glow, Burn>", "Burn.h:4 RunsForEachOnce<Ember, Glow>",
                     "Burn.h:4 RunsForEachOnce<Ember, Burn>", "Burn.h:9 RunsItsForEach<Drip>",
                     "Burn.h:12 RunsForEachOnce<Leak, Drip>", "Burn.h:14 RunsForEachOnce<Stove, Burn>",
                     "Burn.h:16 RunsForEachOnce<Kettle, Burn>"}),
              Checks("Runs\\w+"));
    const std::string text = Scan("--detect-system-base", "SystemBase");
    EXPECT_NE(std::string::npos,
              text.find("\"the engine runs the 'ForEach' of the system 'Burn' twice, once for it and once for 'Glow', which has none of its "
                        "own. Fix: make the base a template, `template <class Self> struct Burn : ECS::EntitySystem<Self>`, and inherit "
                        "`Burn<Glow>` as public.\""))
        << text;
    EXPECT_EQ("", m_Err.str());
}

// A base can have its ForEach from a template. The text names that template with its other arguments: a system inherits it
// itself, or the base becomes a template that inherits it. A base with a ForEach of its own has only the second way, and so has
// one that inherits another struct.
TEST_F(OwnBases, TheFixForABaseThatInheritsATemplateKeepsThatTemplate)
{
    Write("Fire.h", "namespace Core {\n"
                    "template <class Self, class Key = int> struct Burning : ECS::EntitySystem<Self> { void ForEach(Health& health, float dt) {} };\n"
                    "struct Fire : Burning<Fire, Pair<int, Fire>> { float Heat = 1.0f; };\n"
                    "struct Ember : Burning<Ember> { void ForEach(Health& health, float dt) {} };\n"
                    "struct Ash : Ember {};\n"
                    "struct Dust : Ash {};\n"
                    "}\n"
                    "struct BlueFire : Core::Fire {};\n");

    const std::string text = Scan("--detect-system-base", "SystemBase");
    for (const char* fix : {"'BlueFire', which has none of its own. Fix: inherit `Core::Burning<BlueFire, Pair<int, BlueFire>>` as public, or make "
                            "the base a template, `template <class Self> struct Fire : Core::Burning<Self, Pair<int, Self>>`, and inherit "
                            "`Core::Fire<BlueFire>` as public.\"",
                            "'Core::Ash', which has none of its own. Fix: make the base a template, `template <class Self> struct Ember : "
                            "Core::Burning<Self>`, and inherit `Core::Ember<Core::Ash>` as public.\"",
                            "'Core::Dust', which has none of its own. Fix: make the base a template, `template <class Self> struct Ash : "
                            "Core::Ember<Self>`, and inherit `Core::Ash<Core::Dust>` as public.\""})
        EXPECT_NE(std::string::npos, text.find(fix)) << fix << "\n" << text;
    EXPECT_EQ("", m_Err.str());
}

// A function that overrides one of an interface is virtual too, so a system can override it once more. An OnUpdate of a base
// runs in place of the ForEach also in the system that inherits this base. Only the ForEach that runs in both runs twice.
TEST_F(OwnBases, ASystemThatInheritsAnOverrideOrAHookRunsNoForEachOfItsBaseTwice)
{
    Write("Work.h", "struct Work { virtual void ForEach(Health& health, float dt) = 0; };\n"
                    "struct Brew : ECS::EntitySystem<Brew>, Work { void ForEach(Health& health, float dt) override {} };\n"
                    "struct FastBrew : Brew { void ForEach(Health& health, float dt) override {} };\n"
                    "struct IcedBrew : FastBrew { float Ice = 1.0f; };\n"
                    "struct Heat : ECS::EntitySystem<Heat> { void ForEach(Health& health, float dt) {} };\n"
                    "struct Watch : Heat { void OnUpdate(ECS::World& world, float dt) {} };\n"
                    "struct NightWatch : Watch { int Hour = 0; };\n");

    EXPECT_EQ((Names{"Work.h:2 RunsItsForEach<Brew>", "Work.h:4 RunsForEachOnce<IcedBrew, FastBrew>", "Work.h:5 RunsItsForEach<Heat>"}),
              Checks("Runs\\w+"));
    EXPECT_EQ("", m_Err.str());
}

// An OnUpdate can run the ForEach that it hides, also through another function of the base, in the struct or in a source file. The
// system that inherits the base then runs that ForEach once more. A call of the OnUpdate does not say what it runs.
TEST_F(OwnBases, ASystemThatInheritsAHookThatRunsTheForEachIsReported)
{
    Write("Heat.h", "struct Heat : ECS::EntitySystem<Heat> {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt) { ECS::EntitySystem<Heat>::OnUpdate(world, dt); }\n"
                    "};\n"
                    "struct HotHeat : Heat { int Hour = 0; };\n"
                    "struct Cold : ECS::EntitySystem<Cold> {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt);\n"
                    "};\n"
                    "struct ColdSnap : Cold { int Hour = 0; };\n"
                    "struct Damp : ECS::EntitySystem<Damp> {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt); void Reset();\n"
                    "};\n"
                    "struct DampNight : Damp { int Hour = 0; };\n"
                    "struct Step : ECS::EntitySystem<Step> {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt) { Go(dt); }\n"
                    "    void Go(float dt) { ForEach(m_Health, dt); }\n"
                    "};\n"
                    "struct StepNight : Step { int Hour = 0; };\n"
                    "struct Rest : Damp { void OnUpdate(ECS::World& world, float dt) { Go(world, dt); } void Go(ECS::World& world, float dt); };\n"
                    "struct RestNight : Rest { int Hour = 0; };\n"
                    "struct Late : Cold { void OnUpdate(ECS::World& world, float dt) { Go(world, dt); } void Go(ECS::World& world, float dt); };\n"
                    "struct LateNight : Late { int Hour = 0; };\n"
                    "template <class Self> struct Burning : ECS::EntitySystem<Self> {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt);\n"
                    "};\n"
                    "template <class Self> void Burning<Self>::OnUpdate(ECS::World& world, float dt) { this->ForEach(m_Health, dt); }\n"
                    "struct Fire : Burning<Fire> { int Hour = 0; };\n"
                    "struct BlueFire : Fire { int Hour = 0; };\n"
                    "struct Steam : ECS::EntitySystem<Steam> {\n"
                    "    void ForEach(Health& health, float dt) {}\n"
                    "    friend void Damp::Reset();\n"
                    "    void OnStart(ECS::World& world) { ForEach(m_Health, 0.0f); }\n"
                    "};\n");
    Write("Heat.cpp", "#include \"Heat.h\"\n"
                      "void Damp::OnUpdate(ECS::World& world, float dt) { if (dt > 0.0f) { ++m_Count; } }\n"
                      "void Tick(Cold& cold, Damp& damp, ECS::World& world) { cold.Cold::OnUpdate(world, 0.1f); damp.Damp::OnUpdate(world, 0.1f); }\n"
                      "void Cold::OnUpdate(ECS::World& world, float dt) { if (dt > 0.0f) { ++m_Count; } ForEach(m_Health, dt); }\n"
                      "void Rest::Go(ECS::World& world, float dt) { Damp::OnUpdate(world, dt); }\n"
                      "void Late::Go(ECS::World& world, float dt) { Cold::OnUpdate(world, dt); }\n");

    EXPECT_EQ((Names{"Heat.h:5 RunsForEachOnce<HotHeat, Heat>", "Heat.h:10 RunsForEachOnce<ColdSnap, Cold>",
                     "Heat.h:21 RunsForEachOnce<StepNight, Step>", "Heat.h:25 RunsForEachOnce<LateNight, Late>",
                     "Heat.h:25 RunsForEachOnce<LateNight, Cold>", "Heat.h:32 RunsForEachOnce<BlueFire, Fire>"}),
              Checks("RunsForEachOnce"));
}

// The OnUpdate of a base can call the one of a further base by its name. It runs the ForEach when that one does, or when that
// base has none of its own and so has the one of EntitySystem.
TEST_F(OwnBases, AHookThatCallsTheHookOfAFurtherBaseRunsWhatThatOneRuns)
{
    const std::string body = " { void OnUpdate(ECS::World& world, float dt) { if (On) CALL::OnUpdate(world, dt); } };\n";
    const auto calls = [&body](const char* call) { return std::regex_replace(body, std::regex("CALL"), call); };
    Write("Watch.h", "struct Clock : ECS::SystemBase { void OnUpdate(ECS::World& world, float dt) { ++Ticks; } int Ticks = 0; };\n"
                     "namespace Core {\n"
                     "struct Heat : ECS::EntitySystem<Heat> { void ForEach(Health& health, float dt) {} };\n"
                     "template <class Self> struct Warming : ECS::EntitySystem<Self> { void ForEach(Health& health, float dt) {} };\n"
                     "}\n"
                     "struct Watch : Core::Heat" + calls("Core::Heat") +
                     "struct NightWatch : Watch { int Hour = 0; };\n"
                     "struct LateWatch : Watch" + calls("this->Watch") +
                     "struct LastWatch : LateWatch { int Hour = 0; };\n"
                     "struct Warm : Core::Warming<Warm>" + calls("Core::Warming<Warm>") +
                     "struct WarmNight : Warm { int Hour = 0; };\n"
                     "struct Named : Core::Heat { using Super = Core::Heat; void OnUpdate(ECS::World& world, float dt) { Super::OnUpdate(world, dt); } };\n"
                     "struct NamedNight : Named { int Hour = 0; };\n"
                     "struct Timed : Clock, Core::Heat" + calls("Clock") +
                     "struct TimedNight : Timed { int Hour = 0; };\n"
                     "struct Logged : Core::Heat" + calls("Log") +
                     "struct LoggedNight : Logged { int Hour = 0; };\n"
                     "struct Paced : Clock, Core::Heat" + calls("Core::Heat") +
                     "struct PacedNight : Paced { int Hour = 0; };\n"
                     "struct Again : Core::Heat { void OnUpdate(ECS::World& world, float dt) {} void Tick() { Again::OnUpdate(*World, 0.1f); } };\n"
                     "struct AgainNight : Again { int Hour = 0; };\n");

    EXPECT_EQ((Names{"Watch.h:7 RunsForEachOnce<NightWatch, Watch>", "Watch.h:7 RunsForEachOnce<NightWatch, Core::Heat>",
                     "Watch.h:9 RunsForEachOnce<LastWatch, LateWatch>", "Watch.h:9 RunsForEachOnce<LastWatch, Watch>",
                     "Watch.h:9 RunsForEachOnce<LastWatch, Core::Heat>", "Watch.h:11 RunsForEachOnce<WarmNight, Warm>",
                     "Watch.h:13 RunsForEachOnce<NamedNight, Named>", "Watch.h:13 RunsForEachOnce<NamedNight, Core::Heat>",
                     "Watch.h:19 RunsForEachOnce<PacedNight, Paced>", "Watch.h:19 RunsForEachOnce<PacedNight, Core::Heat>"}),
              Checks("RunsForEachOnce"));
}

// A ForEach with other parameters than the virtual one of the base is another function, and only `override` makes the compiler
// say so. The registration asks the compiler for a ForEach without it, when only the hook of EntitySystem can run the ForEach.
TEST_F(OwnBases, AForEachBesideAVirtualOneThatItDoesNotOverrideIsReported)
{
    Write("Melt.h", "struct Melt : ECS::EntitySystem<Melt> { virtual void ForEach(Health& health, float dt) {} };\n"
                    "struct WarmMelt : Melt {\n"
                    "    void ForEach(const Health& health, float dt) {}\n"
                    "};\n"
                    "struct ColdMelt : Melt { void ForEach(Health& health, float dt) override {} };\n"
                    "struct OwnMelt : Melt {\n"
                    "    void ForEach(int count) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt) { ForEach(3); }\n"
                    "};\n"
                    "struct TwoMelt : Melt, ECS::EntitySystem<TwoMelt> { void ForEach(Health& health, float dt) override {} };\n"
                    "struct SpareMelt : Melt { void ForEach(int count) {} void OnStart(ECS::World& world) { ForEach(3); } };\n"
                    "struct FarMelt : Melt { void ForEach(int count) {} void OnStart(ECS::World& world); };\n"
                    "struct Zone : Melt {\n"
                    "    virtual void ForEach(Health& health, float dt, float scale) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt) { ForEach(m_Health, dt, 2.0f); }\n"
                    "};\n"
                    "struct HotZone : Zone { void ForEach(Health& health, float dt, float scale) {} };\n"
                    "struct NewMelt : Melt { void ForEach(int count) {} void OnStart(ECS::World& world) {} };\n");
    Write("Melt.cpp", "#include \"Melt.h\"\nvoid FarMelt::OnStart(ECS::World& world) { ForEach(3); }\n");

    EXPECT_EQ((Names{"Melt.h:1 RunsItsForEach<Melt>", "Melt.h:3 OverridesForEach<WarmMelt>", "Melt.h:10 HasAnUpdateHook<TwoMelt>",
                     "Melt.h:18 OverridesForEach<NewMelt>"}),
              Checks("(?:Runs|Overrides|HasAnUpdateHook)\\w*"));
    const std::string text = Scan("--detect-system-base", "SystemBase");
    EXPECT_NE(std::string::npos,
              text.find("\"the engine never runs the 'ForEach' of the system 'WarmMelt', because it does not override the virtual one of "
                        "its base 'Melt'. Fix: give it the parameters of that one, with no `const` after them, and write `override`.\""))
        << text;
    EXPECT_EQ("", m_Err.str());
}

// A base can give the rate to the systems that inherit it, which have the hook. The base alone has no use for the rate.
TEST_F(OwnBases, ABaseWithTheRateOfOnFixedUpdateNeedsNoOnFixedUpdate)
{
    Write("Bases.h", "struct TenHertz : ECS::SystemBase {\n"
                     "    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);\n"
                     "};\n");
    Write("Walk.h", "#include \"Bases.h\"\n"
                    "struct Walk : TenHertz { void OnFixedUpdate(ECS::World& world, float dt) {} };\n");

    const Names checks = Checks();
    EXPECT_EQ(1, std::count(checks.begin(), checks.end(), "Bases.h:2 FixedUpdateRateFits<TenHertz>"));
    EXPECT_EQ(0, std::count(checks.begin(), checks.end(), "Bases.h:2 FixedUpdateRateHasItsHook<TenHertz>"));
    EXPECT_EQ(1, std::count(checks.begin(), checks.end(), "Walk.h:2 FixedUpdateRateHasItsHookOrAWrongOne<Walk>"));
    EXPECT_EQ("", m_Err.str());
}

// A template and a class are no systems that the engine runs, so each system that inherits one answers for its hooks and
// constants, at its own line: the mistake can be in the way it inherits them. A name in the system hides the one in the base,
// and a base that is no system has functions of its own.
TEST_F(OwnBases, TheHooksAndConstantsOfABaseAreCheckedForTheSystemThatInheritsThem)
{
    Write("Bases.h", "template <class Self> struct Ticking : ECS::SystemBase {\n"
                     "    void OnUpdate(float dt) {}\n"
                     "    static constexpr ECS::SystemRate Rate = ECS::SystemRate::Hz(10.0);\n"
                     "};\n"
                     "class Stepping : public ECS::SystemBase {\n"
                     "    void OnFixedUpdate(ECS::World& world, float dt) {}\n"
                     "};\n"
                     "struct Widget { void OnStart(int value) {} float Time; };\n");
    Write("Doors.h", "#include \"Bases.h\"\n"
                     "struct Doors : Ticking<Doors>, Widget {};\n"
                     "struct Gates : Ticking<Gates> { void OnUpdate(ECS::World& world, float dt) {} float Rate; };\n"
                     "struct Locks : Stepping {};\n");

    EXPECT_EQ((Names{"Doors.h:2 OnUpdateFits<Doors>", "Doors.h:2 RateFits<Doors>", "Doors.h:3 OnUpdateFits<Gates>",
                     "Doors.h:3 RateFits<Gates>", "Doors.h:4 OnFixedUpdateFits<Locks>"}),
              Checks());
    const std::string text = Scan("--detect-system-base", "SystemBase");
    for (const char* message :
         {"\"the engine cannot call the hook 'OnFixedUpdate' of the system 'Locks', which its base 'Stepping' declares. Fix: declare it "
          "public as `void OnFixedUpdate(ECS::World& world, float dt)` in the base or in the system, inherit the base as public, or give "
          "a function of your own another name.\"",
          "\"the engine cannot call the hook 'OnUpdate' of the system 'Gates'. Fix: declare it public as `void OnUpdate(ECS::World& world, "
          "float dt)`, or give a function of your own another name.\"",
          "\"the system 'Doors', through its base 'Ticking', has "})
        EXPECT_NE(std::string::npos, text.find(message)) << message << "\n" << text;
    EXPECT_EQ("", m_Err.str());
}

// The registration asks the compiler for the Order of each system that names one, and for the parameters of each ForEach. The
// compiler knows which of them the engine calls, so a system with an update hook of its own is asked too.
TEST_F(OwnBases, TheOrderAndTheForEachOfASystemAreChecked)
{
    Write("Walk.h", "struct Late : ECS::SystemBase {\n"
                    "    float Order = 1.0f;\n"
                    "    void OnUpdate(ECS::World& world, float dt) {}\n"
                    "};\n"
                    "struct Walk : ECS::EntitySystem<Walk> {\n"
                    "    void ForEach(Leg& leg) {}\n"
                    "};\n"
                    "struct Runs : ECS::EntitySystem<Runs> {\n"
                    "    void ForEach(int count) {}\n"
                    "    void OnUpdate(ECS::World& world, float dt) { ForEach(3); }\n"
                    "};\n");

    EXPECT_EQ((Names{"Walk.h:2 OrderFits<Late>", "Walk.h:6 ForEachFits<Walk>", "Walk.h:9 ForEachFits<Runs>"}),
              Checks("(?:Order|ForEach)Fits"));
    EXPECT_EQ("", m_Err.str());
}

// A function named Cadence is no constant that EntitySystem reads, so the registration asks the compiler what it returns.
TEST_F(OwnBases, AFunctionNamedCadenceIsChecked)
{
    Write("Walk.h", "struct Walk : ECS::EntitySystem<Walk> {\n"
                    "    static ECS::SystemCadence Cadence() { return ECS::SystemCadence::Simulation; }\n"
                    "    void ForEach(Leg& leg, float dt) {}\n"
                    "};\n");

    EXPECT_EQ((Names{"Walk.h:2 CadenceFits<Walk>", "Walk.h:2 CadenceIsReadable<Walk>"}), Checks("Cadence\\w+"));
    EXPECT_EQ("", m_Err.str());
}

// A system that reads a constant of its base does not hide it, so the checks of the base's declaration stay.
TEST_F(OwnBases, AUseOfAConstantOfABaseIsNoDeclaration)
{
    Write("Steps.h", "template <class Self> struct InSteps : ECS::EntitySystem<Self> {\n"
                     "    static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;\n"
                     "};\n"
                     "struct Walks : InSteps<Walks> { void OnStart(ECS::World& world) { if (Cadence == Other) {} } void ForEach(Leg& leg, float dt) {} };\n"
                     "struct Runs : InSteps<Runs> { int Cadence = 0; void ForEach(Leg& leg, float dt) {} };\n");

    EXPECT_EQ((Names{"Steps.h:4 OnStartFits<Walks>", "Steps.h:4 CadenceFits<Walks>", "Steps.h:4 CadenceIsReadable<Walks>",
                     "Steps.h:4 CadenceIsPublic<Walks>", "Steps.h:5 CadenceFits<Runs>", "Steps.h:5 CadenceIsReadable<Runs>"}),
              Checks());
    EXPECT_EQ("", m_Err.str());
}

// The error is at the slip, once for all systems that inherit it. A base can have the right name, and then a near one is no slip.
TEST_F(OwnBases, AMisspelledConstantOfABaseIsReportedOnce)
{
    Write("Bases.h", "namespace Core {\n"
                     "template <class Self> struct Slow : ECS::SystemBase {\n"
                     "    static constexpr ECS::SystemRate FixedUpdateRat = ECS::SystemRate::Hz(10.0);\n"
                     "};\n"
                     "template <class Self> struct InSteps : ECS::EntitySystem<Self> {\n"
                     "    static constexpr ECS::SystemCadence Cadenze = ECS::SystemCadence::Simulation;\n"
                     "};\n"
                     "template <class Self> struct Fast : ECS::SystemBase {\n"
                     "    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(60.0);\n"
                     "};\n"
                     "struct Meter { static constexpr ECS::SystemRate FixedUpdateRates = ECS::SystemRate::Hz(1.0); };\n"
                     "}\n");
    Write("Game.h", "#include \"Bases.h\"\n"
                    "struct Doors : Core::Slow<Doors> { void OnFixedUpdate(ECS::World& world, float dt) {} };\n"
                    "struct Gates : Core::Slow<Gates> { void OnFixedUpdate(ECS::World& world, float dt) {} };\n"
                    "struct Walks : Core::InSteps<Walks> { void ForEach(Leg& leg, float dt) {} };\n"
                    "struct Runs : Core::Fast<Runs>, Core::Meter {\n"
                    "    static constexpr ECS::SystemRate FixedUpdateRato = ECS::SystemRate::Hz(2.0);\n"
                    "    void OnFixedUpdate(ECS::World& world, float dt) {}\n"
                    "};\n");

    EXPECT_EQ(1, GameEngine::ComponentScanner::Run({"--in", Text(m_Module), "--out", Text(m_Generated), "--detect-system-base", "SystemBase"},
                                                   m_Out, m_Err));
    const std::string messages = m_Err.str();
    EXPECT_EQ(3, std::count(messages.begin(), messages.end(), '\n')) << "two errors and the line that ends them:\n" << messages;
    EXPECT_NE(std::string::npos, messages.find("/Bases.h:3: nothing reads 'FixedUpdateRat' of the system 'Core::Slow'. Did you mean the "
                                               "constant 'FixedUpdateRate'?"))
        << messages;
    EXPECT_NE(std::string::npos, messages.find("/Bases.h:6: nothing reads 'Cadenze' of the system 'Core::InSteps'. Did you mean the "
                                               "constant 'Cadence'?"))
        << messages;
}

// A rate needs its hook. When a base declares that hook in a form that the engine cannot call, only the hook is the mistake.
TEST_F(OwnBases, ARateBesideAWrongHookOfABaseGivesOneError)
{
    Write("Walk.h", "template <class Self> struct Stepping : ECS::SystemBase { void OnFixedUpdate(float dt) {} };\n"
                    "struct Walk : Stepping<Walk> {\n"
                    "    static constexpr ECS::SystemRate FixedUpdateRate = ECS::SystemRate::Hz(10.0);\n"
                    "};\n");

    EXPECT_EQ((Names{"Walk.h:2 OnFixedUpdateFits<Walk>", "Walk.h:3 FixedUpdateRateFits<Walk>",
                     "Walk.h:3 FixedUpdateRateHasItsHookOrAWrongOne<Walk>", "Walk.h:3 FixedUpdateRateUsesTheStep<Walk>"}),
              Checks());
}

// A library in the module can have bases with the names of the engine's bases. A name means the type that C++ finds.
TEST_F(OwnBases, ABaseOfALibraryWithTheNameOfAnEngineBaseIsNotTheEngines)
{
    Write("Library.h", "namespace Library {\n"
                       "struct ComponentBase { int Id; };\n"
                       "struct SystemBase { virtual void Update() = 0; };\n"
                       "struct Body : ComponentBase { float Mass; };\n"
                       "struct Physics : SystemBase { void Update() override {} };\n"
                       "}\n");
    Write("Game.h", "#include \"Library.h\"\n"
                    "using namespace ECS;\n"
                    "inline void Test() { struct ComponentBase {}; struct SystemBase {}; }\n"
                    "struct Health : ComponentBase { float Value; };\n"
                    "struct Doors : SystemBase { void OnStart(ECS::World& world) {} };\n");

    EXPECT_EQ((Names{"Health.Value"}), Components());
    EXPECT_EQ((Names{"Doors"}), Systems());
    EXPECT_EQ("", m_Err.str());
}

// The search for a base ends in each of these, and a name in the base clause of a base is looked up from that base.
TEST_F(OwnBases, ABaseIsFoundWhereCppFindsIt)
{
    Write("Bases.h", "namespace Other { struct Marked {}; }\n"
                     "namespace Core {\n"
                     "struct Marked : ECS::ComponentBase {};\n"
                     "struct Counted : Marked {};\n"
                     "#if GAME_WIDE\n"
                     "struct Stat : ECS::ComponentBase { double Value; };\n"
                     "#else\n"
                     "struct Stat : ECS::ComponentBase { float Value; };\n"
                     "#endif\n"
                     "template <int Count> struct Chain : Chain<Count - 1> {};\n"
                     "template <> struct Chain<0> {};\n"
                     "}\n");
    Write("Health.h", "#include \"Bases.h\"\n"
                      "using namespace Core;\n"
                      "struct Mana : Core::Counted { int Value; };\n"
                      "struct Health : Stat {};\n"
                      "struct Links : Core::Chain<2> { int Count; };\n"
                      "struct Rope : ECS::ComponentBase, Core::Chain<2> { int Length; };\n");

    EXPECT_EQ((Names{"Core::Stat.Value", "Mana.Value", "Health.Value", "Rope.Length"}), Components());
}

// A base of another module can have the name of a type that this module declares in a namespace.
TEST_F(OwnBases, ATypeThatTheNameDoesNotMeanIsNoBase)
{
    Write("Bases.h", "#include \"Geometry/Marker.h\"\n"
                     "namespace UI { struct Marker : ECS::ComponentBase { float Size; }; }\n"
                     "namespace AI { struct Worker : ECS::SystemBase { void OnUpdate(ECS::World& world, float dt) {} }; }\n"
                     "struct Waypoint : Marker {};\n"
                     "struct Miner : Worker { void Dig() {} };\n");

    EXPECT_EQ((Names{"UI::Marker.Size"}), Components());
    EXPECT_EQ((Names{"AI::Worker"}), Systems());
    EXPECT_EQ("", m_Err.str());
}

TEST_F(OwnBases, AUsingLineOrANamespaceAliasMakesTheNameOfABaseVisible)
{
    Write("Bases.h", "namespace Left { struct Same : ECS::ComponentBase {}; }\n"
                     "namespace Right { struct Same : ECS::ComponentBase {}; namespace Data { struct Stat : ECS::ComponentBase {}; } }\n"
                     "namespace Deep = Right::Data;\n");
    Write("Game.h", "#include \"Bases.h\"\n"
                    "namespace Game { using namespace Left; using namespace Deep; struct Sword : Same { float Edge; }; }\n"
                    "namespace Menu { using Right::Same; struct Button : Same { float Width; }; }\n"
                    "namespace Right { using namespace Data; struct Mana : Stat { float Value; }; }\n"
                    "struct Health : Deep::Stat { float Current; };\n"
                    "inline void Draw() { using namespace Left; }\n"
                    "struct Rust : Same { float Depth; };\n");

    EXPECT_EQ((Names{"Game::Sword.Edge", "Menu::Button.Width", "Right::Mana.Value", "Health.Current"}), Components());
    EXPECT_EQ("", m_Err.str());
}

// A type in a scope around the line hides the one that `using namespace` opens further out.
TEST_F(OwnBases, ATypeOfTheScopeHidesOneThatAUsingLineOpens)
{
    Write("Game.h", "namespace Left { struct Same : ECS::ComponentBase { float A; }; }\n"
                    "namespace Game {\n"
                    "struct Same { float B; };\n"
                    "namespace Items { using namespace Left; struct Sword : Same {}; }\n"
                    "}\n");

    EXPECT_EQ((Names{"Left::Same.A"}), Components());
    EXPECT_EQ("", m_Err.str());
}

TEST_F(OwnBases, ASourceFileSeesTheUsingLinesOfTheHeaders)
{
    Write("Bases.h", "namespace Core { struct Stat : ECS::ComponentBase { float Value; }; }\nusing namespace Core;\n");
    Write("Health.cpp", "#include \"Bases.h\"\nstruct Health : Stat {};\n");

    EXPECT_EQ((Names{"Core::Stat.Value"}), Components());
    EXPECT_NE(std::string::npos, m_Err.str().find("Health.cpp:2: the component 'Health' is not registered")) << m_Err.str();
}

TEST_F(OwnBases, AComponentWhoseBaseHasAFieldThatItCannotHaveIsAnError)
{
    Write("Health.h", "namespace Core { template <class Self> struct Linked : ECS::ComponentBase { Self* Next; }; }\n"
                      "struct Health : Core::Linked<Health> {};\n");

    EXPECT_EQ(1, GameEngine::ComponentScanner::Run(
                     {"--in", Text(m_Module), "--out", Text(m_Generated), "--detect-base", "ComponentBase"}, m_Out, m_Err));
    EXPECT_NE(std::string::npos, m_Err.str().find("Health.h:2: the component 'Health' is not registered, because its base "
                                                  "'Core::Linked' has the field 'Next', which is a pointer.")) << m_Err.str();
}
