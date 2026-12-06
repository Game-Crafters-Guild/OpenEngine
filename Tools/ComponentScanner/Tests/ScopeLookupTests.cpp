// The lookup of written C++ names against qualified ones, and the parameter default that names a constant: the
// segments of a scoped name for an empty text, a leading "::", a trailing "::", an empty segment ("a::::b") and a
// name with no "::".
#include "ApiKindResolver.h"
#include "ComponentScanner.h"
#include "ScopeLookup.h"

#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace GameEngine::ComponentScanner;

namespace
{

struct DefaultScan
{
    int ExitCode = 0;
    std::string Description;
    std::string Errors;
};

// The script API scan of one marked function whose parameter default is `text`, beside the constant kGain.
DefaultScan ScanParameterDefault(const std::string& text)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ComponentScannerScopedDefault"));
    const std::filesystem::path include = scratch.Path() / "Modules" / "Probe" / "Include" / "Probe";
    std::filesystem::create_directories(include);
    std::ofstream(include / "ProbeScriptApi.h", std::ios::binary) << "#pragma once\n"
                                                                     "namespace GameEngine::Probe::Script\n"
                                                                     "{\n"
                                                                     "constexpr float kGain = 2.5f;\n"
                                                                     "/// Sets the gain.\n"
                                                                     "// @ge-script\n"
                                                                     "void SetGain(float gain = "
                                                                  << text
                                                                  << ");\n"
                                                                     "} // namespace GameEngine::Probe::Script\n";
    const std::filesystem::path apiDir = scratch.Path() / "engine-api";
    std::ostringstream out;
    std::ostringstream err;
    DefaultScan scan;
    scan.ExitCode = Run({"--api-modules", GameEngine::PathToUtf8(scratch.Path() / "Modules"), "--emit-api",
                         GameEngine::PathToUtf8(apiDir)},
                        out, err);
    std::ifstream description(apiDir / "Probe.json", std::ios::binary);
    std::ostringstream buffer;
    buffer << description.rdbuf();
    scan.Description = buffer.str();
    scan.Errors = err.str();
    return scan;
}

} // namespace

TEST(ScopeLookup, AWrittenNameIsTheTailOfTheSegmentsOfTheQualifiedName)
{
    EXPECT_TRUE(ApiKindResolver::NamesQualified("", ""));
    EXPECT_TRUE(ApiKindResolver::NamesQualified("", "A::"));
    EXPECT_FALSE(ApiKindResolver::NamesQualified("", "A"));
    EXPECT_TRUE(ApiKindResolver::NamesQualified("::A::B", "A::B"));
    EXPECT_FALSE(ApiKindResolver::NamesQualified("::A::B", "B"));
    EXPECT_TRUE(ApiKindResolver::NamesQualified("B::", "A::B::"));
    EXPECT_FALSE(ApiKindResolver::NamesQualified("A::B::", "A::B"));
    EXPECT_TRUE(ApiKindResolver::NamesQualified("a::::b", "x::a::::b"));
    EXPECT_FALSE(ApiKindResolver::NamesQualified("a::::b", "x::a::b"));
    EXPECT_TRUE(ApiKindResolver::NamesQualified("Vector2", "GameEngine::Mathematics::Vector2"));
    EXPECT_FALSE(ApiKindResolver::NamesQualified("Vector2", "Vector3"));
}

TEST(ScopeLookup, TheNamespacesAWrittenNameLeavesOutEncloseTheScope)
{
    EXPECT_TRUE(ScopeLookup::NamesFromScope("", "A::", "A"));
    EXPECT_TRUE(ScopeLookup::NamesFromScope("::A::B", "A::B", "X"));
    EXPECT_FALSE(ScopeLookup::NamesFromScope("::B", "A::B", "A"));
    EXPECT_TRUE(ScopeLookup::NamesFromScope("C", "A::::C", "A::"));
    EXPECT_FALSE(ScopeLookup::NamesFromScope("b", "a::::b", "a::c"));
    EXPECT_TRUE(ScopeLookup::NamesFromScope("B", "B", ""));
    EXPECT_FALSE(ScopeLookup::NamesFromScope("B", "A::B", ""));

    const std::vector<std::string> names{"A::Script::Hit", "B::Script::Hit"};
    EXPECT_EQ(0u, ScopeLookup::LookUp("Hit", "A::Script", names));
    EXPECT_EQ(1u, ScopeLookup::LookUp("Hit", "B::Script::Inner", names));
    EXPECT_EQ(ScopeLookup::kAmbiguous, ScopeLookup::LookUp("Hit", "", names));
    EXPECT_EQ(1u, ScopeLookup::LookUp("::B::Script::Hit", "A::Script", names));
    EXPECT_EQ(ScopeLookup::kNotFound, ScopeLookup::LookUp("Script::Hit::", "A::Script", names));
}

// A bare type keeps its other words with one space between each pair; const, volatile and mutable go.
TEST(ScopeLookup, ABareTypeDropsTheCvWordsAndKeepsOneSpaceBetweenTheOthers)
{
    EXPECT_EQ("unsigned int", ScopeLookup::BareType(" const\tunsigned  volatile int mutable "));
    EXPECT_EQ("Mathematics::Vector3", ScopeLookup::BareType("const Mathematics::Vector3"));
    EXPECT_EQ("", ScopeLookup::BareType("const volatile"));
    EXPECT_EQ("", ScopeLookup::BareType(""));
}

// A parameter default that names a constant is a qualified identifier: a name from the root or a scoped name
// resolves; an empty text, "::", a trailing "::" and an empty segment are refused.
TEST(ScopeLookup, AParameterDefaultNamesAConstantOnlyWithAQualifiedIdentifier)
{
    for (const std::string text : {"::GameEngine::Probe::Script::kGain", "Script::kGain"})
    {
        const DefaultScan scan = ScanParameterDefault(text);
        EXPECT_EQ(0, scan.ExitCode) << text << ": " << scan.Errors;
        EXPECT_NE(std::string::npos, scan.Description.find("\"defaultConstant\": \"Probe.kGain\"")) << text;
    }
    for (const std::string text : {"", "::", "kGain::", "Script::::kGain"})
    {
        const DefaultScan scan = ScanParameterDefault(text);
        EXPECT_EQ(1, scan.ExitCode) << text;
        EXPECT_NE(std::string::npos, scan.Errors.find("the default `" + text + "` is not a literal of the parameter's kind"))
            << text << ": " << scan.Errors;
    }
}
