// StructParser operates on comment-stripped source; these fixtures are already comment-free,
// so the parser's line numbers line up with the fixture's own lines.
#include "Lexical.h"
#include "StructParser.h"

#include <gtest/gtest.h>

using namespace GameEngine::ComponentScanner;

namespace
{

ParsedStruct ParseOne(const char* clean, const std::string& name)
{
    std::vector<SourceWarning> warnings;
    for (ParsedStruct& s : StructParser::Parse(clean, warnings))
        if (s.Name == name)
            return s;
    ADD_FAILURE() << "no struct named " << name;
    return {};
}

std::vector<std::string> Names(const ParsedStruct& s)
{
    std::vector<std::string> names;
    for (const FieldDecl& f : s.Fields)
        names.push_back(f.Name);
    return names;
}

const FieldDecl& Field(const ParsedStruct& s, const std::string& name)
{
    for (const FieldDecl& f : s.Fields)
        if (f.Name == name)
            return f;
    static const FieldDecl kMissing;
    ADD_FAILURE() << "no field named " << name;
    return kMissing;
}

} // namespace

TEST(StructParser, ExtractsScalarAndArrayFieldsInDeclarationOrder)
{
    const char* src = "namespace GameEngine::Components {\n"
                      "struct Probe {\n"
                      "    float X;\n"
                      "    int32 Count;\n"
                      "    char Label[16];\n"
                      "};\n"
                      "}";
    const ParsedStruct s = ParseOne(src, "Probe");
    EXPECT_EQ("GameEngine::Components", s.Namespace);
    EXPECT_EQ((std::vector<std::string>{"X", "Count", "Label"}), Names(s));
    EXPECT_EQ("16", Field(s, "Label").ArrayExtent.value_or(""));
}

TEST(StructParser, RecoversFieldsWithFunctionStyleCastOrCallInitializer)
{
    // Regression guard for the '(' -after- top-level '=' handling (HasTopLevelAssign): a '('
    // inside an initializer is NOT a function parameter list, so the field survives.
    const char* src = "namespace GameEngine::Components {\n"
                      "struct E {\n"
                      "    uint32 Mode = static_cast<uint32>(SomeEnum::Value);\n"
                      "    uint32 Plain = 3u;\n"
                      "    float Made = MakeThing(1, 2);\n"
                      "};\n"
                      "}";
    EXPECT_EQ((std::vector<std::string>{"Mode", "Plain", "Made"}), Names(ParseOne(src, "E")));
}

TEST(StructParser, DoesNotMisparseAssignmentOperatorAsField)
{
    // operator= ends in '=' before '(' but is a function, not an initializer.
    const char* src = "namespace GameEngine::Components {\n"
                      "struct WithOp {\n"
                      "    float X;\n"
                      "    WithOp& operator=(const WithOp& other);\n"
                      "    bool operator==(const WithOp& other) const;\n"
                      "};\n"
                      "}";
    const ParsedStruct s = ParseOne(src, "WithOp");
    EXPECT_EQ((std::vector<std::string>{"X"}), Names(s));
    EXPECT_FALSE(s.HasVirtual);
    EXPECT_FALSE(s.UnexpandedMacro.has_value());
}

TEST(StructParser, ExtractsCommaSeparatedDeclarators)
{
    const char* src = "namespace GameEngine::Components {\n"
                      "struct C {\n"
                      "    int32 A, B, Cc;\n"
                      "};\n"
                      "}";
    EXPECT_EQ((std::vector<std::string>{"A", "B", "Cc"}), Names(ParseOne(src, "C")));
}

TEST(StructParser, SkipsADeclaratorWhoseNameIsQualified)
{
    // `Outer::Count` names a member of another class, so it is no field of this struct.
    const char* src = "namespace GameEngine::Components {\n"
                      "struct Q {\n"
                      "    float X;\n"
                      "    int32 Outer::Count;\n"
                      "};\n"
                      "}";
    EXPECT_EQ((std::vector<std::string>{"X"}), Names(ParseOne(src, "Q")));
}

