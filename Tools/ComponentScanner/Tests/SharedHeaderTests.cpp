// What a module's component scan takes from the headers of other modules and of the engine: the names of
// the enums that its fields name, and nothing else.
#include "ComponentScanner.h"

#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace
{

// A module in Module/, and a package whose public headers are in a folder with the characters that a
// make-style dependency file escapes.
class SharedHeaders : public ::testing::Test
{
protected:
    const GameEngine::TestUtils::ScopedTempDir m_Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("SharedHeaders")};
    const fs::path m_Module = m_Folder.Path() / "Module";
    const fs::path m_Public = m_Folder.Path() / "Sim $1 #2" / "Include";
    const fs::path m_Generated = m_Folder.Path() / "Out.gen.cpp";
    const fs::path m_DepFile = m_Folder.Path() / "Out.gen.d";
    std::ostringstream m_Out;
    std::ostringstream m_Err;

    static std::string Text(const fs::path& path)
    {
        const std::u8string text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    }

    static void Write(const fs::path& file, std::string_view text)
    {
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << text;
    }

    static std::string Read(const fs::path& file)
    {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    // The scan of the module build: `mode` is --detect-base ComponentBase or --detect-system-base SystemBase.
    std::string Scan(std::vector<std::string> mode = {"--detect-base", "ComponentBase"})
    {
        const fs::path roots = m_Folder.Path() / "include_folders.txt";
        Write(roots, Text(m_Public) + "\n");
        std::vector<std::string> args{"--in",       Text(m_Module),    "--out",    Text(m_Generated),
                                      "--enum-include-root-list", Text(roots), "--depfile", Text(m_DepFile)};
        args.insert(args.end(), mode.begin(), mode.end());
        EXPECT_EQ(0, GameEngine::ComponentScanner::Run(args, m_Out, m_Err)) << m_Err.str();
        return Read(m_Generated);
    }
};

bool Contains(const std::string& text, std::string_view part)
{
    return text.find(part) != std::string::npos;
}

} // namespace

TEST_F(SharedHeaders, AFieldGetsTheNamesOfAnEnumInAPublicHeaderOfAnotherModule)
{
    Write(m_Public / "Sim" / "Door.h", "#pragma once\nnamespace Sim { enum class DoorState : uint8 { Shut, Open = 4 };\n"
                                    "inline void Reset() { using DoorState = int; } }\n");
    Write(m_Module / "Gate.h", "#include \"Sim/Door.h\"\nstruct Gate : ECS::ComponentBase { Sim::DoorState State; };\n");

    const std::string generated = Scan();
    EXPECT_TRUE(Contains(generated, "GE_REFLECT_ENUM_TABLE_BEGIN(DoorState)\n"
                                    "    GE_REFLECT_ENUM_TABLE_VALUE(\"Shut\", 0)\n"
                                    "    GE_REFLECT_ENUM_TABLE_VALUE(\"Open\", 4)\n"))
        << generated;
    EXPECT_TRUE(Contains(generated, "GE_REFLECT_ENUM_FIELD(Gate, State, DoorState)")) << generated;
    EXPECT_EQ("", m_Err.str());
}

TEST_F(SharedHeaders, AMissingIncludeRootListIsAnErrorThatNamesTheFile)
{
    fs::create_directories(m_Module);
    const std::string missing = Text(m_Folder.Path() / "none.txt");
    EXPECT_EQ(2, GameEngine::ComponentScanner::Run({"--in", Text(m_Module), "--enum-include-root-list", missing, "--dry-run"},
                                                   m_Out, m_Err));
    EXPECT_EQ("Cannot read the --enum-include-root-list file " + missing + "\n", m_Err.str());
}

// The module of a shared header registers its components and systems. A second registration here would
// give the engine two of each.
TEST_F(SharedHeaders, TheComponentsAndTheSystemsOfASharedHeaderAreNotRegistered)
{
    Write(m_Public / "Sim" / "Door.h",
          "#pragma once\nnamespace Sim {\nenum class DoorState { Shut, Open };\n"
          "struct Door : ECS::ComponentBase { DoorState State; };\n"
          "struct DoorSystem : ECS::SystemBase { void OnUpdate(ECS::World&, float) override; };\n}\n");
    Write(m_Module / "Gate.h",
          "#include \"Sim/Door.h\"\nstruct Gate : ECS::ComponentBase { Sim::DoorState State; };\n"
          "struct GateSystem : ECS::SystemBase { void OnUpdate(ECS::World&, float) override; };\n");

    const std::string components = Scan();
    EXPECT_TRUE(Contains(components, "GE_REFLECT_ENUM_FIELD(Gate, State, DoorState)")) << components;
    EXPECT_FALSE(Contains(components, "Sim::Door")) << components;
    const std::string systems = Scan({"--detect-system-base", "SystemBase"});
    EXPECT_TRUE(Contains(systems, "GateSystem")) << systems;
    EXPECT_FALSE(Contains(systems, "DoorSystem")) << systems;
}

