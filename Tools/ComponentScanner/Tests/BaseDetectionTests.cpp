// Covers the inheritance-based component detection (--detect-base ComponentBase), used to
// auto-register user components declared as `struct X : ECS::ComponentBase { ... }` with no
// macro. Detection = the struct's base-clause has a base whose simple name matches.
#include "StructParser.h"
#include "TypeHierarchy.h"

#include <gtest/gtest.h>

using namespace GameEngine::ComponentScanner;

TEST(BaseDetection, InheritsBaseMatchesSimpleName)
{
    struct Case
    {
        const char* Bases;
        bool Expected;
    };
    const Case cases[] = {
        {"public ECS::ComponentBase", true},
        {"ECS::ComponentBase", true},
        {"GameEngine::ECS::ComponentBase", true},
        {"ComponentBase", true},
        {"public virtual ECS::ComponentBase", true},
        {"public A, public ECS::ComponentBase", true}, // second of two bases
        {"", false},
        {"public SomethingElse", false},
        {"public ECS::Component", false}, // the concept name must NOT match the tag
        {"public std::enable_shared_from_this<Foo>", false},
    };
    for (const Case& c : cases)
        EXPECT_EQ(c.Expected, InheritsBase(c.Bases, "ComponentBase")) << c.Bases;
}

TEST(BaseDetection, StructParserCapturesBaseClause)
{
    std::vector<SourceWarning> warnings;
    const std::vector<ParsedStruct> structs =
        StructParser::Parse("struct Health : public ECS::ComponentBase { float Current; int Lives; };", warnings);
    ASSERT_EQ(1u, structs.size());
    EXPECT_EQ("Health", structs[0].Name);
    EXPECT_NE(std::string::npos, structs[0].Bases.find("ComponentBase"));
    EXPECT_EQ(2u, structs[0].Fields.size()); // Current, Lives
}

TEST(BaseDetection, PlainStructHasNoBases)
{
    std::vector<SourceWarning> warnings;
    const std::vector<ParsedStruct> structs = StructParser::Parse("struct Plain { float X; };", warnings);
    ASSERT_EQ(1u, structs.size());
    EXPECT_EQ("", structs[0].Bases);
}