// A vertical tab and a form feed are C++ white space: around a type, a name, an extent or an initializer they go.
TEST(StructParser, ReadsAFieldBetweenVerticalTabsAndFormFeeds)
{
    const char* src = "namespace GameEngine::Components {\n"
                      "struct W {\n"
                      "    \vfloat\fGain\v=\f1.5f\v;\n"
                      "    \fint32\vSlots[\f4\v];\n"
                      "};\n"
                      "}";
    const ParsedStruct s = ParseOne(src, "W");
    EXPECT_EQ((std::vector<std::string>{"Gain", "Slots"}), Names(s));
    EXPECT_EQ("float", Field(s, "Gain").Type);
    EXPECT_EQ("1.5f", Field(s, "Gain").Initializer.value_or(""));
    EXPECT_EQ("int32", Field(s, "Slots").Type);
    EXPECT_EQ("4", Field(s, "Slots").ArrayExtent.value_or(""));
}

TEST(StructParser, FlagsUnexpandedFieldInjectionMacro)
{
    // A bare ALL-CAPS macro token injects fields the scanner can't see -> recorded so the
    // caller skips the struct (mirrors the terrain modifiers' GE_TERRAIN_EFFECT_COMMON_FIELDS).
    const char* src = "namespace GameEngine::Components {\n"
                      "struct M {\n"
                      "    GE_SOME_COMMON_FIELDS\n"
                      "    float Extra;\n"
                      "};\n"
                      "}";
    EXPECT_EQ("GE_SOME_COMMON_FIELDS", ParseOne(src, "M").UnexpandedMacro.value_or(""));
}

TEST(StructParser, DetectsVirtualMember)
{
    const char* src = "namespace GameEngine::Components {\n"
                      "struct V {\n"
                      "    float X;\n"
                      "    virtual void Tick();\n"
                      "};\n"
                      "}";
    EXPECT_TRUE(ParseOne(src, "V").HasVirtual);
}

TEST(StructParser, SkipsMethodsAndStaticsButKeepsDataMembers)
{
    const char* src = "namespace GameEngine::Components {\n"
                      "struct Mixed {\n"
                      "    static constexpr int Cap = 8;\n"
                      "    int32 Count;\n"
                      "    void Reset() { Count = 0; }\n"
                      "    float Values[4];\n"
                      "};\n"
                      "}";
    EXPECT_EQ((std::vector<std::string>{"Count", "Values"}), Names(ParseOne(src, "Mixed")));
}

TEST(StructParser, RecordsFieldDeclarationLineNumbers)
{
    // Lines: 1 namespace, 2 struct, 3 First, 4 Second, 5 '}'.
    const char* src = "namespace GameEngine::Components {\nstruct L {\n    float First;\n    int32 Second;\n};\n}";
    const ParsedStruct s = ParseOne(src, "L");
    EXPECT_EQ(2, s.DeclLine);
    EXPECT_EQ(3, Field(s, "First").DeclLine);
    EXPECT_EQ(4, Field(s, "Second").DeclLine);
}

TEST(StructParser, CountsTheLineOfAPositionInAnyOrder)
{
    Lexical::LineCounter lines("a\nb\n\nc");
    EXPECT_EQ(4, lines.LineAt(5));
    EXPECT_EQ(2, lines.LineAt(2));
    EXPECT_EQ(2, lines.LineAt(3));
    EXPECT_EQ(4, lines.LineAt(100));
    EXPECT_EQ(1, lines.LineAt(0));
}

TEST(StructParser, SkipsTemplateStructDefinitions)
{
    // A `template<...> struct` is a template, not a component — registering it would emit
    // GE_REGISTER_COMPONENT on an unspecialized template (won't compile). A concrete sibling
    // declared right after it must still parse.
    const char* src = "namespace GameEngine::Components {\n"
                      "template<AssetType kType = AssetType::Unknown>\n"
                      "struct AssetRef {\n"
                      "    uint8 Bytes[16];\n"
                      "};\n"
                      "struct Concrete {\n"
                      "    float X;\n"
                      "};\n"
                      "}";
    std::vector<SourceWarning> warnings;
    const std::vector<ParsedStruct> all = StructParser::Parse(src, warnings);
    bool sawAssetRef = false;
    bool sawConcrete = false;
    for (const ParsedStruct& s : all)
    {
        sawAssetRef = sawAssetRef || s.Name == "AssetRef";
        sawConcrete = sawConcrete || s.Name == "Concrete";
    }
    EXPECT_FALSE(sawAssetRef);
    EXPECT_TRUE(sawConcrete);
}