// The build runs the scan again for an edit of a header in the dependency file. Each header that the lookup
// read is there: an edit of Links.h can include another header, and the fix of the name that two enums
// share is an edit of Speed.h or of Power.h, although no field has names before it.
TEST_F(SharedHeaders, TheDependencyFileListsEachHeaderThatTheLookupRead)
{
    Write(m_Public / "Sim" / "Links.h", "#pragma once\n#include \"Sim/Power.h\"\n#include \"Sim/Speed.h\"\n");
    Write(m_Public / "Sim" / "Power.h", "#pragma once\nnamespace Power { enum class Mode { Off, On }; }\n");
    Write(m_Public / "Sim" / "Speed.h", "#pragma once\nnamespace Speed { enum class Mode { Slow, Fast }; }\n");
    Write(m_Public / "Sim" / "Unused.h", "#pragma once\nenum class Unused { A };\n");
    Write(m_Module / "Gear.h",
          "#include \"Sim/Links.h\"\nstruct Gear : ECS::ComponentBase { Power::Mode Engine; Speed::Mode Box; };\n");

    const std::string generated = Scan();
    EXPECT_FALSE(Contains(generated, "GE_REFLECT_ENUM_FIELD")) << generated;
    EXPECT_TRUE(Contains(m_Err.str(), "the enum name `Mode` stands for two enums")) << m_Err.str();
    const std::string dependencies = Read(m_DepFile);
    for (const std::string_view header : {"Links.h", "Power.h", "Speed.h"})
        EXPECT_TRUE(Contains(dependencies, "/Sim\\ $$1\\ \\#2/Include/Sim/" + std::string(header))) << dependencies;
    EXPECT_FALSE(Contains(dependencies, "Unused.h")) << dependencies;
    EXPECT_FALSE(Contains(dependencies, "Gear.h")) << dependencies;
}

// The build compiles only the files of its list, so it does not know that a scan reads another one. The registration of Gate is
// in such a header, and a file of the build includes it through a header of another folder.
TEST_F(SharedHeaders, TheDependencyFileListsEachFileOutsideTheListOfTheBuildThatTheScanRead)
{
    Write(m_Module / "Gate.h", "struct Gate : ECS::ComponentBase { float Angle; };\n");
    Write(m_Module / "Gate.cpp", "#include \"../Shared/All.h\"\n");
    Write(m_Folder.Path() / "Shared" / "All.h", "#include \"../Module/Generated/Table.h\"\n");
    Write(m_Module / "Generated" / "Table.h", "#include \"../Gate.h\"\nGE_REGISTER_COMPONENT(Gate, Angle);\n");
    Write(m_Module / "Generated" / "Plain.h", "struct Plain { float Angle; };\n");
    Write(m_Module / "Generated" / "Table.inl", "inline void Reset() {}\n");
    Write(m_Module / "Generated" / "Old.cpp", "void Old() {}\n");
    const fs::path list = m_Folder.Path() / "build_files.txt";
    Write(list, "Gate.h\nGate.cpp\n");

    const std::string components = Scan({"--detect-base", "ComponentBase", "--build-file-list", Text(list)});
    EXPECT_TRUE(Contains(components, "#include \"Generated/Table.h\"\n")) << components;
    const std::string ofComponents = Read(m_DepFile);
    Scan({"--detect-system-base", "SystemBase", "--build-file-list", Text(list)});
    const std::string ofSystems = Read(m_DepFile);
    for (const std::string_view file : {"/Module/Generated/Table.h", "/Module/Generated/Plain.h", "/Module/Generated/Table.inl"})
    {
        EXPECT_TRUE(Contains(ofComponents, file)) << ofComponents;
        EXPECT_TRUE(Contains(ofSystems, file)) << ofSystems;
    }
    EXPECT_TRUE(Contains(ofComponents, "/Shared/All.h")) << ofComponents;
    EXPECT_FALSE(Contains(ofComponents, "Old.cpp")) << ofComponents;
    EXPECT_FALSE(Contains(ofSystems, "Gate")) << ofSystems;
    EXPECT_EQ("", m_Err.str());
}