TEST(StructParser, RecordsMultiLineInitializerEndLine)
{
    // A brace initializer spanning lines: DeclLine at the head, EndLine at the ';'.
    const char* src = "namespace GameEngine::Components {\nstruct A {\n    float Axis[3] = {0.0f,\n                    1.0f,\n                    0.0f};\n};\n}";
    const ParsedStruct s = ParseOne(src, "A");
    const FieldDecl& axis = Field(s, "Axis");
    EXPECT_EQ(3, axis.DeclLine);
    EXPECT_EQ(5, axis.EndLine);
}

TEST(StructParser, ReadsTheBasesOfAFinalStruct)
{
    const char* src = "struct Sealed final : ECS::ComponentBase { float X; };\nstruct Alone final { int Y; };";
    EXPECT_EQ("ECS::ComponentBase", ParseOne(src, "Sealed").Bases);
    EXPECT_EQ(std::vector<std::string>{"X"}, Names(ParseOne(src, "Sealed")));
    EXPECT_EQ(std::vector<std::string>{"Y"}, Names(ParseOne(src, "Alone")));
}

// What C++ allows between `struct` and the name: an alignment, an attribute, and the macros that stand for them.
TEST(StructParser, ReadsTheNameAfterAnAlignmentAnAttributeOrAMacro)
{
    for (const char* head : {"alignas(16)", "alignas(alignof(Vector4))", "[[maybe_unused]]", "[[deprecated]] alignas(16)", "GAME_API",
                             "GAME_ALIGN(16)", "GAME_API GAME_ALIGN(16) [[nodiscard]]", "__declspec(dllexport)"})
    {
        const std::string source = "namespace Game { struct " + std::string(head) + " Door final : ECS::ComponentBase { float Angle; }; }";
        const ParsedStruct door = ParseOne(source.c_str(), "Door");
        EXPECT_EQ("ECS::ComponentBase", door.Bases) << head;
        EXPECT_EQ("Game", door.Namespace) << head;
        EXPECT_EQ((std::vector<std::string>{"Angle"}), Names(door)) << head;
    }
    EXPECT_EQ("ECS::ComponentBase", ParseOne("struct[[nodiscard]] Door : ECS::ComponentBase { float Angle; };", "Door").Bases);
}

// A `struct` before the type of a variable or of a function defines no type.
TEST(StructParser, AVariableOrAFunctionOfAStructTypeIsNoStruct)
{
    std::vector<SourceWarning> warnings;
    const std::vector<ParsedStruct> structs = StructParser::Parse("struct Door front { 1.0f };\n"
                                                                  "struct Door MakeDoor() { return {}; }\n"
                                                                  "struct Door Castle::MakeGate() { return {}; }\n"
                                                                  "struct Door* FindDoor(int index) { return nullptr; }\n"
                                                                  "struct Window { float Width; };\n",
                                                                  warnings);
    ASSERT_EQ(1u, structs.size()) << structs.front().Name;
    EXPECT_EQ("Window", structs[0].Name);
}

TEST(StructParser, RecordsTheFunctionsOfAStruct)
{
    const ParsedStruct s = ParseOne("struct Doors : Base {\n"
                                    "    Doors() = default;\n"
                                    "    void OnStart(World& world) { Open(world); }\n"
                                    "    auto Area(int a,\n"
                                    "              int b) const -> float;\n"
                                    "    void Close() override;\n"
                                    "    void Stop() const final {}\n"
                                    "    ~Doors();\n"
                                    "    friend void Swap(Doors&, Doors&);\n"
                                    "    void (*Callback)(int) = nullptr;\n"
                                    "    int Count = Measure(3);\n"
                                    "    struct Inner { void Hidden(); };\n"
                                    "};",
                                    "Doors");
    std::vector<std::string> methods;
    for (const MethodDecl& m : s.Methods)
        methods.push_back(m.Name + "(" + m.Params + ")/" + std::to_string(m.Line) + (m.IsOverride ? " override" : ""));
    EXPECT_EQ((std::vector<std::string>{"Doors()/2", "OnStart(World& world)/3", "Area(int a,\n              int b)/4",
                                        "Close()/6 override", "Stop()/7 override", "~Doors()/8"}),
              methods);
}

// A macro call without a ';' ends at its ')': the member after it is read. The words that can stand after a parameter list
// belong to a function whose name is in capitals.
TEST(StructParser, ReadsTheMemberAfterAMacroCallWithoutASemicolon)
{
    const ParsedStruct s = ParseOne("struct Doors : Base {\n"
                                    "    GAME_BODY(Doors)\n"
                                    "    void OnUpdate(float dt) {}\n"
                                    "    GAME_PROPERTY(Range, 0, 90)\n"
                                    "    float Angle = 0.0f;\n"
                                    "    Doors() GAME_NOEXCEPT {}\n"
                                    "    GAME_METHOD(Open) const {}\n"
                                    "    void Close() {}\n"
                                    "};",
                                    "Doors");
    std::vector<std::string> methods;
    for (const MethodDecl& m : s.Methods)
        methods.push_back(m.Name + "/" + std::to_string(m.Line));
    EXPECT_EQ((std::vector<std::string>{"OnUpdate/3", "Doors/6", "GAME_METHOD/7", "Close/8"}), methods);
    ASSERT_EQ(1u, s.Fields.size());
    EXPECT_EQ("Angle", s.Fields[0].Name);
}

TEST(StructParser, ReadsATypeWithACommaInItsTemplateArguments)
{
    const ParsedStruct s = ParseOne("struct Probe { std::map<int, Pair<int, float>> Table, Other; float X = 1 < 2, Y; };", "Probe");
    EXPECT_EQ((std::vector<std::string>{"Table", "Other", "X", "Y"}), Names(s));
    EXPECT_EQ("std::map<int, Pair<int, float>>", Field(s, "Table").Type);
}

TEST(StructParser, ReadsAnInitializerWithACommaInItsTemplateArguments)
{
    const ParsedStruct s =
        ParseOne("struct Probe { int A = Sum<1, 2>, B = Sum<One, Two, Three>; bool C = 1 < 2, D, E = 3 > 2; };", "Probe");
    EXPECT_EQ((std::vector<std::string>{"A", "B", "C", "D", "E"}), Names(s));
    EXPECT_EQ("Sum<One, Two, Three>", Field(s, "B").Initializer);
    EXPECT_EQ(std::vector<int>{}, s.UnreadMembers);
    for (const char* members : {"unsigned A = 1 << 3, B, C[sizeof(Pair<int, int>)];", "int A = kA < 2, B[Sum<1, 2>], C;",
                                "bool A = 1 < 2, B[3 > 2 ? 4 : 5], C;"})
        EXPECT_EQ((std::vector<std::string>{"A", "B", "C"}), Names(ParseOne((std::string("struct Probe { ") + members + " };").c_str(), "Probe")))
            << members;
}

// The count of the fields stands for the members of the struct, so a field that is read twice would hide one that is lost.
TEST(StructParser, ReadsAFieldOfTwoBranchesOnce)
{
    const ParsedStruct s = ParseOne("struct Probe\n{\n    int64 Count, Most = 1;\n    int32 Count, Most = 2;\n"
                                    "    struct { int A; } Place;\n    float Last;\n};",
                                    "Probe");
    EXPECT_EQ((std::vector<std::string>{"Count", "Most", "Last"}), Names(s));
    EXPECT_EQ("int64", Field(s, "Count").Type);
    EXPECT_EQ(std::vector<int>{5}, s.UnreadMembers);
}