// A component can include a header with thousands of types. The scan reads the types of a header only when its text has
// the name of a field's type as a word, and a longer name does not count. The dependency file still lists the header,
// because an edit can add the name.
TEST_F(SharedHeaders, TheTypesOfALargeHeaderThatNamesNoFieldTypeAreNotRead)
{
    std::string large = "#pragma once\nnamespace Api {\nstruct DoorStateInfo { int DoorStates; };\n";
    for (int i = 0; i < 500; ++i)
    {
        const std::string number = std::to_string(i);
        large += "struct Info" + number + "\n{\n    int First;\n    float Second;\n};\nusing Alias" + number + " = Info" + number + ";\n";
    }
    Write(m_Public / "Api" / "Large.h", large + "}\n");
    Write(m_Public / "Sim" / "Door.h", "#pragma once\nnamespace Sim { enum class DoorState { Shut, Open }; }\n");
    Write(m_Module / "Gate.h", "#include \"Api/Large.h\"\n#include \"Sim/Door.h\"\n"
                               "struct Gate : ECS::ComponentBase { Sim::DoorState State; };\n");

    const std::string generated = Scan();
    EXPECT_TRUE(Contains(generated, "GE_REFLECT_ENUM_FIELD(Gate, State, DoorState)")) << generated;
    EXPECT_TRUE(Contains(m_Out.str(), "Included    : 2 headers, types read from 1\n")) << m_Out.str();
    EXPECT_TRUE(Contains(Read(m_DepFile), "/Include/Api/Large.h")) << Read(m_DepFile);
}

// Each field here has a type whose enumerators the scan does not know. Each type has the simple name of
// an enum that the scan can read, or has other enumerators in the other branch of an #if. The field saves a number,
// as it does without the shared header.
TEST_F(SharedHeaders, AFieldDoesNotGetTheNamesOfAnotherTypeWithTheSameSimpleName)
{
    Write(m_Public / "Sim" / "Types.h",
          "#pragma once\nnamespace Power { enum class Flags { Off, On }; enum class Mode { Slow, Fast }; enum class Level { Low, High };\n"
          "enum class Shape { Box, Ball };\n#if GAME_HAS_GAITS\nenum class Gait { Walk, Run };\n#else\nenum class Gait { Walk };\n#endif\n}\n"
          "namespace Audio { enum class Mode : int { Left = 1 << 0, Right = 1 << 1 }; }\n"
          "namespace Game { using Level = Audio::Mode; struct Shape { int Sides; }; }\n");
    Write(m_Module / "Door.h",
          "#include \"Sim/Types.h\"\nnamespace Game {\nenum class Flags : int { Locked = 1 << 0, Open = 1 << 1 };\n"
          "struct Door : ECS::ComponentBase { Flags State; Power::Mode Speed; Audio::Mode Sound; Level Volume; Shape Outline; "
          "Power::Gait Pace; };\n}\n");

    const std::string generated = Scan();
    const std::size_t first = generated.find("GE_REFLECT_ENUM_FIELD(");
    ASSERT_NE(std::string::npos, first) << generated;
    EXPECT_EQ(first, generated.find("GE_REFLECT_ENUM_FIELD(Game::Door, Speed, Mode)")) << generated;
    EXPECT_EQ(first, generated.rfind("GE_REFLECT_ENUM_FIELD(")) << generated;
    EXPECT_EQ("", m_Err.str());
}

// A folder of the include path belongs to another build, which reports the mistakes in it. The module's scan reports
// those of its own headers once, and those of a header outside its folder that no include folder holds.
TEST_F(SharedHeaders, AMarkerMistakeIsReportedByOneBuildOnly)
{
    constexpr std::string_view kMistake = " {\n    Shut, ///< @ge-label Closed\n    Open };\n";
    Write(m_Public / "Sim" / "Door.h", "#pragma once\nenum class DoorState" + std::string(kMistake));
    Write(m_Folder.Path() / "Common" / "Lock.h", "#pragma once\nenum class LockState" + std::string(kMistake));
    Write(m_Module / "Hinge.h", "#pragma once\nenum class HingeState" + std::string(kMistake));
    Write(m_Module / "Gate.h", "#include \"Sim/Door.h\"\n#include \"../Common/Lock.h\"\n#include \"Hinge.h\"\n"
                               "struct Gate : ECS::ComponentBase { DoorState State; LockState Lock; };\n");
    Scan();
    const std::size_t own = m_Err.str().find("Hinge.h:3: a marker in a documentation comment");
    EXPECT_NE(std::string::npos, own) << m_Err.str();
    EXPECT_EQ(own, m_Err.str().rfind("Hinge.h:3:")) << m_Err.str();
    EXPECT_TRUE(Contains(m_Err.str(), "Common/Lock.h:3: a marker in a documentation comment")) << m_Err.str();
    EXPECT_FALSE(Contains(m_Err.str(), "Door.h")) << m_Err.str();
}