TEST(StructParser, ReadsTheFieldAfterATemplateWithADefaultArgument)
{
    for (const char* function :
         {"template <typename T, typename U = float> void Set(T v) { First = U(v); }",
          "template <typename T, typename U = decltype(T(1))> void Set(T v) { First = U(v); }",
          "template <typename T, typename = std::enable_if_t<(sizeof(T) > 2)>> void Set(T v) { Reset(); }",
          "template <template <typename> typename T = Vector> void Set(const T<int>& v) { Reset(); }",
          "template <int N = int{3}> void Set() { First = N; }", "public: template <typename T = int> explicit Probe(T v) : First{v} {}",
          "template <typename T = int> Probe& operator=(T v) { First = v; return *this; }",
          "template <typename T = int> requires (sizeof(T) > 2) void Set(T v) { First = v; }",
          "template <typename T = int> void Set(T v);", "template <typename T = int> static constexpr T kMost = T(3);"})
    {
        const ParsedStruct s = ParseOne((std::string("struct Probe\n{\n    float First;\n    ") + function + "\n    float Last;\n};").c_str(),
                                        "Probe");
        EXPECT_EQ((std::vector<std::string>{"First", "Last"}), Names(s)) << function;
        EXPECT_EQ(std::vector<int>{}, s.UnreadMembers) << function;
    }
}

// The braces of a member's initializer and of a trailing return type are not the body, so the field after the function is read.
TEST(StructParser, ReadsTheFieldAfterAFunctionWithBracesBeforeItsBody)
{
    for (const char* function :
         {"explicit Probe(float a) : First{a} {}", "explicit Probe(float a) : First{a} { Reset(); }",
          "constexpr explicit Probe(float a) noexcept : First{a} {}", "Probe(float a, float b) : First{a}, Last{b} {}",
          "Probe(float a, float b) : First(a), Last{b} {}", "Probe(float a, float b) : First{a}, Last(b) {}",
          "explicit Probe(float a)\n        : First{a}\n    {\n    }", "explicit Probe(float a) : First({a}) {}",
          "Probe(int a) noexcept(true) : Base<int>{} { if (a) { Reset(); } }", "auto Size() const -> decltype(int{}) { return 1; }"})
    {
        const ParsedStruct s =
            ParseOne((std::string("struct Probe : Base<int>\n{\n    float First;\n    ") + function + "\n    float Last;\n};").c_str(), "Probe");
        EXPECT_EQ((std::vector<std::string>{"First", "Last"}), Names(s)) << function;
        EXPECT_EQ(std::vector<int>{}, s.UnreadMembers) << function;
    }
}

TEST(StructParser, ReadsAMemberWithAnAttributeOrAnAlignment)
{
    for (const char* member : {"alignas(16) float Mass;", "alignas(16)\n    float Mass;", "float Mass alignas(16);",
                               "[[deprecated(\"text\")]] float Mass;", "[[maybe_unused]] alignas(sizeof(int)) float Mass = 1.0f;",
                               "float Mass [[maybe_unused]] {1.0f};", "float Mass __attribute__((aligned(16)));",
                               "__declspec(align(16)) float Mass;", "public: alignas(16) float Mass;",
                               "GAME_BODY() [[maybe_unused]] float Mass;", "public: GAME_BODY() float Mass;"})
    {
        const ParsedStruct s = ParseOne((std::string("struct Probe\n{\n    float First;\n    ") + member + "\n    float Last;\n};").c_str(),
                                        "Probe");
        ASSERT_EQ((std::vector<std::string>{"First", "Mass", "Last"}), Names(s)) << member;
        EXPECT_EQ("float", s.Fields[1].Type) << member;
        EXPECT_EQ(4, s.Fields[1].DeclLine) << member;
        EXPECT_FALSE(s.Fields[1].ArrayExtent) << member;
    }
}

// A field that a component has and its table does not is lost at the next save, so a data member that the parser does not read
// must be known.
TEST(StructParser, RecordsTheLineOfEachDataMemberThatItCannotRead)
{
    for (const char* member : {"union { int A; float B; };", "struct { int A; } Place;", "enum class Mode { A } Current;",
                               "struct Door Front;", "unsigned Kind : 3;", "void (*Callback)(int);", "GAME_FIELD(float, Mass);",
                               "GAME_BODY()", "FIELD(float, Mass);", "FIELD(float, Mass)", "float (Mass);", "decltype(1) Mass;",
                               "alignas(16) union { int A; float B; };", "std::array<uint8, sizeof(int)> Mass;", "std::conditional_t<(1 > 0), int, float> Mass;",
                               "std::function<void(int)> Callback;", "public: union { int A; float B; };",
                               "public: struct { int A; } Place;"})
    {
        const ParsedStruct s = ParseOne((std::string("struct Probe\n{\n    float First;\n    ") + member + "\n    float Last;\n};").c_str(),
                                        "Probe");
        EXPECT_EQ(std::vector<int>{4}, s.UnreadMembers) << member;
    }
}

TEST(StructParser, RecordsTheLineOfAMacroAtTheEndOfTheStruct)
{
    for (const char* member : {"FIELD(int, Door)", "GAME_FIELDS", "public: DOOR", "int Door GAME_END"})
    {
        const ParsedStruct s = ParseOne((std::string("struct Probe\n{\n    float First;\n    ") + member + "\n};").c_str(), "Probe");
        EXPECT_EQ(std::vector<int>{4}, s.UnreadMembers) << member;
    }
}

TEST(StructParser, ReadsAnArraySizeWithParentheses)
{
    const ParsedStruct s = ParseOne("struct Probe {\n"
                                    "    int A[static_cast<int>(Slot::Count)];\n"
                                    "    int B[sizeof(int[3])] = {}, C[Max(1, 2)];\n"
                                    "    char D[(2 + 1) * GAME_MOST * kMore] {};\n"
                                    "    int E[2][CountOf(3)];\n"
                                    "    int F = [x = CountOf(3)] { return x; }();\n"
                                    "    int Of(int count) const;\n"
                                    "};",
                                    "Probe");
    EXPECT_EQ((std::vector<std::string>{"A", "B", "C", "D", "E", "F"}), Names(s));
    EXPECT_EQ("static_cast<int>(Slot::Count)", Field(s, "A").ArrayExtent);
    EXPECT_EQ("sizeof(int[3])", Field(s, "B").ArrayExtent);
    EXPECT_EQ("Max(1, 2)", Field(s, "C").ArrayExtent);
    EXPECT_EQ("(2 + 1) * GAME_MOST * kMore", Field(s, "D").ArrayExtent);
    EXPECT_EQ("int", Field(s, "E").Type);
    EXPECT_FALSE(s.UnexpandedMacro) << *s.UnexpandedMacro;
    EXPECT_EQ(std::vector<int>{}, s.UnreadMembers);
    ASSERT_EQ(1u, s.Methods.size());
    EXPECT_EQ("Of", s.Methods[0].Name);
}

TEST(StructParser, NoOtherMemberIsADataMemberThatItCannotRead)
{
    for (const char* member : {"Probe() = default;", "Probe(int a) : First(a) {}", "~Probe();", "struct alignas(16) Inner { int A; };",
                               "auto Length() const -> float { return First; }", "auto Twice() -> float { return First; }",
                               "float Get() const noexcept;", "int F() & { return 1; }", "bool operator==(const Probe&) const = default;",
                               "[[nodiscard]] bool IsOpen() const { return true; }", "template <class T> T As() const;",
                               "public: Probe(int a);", "std::conditional_t<(1 > 0), int, float> Get() const;",
                               "static constexpr int kMost = 4;", "inline static int s_Count = 0;", "thread_local static int s_Depth;",
                               "const static int kLeast = 1;", "enum class Mode : uint8 { A };",
                               "struct Inner { int A; };", "struct Later;", "using Text = int;", "friend struct Door;",
                               "friend bool operator<(const Probe&, const Probe&);", "static_assert(sizeof(int) == 4);", "private:",
                               "static inline int (*s_Callback)(int) = nullptr;", "typedef int (*Function)(int);",
                               "explicit(false) Probe(int a) {}", "Probe() try : First(1) {} catch (...) {}"})
    {
        const ParsedStruct s = ParseOne((std::string("struct Probe\n{\n    float First;\n    ") + member + "\n    float Last;\n};").c_str(),
                                        "Probe");
        EXPECT_EQ(std::vector<int>{}, s.UnreadMembers) << member;
        EXPECT_EQ((std::vector<std::string>{"First", "Last"}), Names(s)) << member;
    }
}
