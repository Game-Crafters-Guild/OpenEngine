#include "SystemChecks.h"

#include "ApiDraft.h"
#include "FunctionParser.h"
#include "Lexical.h"
#include "ReflectedModel.h"
#include "UnregisteredType.h"

#include "Types/FlatSet.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <span>
#include <utility>

namespace GameEngine::ComponentScanner::SystemChecks
{
namespace
{

using namespace Lexical;

// Mirrors the hooks that UserSystemAdapter forwards (GameSDK/System.h), in the order they run.
constexpr SystemHook kHooks[] = {
    {"OnStart", "void OnStart(ECS::World& world)"},
    {"OnUpdate", "void OnUpdate(ECS::World& world, float dt)"},
    {"OnFixedUpdate", "void OnFixedUpdate(ECS::World& world, float dt)"},
    {"OnPostSimulation", "void OnPostSimulation(ECS::World& world, float dt)"},
    {"OnDestroy", "void OnDestroy(ECS::World& world)"},
};

constexpr std::string_view kCadenceMistake =
    "has a Cadence that is no public constant, so the engine cannot read it. Fix: declare it public as `static constexpr "
    "ECS::SystemCadence Cadence = ...;`.";

// Mirrors the constants that DescribeUserSystem reads (GameSDK/System.h), and those of an engine system and of a C#
// system that it does not read. Each row is one mistake.
constexpr SystemConstantCheck kConstantChecks[] = {
    // DescribeUserSystem asserts this one too, but in the body of a template, which MSVC does not compile after another error.
    {"Order", "OrderFits",
     "has an Order that is no public int constant, so the engine cannot read it. Fix: declare it public as `static constexpr int "
     "Order = N;`."},
    {"FixedUpdateRate", "FixedUpdateRateFits",
     "has a FixedUpdateRate that is no public SystemRate constant. Fix: declare it public as `static constexpr ECS::SystemRate "
     "FixedUpdateRate = ...;`."},
    {"FixedUpdateRate", "FixedUpdateRateHasItsHook",
     "has a FixedUpdateRate and no OnFixedUpdate, so nothing uses the rate. Fix: write `void OnFixedUpdate(ECS::World& world, "
     "float dt)`, or, in an ECS::EntitySystem, `static constexpr ECS::SystemCadence Cadence = ECS::SystemCadence::Simulation;`.",
     {},
     "FixedUpdateRateHasItsHookOrAWrongOne",
     true},
    {"FixedUpdateRate", "FixedUpdateRateUsesTheStep",
     "has a FixedUpdateRate on real time, and OnFixedUpdate always uses the fixed step. Fix: remove SystemTime::Real from the "
     "rate."},
    {"UpdateRate", "UpdateRateFits",
     "has an UpdateRate, and the OnUpdate of a C++ system has no rate. Fix: remove it, or write OnFixedUpdate and `static "
     "constexpr ECS::SystemRate FixedUpdateRate = ...;`."},
    {"Rate", "RateFits",
     "has a Rate, which only an engine system uses. Fix: declare the rate of OnFixedUpdate as `static constexpr ECS::SystemRate "
     "FixedUpdateRate = ...;`."},
    {"Cadence", "CadenceFits",
     "has a Cadence, which only an ECS::EntitySystem uses. Fix: remove it, and write OnFixedUpdate for the code that runs in each "
     "fixed step."},
    {"Cadence", "CadenceIsPublic", kCadenceMistake, "SystemCadence"},
    // EntitySystem asserts this one too, in the same way.
    {"Cadence", "CadenceIsReadable", kCadenceMistake},
    {"Time", "TimeFits",
     "has a Time, and a user system always gets gameplay time. Fix: remove it, and read Time::GetDeltaTime() of Core/Time.h for "
     "the real time of the frame."},
};

// The constants whose name the scanner compares with a near one, each with its type.
struct SystemConstant
{
    std::string_view Type;
    std::string_view Name;
    bool IsForEntitySystemsOnly;
};
constexpr SystemConstant kConstants[] = {
    {"SystemRate", "FixedUpdateRate", false},
    {"SystemCadence", "Cadence", true},
};

constexpr std::string_view kForEach = "ForEach";
constexpr std::string_view kCadence = "Cadence";

// True when one letter that is missing, extra or wrong, or two neighbors that are swapped, is all that
// separates the two names.
bool OneSlipApart(std::string_view a, std::string_view b)
{
    while (!a.empty() && !b.empty() && a.front() == b.front())
    {
        a.remove_prefix(1);
        b.remove_prefix(1);
    }
    while (!a.empty() && !b.empty() && a.back() == b.back())
    {
        a.remove_suffix(1);
        b.remove_suffix(1);
    }
    return (a.size() <= 1 && b.size() <= 1) || (a.size() == 2 && b.size() == 2 && a[0] == b[1] && a[1] == b[0]);
}

// The hook that `name` looks like, letter case aside, or null. A hook's own name is no misspelling.
const SystemHook* MisspelledHook(std::string_view name)
{
    if (FindHook(name) != nullptr)
        return nullptr;
    const std::string lower = ToLowerAscii(name);
    const auto hook = std::find_if(std::begin(kHooks), std::end(kHooks), [&lower](const SystemHook& candidate) {
        return OneSlipApart(lower, ToLowerAscii(candidate.Name));
    });
    return hook == std::end(kHooks) ? nullptr : hook;
}

// True when the first parameter is the ECS world by reference, as in every hook.
bool TakesTheWorldFirst(std::string_view params)
{
    const std::string_view first = params.substr(0, params.find(','));
    return ContainsWord(first, "World") && first.find('&') != std::string_view::npos;
}

// The identifier that ends right before `end`, white space aside, or an empty view.
std::string_view WordBefore(std::string_view text, std::size_t end)
{
    while (end > 0 && IsWhiteSpace(text[end - 1]))
        --end;
    std::size_t begin = end;
    while (begin > 0 && IsIdentifierChar(text[begin - 1]))
        --begin;
    return text.substr(begin, end - begin);
}

// True when the name at `begin` is declared or defined there: "SystemRate Fast;", "void OnStat(", "void Doors::OnStat(".
// A word before the name that no expression can hold is its type. A type that ends in '&', '*' or '>' gives false.
bool IsDeclaredName(std::string_view text, std::size_t begin)
{
    constexpr std::string_view kExpressionWords[] = {"return", "co_return", "co_await", "co_yield", "throw", "case",
                                                     "else",   "do",        "and",      "or",       "not"};
    while (begin >= 2 && text.substr(begin - 2, 2) == "::")
        begin -= 2 + WordBefore(text, begin - 2).size();
    const std::string_view word = WordBefore(text, begin);
    return !word.empty() && std::find(std::begin(kExpressionWords), std::end(kExpressionWords), word) == std::end(kExpressionWords);
}

// True when the name in text[begin, end) declares or defines a function.
bool IsFunctionDeclaration(std::string_view text, std::size_t begin, std::size_t end)
{
    const std::size_t next = FunctionParser::SkipSpace(text, end);
    return next < text.size() && text[next] == '(' && IsDeclaredName(text, begin);
}

bool IsTypeKeyword(std::string_view word)
{
    return word == "enum" || word == "union" || word == "struct" || word == "class";
}

// True when the declaration text[declaration, begin) gives the name at `begin` to a type: "using Cadence", "typedef float
// Cadence", "enum class Cadence".
bool IsTypeName(std::string_view text, std::size_t declaration, std::size_t begin)
{
    const std::string_view word = WordBefore(text, begin);
    return word == "using" || IsTypeKeyword(word) || ContainsWord(text.substr(declaration, begin - declaration), "typedef");
}

// True when the member text[begin, end) is declared there, and its type or its value names `type`:
// "static constexpr SystemCadence Cadence", "static constexpr auto Cadence = SystemCadence::Simulation". False for a function
// and for a type.
bool IsMemberOfType(std::string_view text, std::size_t begin, std::size_t end, std::string_view type)
{
    const std::size_t declaration = text.find_last_of(";{}", begin) + 1;
    return IsDeclaredName(text, begin) && !IsFunctionDeclaration(text, begin, end) && !IsTypeName(text, declaration, begin) &&
           ContainsWord(text.substr(declaration, text.find(';', end) - declaration), type);
}

// True when `text` declares a member `name` that is no function. A use of the name is no declaration.
bool DeclaresMember(std::string_view text, std::string_view name)
{
    for (std::size_t at = FindWord(text, name); at != std::string_view::npos; at = FindWord(text, name, at + name.size()))
        if (IsDeclaredName(text, at) && !IsFunctionDeclaration(text, at, at + name.size()))
            return true;
    return false;
}

// True when `text` calls the function `name` or takes its address.
bool UsesFunction(std::string_view text, std::string_view name)
{
    for (std::size_t at = FindWord(text, name); at != std::string_view::npos; at = FindWord(text, name, at + name.size()))
        if (!IsFunctionDeclaration(text, at, at + name.size()))
            return true;
    return false;
}

// True when `text` reads the constant `name`: it holds the name at a place that does not declare it.
bool UsesConstant(std::string_view text, std::string_view name)
{
    for (std::size_t at = FindWord(text, name); at != std::string_view::npos; at = FindWord(text, name, at + name.size()))
        if (!IsDeclaredName(text, at))
            return true;
    return false;
}

// True when `uses` finds a use of `name` in the module's own code, so the name is no slip. The match is by name only.
bool ModuleUses(const std::vector<ModuleFile>& files, std::string_view name, bool (*uses)(std::string_view, std::string_view))
{
    for (const ModuleFile& file : files)
    {
        if (uses(file.Source.Text, name))
            return true;
        for (const MacroDefinition& macro : file.Source.Macros)
            if (uses(macro.Body, name))
                return true;
    }
    return false;
}

// True when the type name at `at` belongs to the type's own declaration or definitions: "struct Doors", "Doors::",
// "Doors::Doors(" and "~Doors".
bool IsOwnDefinition(std::string_view text, std::size_t at, std::string_view name)
{
    const std::string_view before = text.substr(0, at);
    const std::string_view word = WordBefore(text, at);
    return word == "struct" || word == "class" || before.ends_with('~') || before.ends_with(std::string(name) + "::") ||
           text.substr(FunctionParser::SkipSpace(text, at + name.size())).starts_with("::");
}

// True when the module names the type `name` outside [begin, end) of `owner`, where the type is declared. Such a
// module registers the system itself, derives from it or calls it.
bool ModuleUsesType(const std::vector<ModuleFile>& files, const ModuleFile& owner, std::size_t begin, std::size_t end,
                    std::string_view name)
{
    for (const ModuleFile& file : files)
    {
        const std::string_view text = file.Source.Text;
        for (std::size_t at = FindWord(text, name); at != std::string_view::npos; at = FindWord(text, name, at + name.size()))
            if ((&file != &owner || at < begin || at >= end) && !IsOwnDefinition(text, at, name))
                return true;
        for (const MacroDefinition& macro : file.Source.Macros)
            if (ContainsWord(macro.Body, name))
                return true;
    }
    return false;
}

// True when the type name at `at` is the type of a static member of the struct `owner`: no parenthesis opens before it in
// the declaration, so it is no parameter.
bool IsTypeOfAStaticMember(std::string_view text, std::size_t at, std::string_view owner)
{
    const std::size_t begin = text.find_last_of(";{}", at) + 1;
    const std::string_view before = text.substr(begin, at - begin);
    if (!ContainsWord(before, "static") || before.find('(') != std::string_view::npos)
        return false;
    const DeclarationScope scope = FunctionParser::ScopeAt(text, at);
    return !scope.InOtherBlock && LastScopeSegment(scope.Class) == owner;
}

std::string Place(const ModuleFile& file, int line)
{
    return file.Path + ":" + std::to_string(line) + ": ";
}

// True when `system`, or a base of the module's own, has a second base. That base can hold a hook, or call a function of
// the system.
bool HasAnotherBase(const ParsedStruct& system, const Ancestry& ancestry)
{
    return system.Bases.find(',') != std::string::npos ||
           std::any_of(ancestry.OwnTypes.begin(), ancestry.OwnTypes.end(),
                       [](const ModuleType* type) { return type->Bases.find(',') != std::string::npos; });
}

// True for a name in capitals of two letters or more, as macros and some types have.
bool IsInCapitals(std::string_view name)
{
    return name.size() > 1 && name == ToUpperAscii(name);
}

// True when a name goes on with `after` as a scope or as the type of a member: "GUID::Zero", "AABB Bounds;". A second
// name in capitals is another macro, and a type keyword starts an unnamed type: "GAME_UPDATE enum { Open };".
bool IsScopeOrMemberType(std::string_view after)
{
    after.remove_prefix(FunctionParser::SkipSpace(after, 0));
    if (after.starts_with("::"))
        return true;
    std::size_t end = 0;
    while (end < after.size() && IsIdentifierChar(after[end]))
        ++end;
    const std::string_view name = after.substr(0, end);
    if (name.empty() || IsInCapitals(name) || IsTypeKeyword(name))
        return false;
    after.remove_prefix(FunctionParser::SkipSpace(after, end));
    return !after.empty() && std::string_view(";={,[").find(after.front()) != std::string_view::npos;
}

// True when a macro can declare a member in `body`: a name in capitals starts a member, outside the braces in the body.
bool CanDeclareAMemberByMacro(std::string_view body)
{
    int depth = 0;
    bool startsAMember = true;
    for (std::size_t at = 0; at < body.size(); ++at)
    {
        if (IsWhiteSpace(body[at]))
            continue;
        if (IsIdentifierStart(body[at]))
        {
            const std::size_t begin = at;
            while (at + 1 < body.size() && IsIdentifierChar(body[at + 1]))
                ++at;
            const std::string_view word = body.substr(begin, at + 1 - begin);
            if (depth == 0 && startsAMember && IsInCapitals(word) && !IsScopeOrMemberType(body.substr(at + 1)))
                return true;
        }
        if (body[at] == '{')
            ++depth;
        else if (body[at] == '}')
            --depth;
        const bool isAccessColon = body[at] == ':' && !body.substr(0, at).ends_with(':'); // not the last one of "::"
        startsAMember = body[at] == ';' || body[at] == '}' || isAccessColon;
    }
    return false;
}

// The first function `name` that the text of `system` declares, or null.
const MethodDecl* FindMethod(const ParsedStruct& system, std::string_view name)
{
    const auto method =
        std::find_if(system.Methods.begin(), system.Methods.end(), [name](const MethodDecl& m) { return m.Name == name; });
    return method == system.Methods.end() ? nullptr : &*method;
}

// The place in `body` of the first member `name` that is declared with the type `type`, or npos.
std::size_t FindMemberOfType(std::string_view body, std::string_view name, std::string_view type)
{
    std::size_t at = FindWord(body, name);
    while (at != std::string_view::npos && !IsMemberOfType(body, at, at + name.size(), type))
        at = FindWord(body, name, at + name.size());
    return at;
}

// The place in `body` of the constant that `check` is about, or npos: the first one of the name, or, for a check with a
// Type, the first one that declares the name with that type.
std::size_t FindConstant(std::string_view body, const SystemConstantCheck& check)
{
    return check.Type.empty() ? FindWord(body, check.Constant) : FindMemberOfType(body, check.Constant, check.Type);
}

// The text between the braces of `system`, which `source` holds.
std::string_view BodyOf(std::string_view source, const ParsedStruct& system)
{
    return source.substr(system.BodyBegin, system.BodyEnd - system.BodyBegin);
}

// EntitySystem's own hook that runs ForEach: OnFixedUpdate when the system has the simulation cadence. A Cadence in `body`,
// the body of the system, hides the one in a base. A system that declares this hook itself hides it.
std::string_view ForEachHook(std::string_view body, const Ancestry& ancestry, const std::vector<ModuleFile>& files)
{
    std::string_view declaring = body;
    for (std::size_t i = 0; i < ancestry.OwnTypes.size() && !DeclaresMember(declaring, "Cadence"); ++i)
    {
        const ModuleType& type = *ancestry.OwnTypes[i];
        const std::string_view text = files[type.File].Source.Text;
        if (const std::optional<ParsedStruct> base = StructParser::ParseType(text, type.Offset))
            declaring = BodyOf(text, *base);
    }
    return DeclaresMember(declaring, "Cadence") && ContainsWord(declaring, "Simulation") ? "OnFixedUpdate" : "OnUpdate";
}

// A member that a struct declares for ECS::EntitySystem, with its 1-based line.
struct EntityMember
{
    std::string_view Name;
    int Line = -1;
};

// The ForEach that the first of `parts` with one of the two declares, or else its Cadence. An override is a function of a base.
// The first part is the system, and a member of another part has `systemLine`.
std::optional<EntityMember> FindEntityMember(std::span<const SystemPart> parts, const std::vector<ModuleFile>& files,
                                             int systemLine)
{
    for (const SystemPart& part : parts)
    {
        const std::string_view source = files[part.File].Source.Text;
        const auto lineOf = [&part, systemLine](int line) { return part.Base.empty() ? line : systemLine; };
        const MethodDecl* forEach = FindMethod(part.Struct, kForEach);
        if (forEach != nullptr && !forEach->IsOverride)
            return EntityMember{kForEach, lineOf(forEach->Line)};
        const std::size_t cadence = FindMemberOfType(BodyOf(source, part.Struct), kCadence, "SystemCadence");
        if (cadence != std::string_view::npos)
            return EntityMember{kCadence, lineOf(LineNumberAt(source, part.Struct.BodyBegin + cadence))};
    }
    return std::nullopt;
}

bool InheritsEntitySystem(const SystemPart& part)
{
    return part.Inherited.Has(kEntitySystemBase);
}

// True for a base of the module's own that is a per-entity system. ECS::EntitySystem has the type of this base or of one
// further away, and a template passes on the type that the system gives it.
bool IsPerEntityStruct(const SystemPart& part)
{
    return !part.Base.empty() && !part.IsTemplate && InheritsEntitySystem(part);
}

bool Declares(std::span<const SystemPart> parts, std::string_view method)
{
    return std::any_of(parts.begin(), parts.end(),
                       [method](const SystemPart& part) { return FindMethod(part.Struct, method) != nullptr; });
}

bool IsForEachVirtual(std::span<const SystemPart> parts)
{
    return std::any_of(parts.begin(), parts.end(), [](const SystemPart& part) {
        const MethodDecl* forEach = FindMethod(part.Struct, kForEach);
        return forEach != nullptr && (forEach->IsVirtual || forEach->IsOverride);
    });
}

// True for a struct that the scan reads as a system, so the engine runs it when it can create it. A class is not one.
bool IsReadAsASystem(const SystemPart& part, const std::vector<ModuleFile>& files)
{
    const std::vector<ParsedStruct>& structs = files[part.File].Structs;
    return std::any_of(structs.begin(), structs.end(),
                       [&part](const ParsedStruct& s) { return s.HeadBegin == part.Struct.HeadBegin; });
}

// The template arguments after `name` in a base clause, with their brackets: "<Fire, int>" in "Core::Burning<Fire, int>, Logic".
std::string_view TemplateArguments(std::string_view bases, std::string_view name)
{
    const std::size_t at = FindWord(bases, name);
    const std::size_t open = at == std::string_view::npos ? at : bases.find('<', at);
    int depth = 0;
    for (std::size_t i = open; i < bases.size(); ++i)
    {
        depth += bases[i] == '<' ? 1 : (bases[i] == '>' ? -1 : 0);
        if (depth == 0)
            return bases.substr(open, i - open + 1);
    }
    return {};
}

// The part through which the first of `bases` inherits ECS::EntitySystem, or the end when it names it itself.
std::span<const SystemPart>::iterator NextEntityPart(std::span<const SystemPart> bases)
{
    return std::find_if(bases.begin() + 1, bases.end(), InheritsEntitySystem);
}

// What the first of `bases` inherits to be a per-entity system, for the type `self` in place of its own: "Core::Burning<Self>"
// for `struct Fire : Core::Burning<Fire>`. A struct further away becomes a template by its own fix.
std::string EntityBaseFor(std::span<const SystemPart> bases, const std::string& self)
{
    const SystemPart& base = bases.front();
    const auto next = NextEntityPart(bases);
    if (next == bases.end())
        return "ECS::EntitySystem<" + self + ">";
    std::string arguments(TemplateArguments(base.Struct.Bases, LastScopeSegment(next->Base)));
    const std::string& own = base.Struct.Name;
    if (!next->IsTemplate || !ContainsWord(arguments, own))
        return next->Base + "<" + self + ">";
    for (std::size_t at = FindWord(arguments, own); at != std::string::npos; at = FindWord(arguments, own, at + self.size()))
        arguments.replace(at, own.size(), self);
    return next->Base + arguments;
}

// The way to one ForEach for several systems, of which `system` is one: a template takes the place of the first of `bases`. When
// this base has its ForEach from a template, the system can inherit that one itself.
std::string TemplateFix(std::span<const SystemPart> bases, const std::string& system)
{
    const SystemPart& base = bases.front();
    const auto next = NextEntityPart(bases);
    const bool hasForEachOfATemplate =
        FindMethod(base.Struct, kForEach) == nullptr && next != bases.end() && next->IsTemplate;
    return (hasForEachOfATemplate ? "inherit `" + EntityBaseFor(bases, system) + "` as public, or " : std::string()) +
           "make the base a template, `template <class Self> struct " + base.Struct.Name + " : " + EntityBaseFor(bases, "Self") +
           "`, and inherit `" + base.Base + "<" + system + ">` as public";
}

// Why ECS::EntitySystem does not use what the per-entity system `system` declares, with the fix. It inherits ECS::EntitySystem
// through the first of `bases`, which is empty when the system names it itself.
std::string EntityMistake(const std::string& system, std::span<const SystemPart> bases, bool inheritsTwo)
{
    if (inheritsTwo)
        return "it inherits ECS::EntitySystem more than once. Fix: inherit it once, and move the other work to a system of its "
               "own";
    if (bases.empty())
        return "it does not give ECS::EntitySystem its own type. Fix: inherit `ECS::EntitySystem<" + system + ">` as public";
    const std::string& base = bases.front().Base;
    const std::string because = "its base '" + base + "' does not give ECS::EntitySystem the type '" + system + "'";
    if (bases.front().IsTemplate)
        return because + ", or inherits it as private. Fix: inherit `" + base + "<" + system + ">` as public, and in '" + base +
               "' inherit `ECS::EntitySystem<Self>` as public";
    return because + ". Fix: " + TemplateFix(bases, system);
}

// True when `text` can run a ForEach that the engine does not run: it calls ForEach, or it names EntitySystem.
bool CanRunForEach(std::string_view text)
{
    return UsesFunction(text, kForEach) || ContainsWord(text, kEntitySystemBase);
}

// CanRunForEach for the code of `system`: its body, and each file that defines a function of it outside the body.
bool CanRunForEach(const ParsedStruct& system, std::string_view body, const std::vector<ModuleFile>& files)
{
    const std::string definition = system.Name + "::";
    return CanRunForEach(body) || std::any_of(files.begin(), files.end(), [&definition](const ModuleFile& file) {
        return file.Source.Text.find(definition) != std::string::npos && CanRunForEach(file.Source.Text);
    });
}

// The code of `part`: the body of the struct, and the body of each function of it that a file defines outside it.
std::vector<std::string_view> CodeOf(const SystemPart& part, const std::vector<ModuleFile>& files)
{
    std::vector<std::string_view> code{BodyOf(files[part.File].Source.Text, part.Struct)};
    const std::string& name = part.Struct.Name;
    for (const ModuleFile& file : files)
    {
        const std::string_view text = file.Source.Text;
        for (std::size_t at = FindWord(text, name); at != std::string_view::npos; at = FindWord(text, name, at + 1))
        {
            std::size_t scopeEnd = at + name.size();
            // A function of a template has the arguments there: "Burning<Self>::OnUpdate".
            if (text.substr(scopeEnd, 1) == "<")
                scopeEnd += TemplateArguments(text.substr(at), name).size();
            if (text.substr(scopeEnd, 2) != "::")
                continue;
            const std::size_t end = scopeEnd + 2 + FirstToken(text.substr(scopeEnd + 2)).size();
            // "friend void Damp::Reset();" has no body: the next '{' belongs to another function.
            const std::size_t open = text.find_first_of("{;", end);
            if (open != std::string_view::npos && text[open] == '{' && IsFunctionDeclaration(text, at, end))
                code.push_back(text.substr(open, MatchBrace(text, open, text.size()) - open));
        }
    }
    return code;
}

// The name with its scopes and template arguments that ends at the "::" at `end`: "Core::Burning<Self>".
std::string_view QualifierBefore(std::string_view text, std::size_t end)
{
    int depth = 0;
    std::size_t begin = end;
    for (; begin > 0; --begin)
    {
        const char c = text[begin - 1];
        // A '>' that no "::" follows is the end of a "->".
        if (c == '>' && (depth > 0 || text[begin] == ':'))
            ++depth;
        else if (c == '<' && depth > 0)
            --depth;
        else if (depth == 0 && c != ':' && !IsIdentifierChar(c))
            break;
    }
    return text.substr(begin, end - begin);
}

bool HasType(const Ancestry& ancestry, std::string_view cppName)
{
    return std::any_of(ancestry.OwnTypes.begin(), ancestry.OwnTypes.end(),
                       [cppName](const ModuleType* type) { return type->CppName == cppName; });
}

// True when the `hook` that a type with the ancestry `inherited` has runs a ForEach for each entity. The hook of EntitySystem does.
// The own hook of one of `bases`, the nearest first, does when the code of that base calls ForEach, or the hook of a further base
// that does: the hook can call another function of the base.
bool HookRunsForEach(const Ancestry& inherited, std::span<const SystemPart> bases, std::string_view hook,
                     const std::vector<ModuleFile>& files, const TypeHierarchy& types)
{
    const auto declaring = std::find_if(bases.begin(), bases.end(), [&inherited, hook](const SystemPart& part) {
        return FindMethod(part.Struct, hook) != nullptr && HasType(inherited, part.Base);
    });
    if (declaring == bases.end())
        return inherited.Has(kEntitySystemBase);
    const std::span<const SystemPart> further(declaring + 1, bases.end());
    for (const std::string_view code : CodeOf(*declaring, files))
    {
        if (CanRunForEach(code))
            return true;
        for (std::size_t at = FindWord(code, hook); at != std::string_view::npos; at = FindWord(code, hook, at + 1))
        {
            if (at < 2 || code.substr(at - 2, 2) != "::" || IsFunctionDeclaration(code, at, at + hook.size()))
                continue;
            // A call of the hook by the name of its own type says nothing about what it runs.
            const Ancestry named = types.Of(QualifierBefore(code, at - 2), declaring->Base);
            if (!HasType(named, declaring->Base) && HookRunsForEach(named, further, hook, files, types))
                return true;
        }
    }
    return false;
}

// True when the hook of EntitySystem runs the ForEach of the system with the parts `own` and `bases`, and no other code can. A
// base that names `hook` can have one of its own that runs another ForEach.
bool OnlyEntitySystemRunsForEach(std::span<const SystemPart> own, std::span<const SystemPart> bases, std::string_view hook,
                                 const std::vector<ModuleFile>& files)
{
    const auto body = [&files](const SystemPart& part) { return BodyOf(files[part.File].Source.Text, part.Struct); };
    return std::none_of(bases.begin(), bases.end(), [&](const SystemPart& part) { return ContainsWord(body(part), hook); }) &&
           std::none_of(own.begin(), own.end(),
                        [&](const SystemPart& part) { return CanRunForEach(part.Struct, body(part), files); });
}

// Adds the checks for the system `name`, which has no ForEach: the engine must not run the one of `bases` for a base too.
void AddRepeatedForEachChecks(const std::vector<ModuleFile>& files, std::span<const SystemPart> bases, bool isVirtual,
                              const std::string& name, ReflectedSystem& system)
{
    for (std::size_t i = 0; i < bases.size(); ++i)
    {
        // Where a nearer base overrides a virtual ForEach, the system and this base run different ones.
        const SystemPart& part = bases[i];
        if (!IsPerEntityStruct(part) || !IsReadAsASystem(part, files) || (isVirtual && Declares(bases.first(i), kForEach)))
            continue;
        system.ForEachChecks.push_back(ForEachCheck{
            "RunsForEachOnce", name + ", " + part.Base, system.Line,
            "the engine runs the 'ForEach' of the system '" + part.Base + "' twice, once for it and once for '" + name +
                "', which has none of its own. Fix: " + TemplateFix(bases.subspan(i), name) + "."});
    }
}

// True when `s` does something for the engine: it names a hook, it has a constructor to do its work, or a macro can declare
// one of them.
bool CanDoWork(const ParsedStruct& s, std::string_view body)
{
    return FindMethod(s, s.Name) != nullptr || CanDeclareAMemberByMacro(body) ||
           std::any_of(std::begin(kHooks), std::end(kHooks), [body](const SystemHook& hook) { return ContainsWord(body, hook.Name); });
}

// CanDoWork for a type of the module that a system inherits.
bool CanDoWork(const ModuleType& type, const std::vector<ModuleFile>& files)
{
    const std::string_view text = files[type.File].Source.Text;
    const std::optional<ParsedStruct> parsed = StructParser::ParseType(text, type.Offset);
    return parsed && CanDoWork(*parsed, BodyOf(text, *parsed));
}

// Reports an EntitySystem whose own hook hides the one that runs its ForEach.
void ReportHiddenForEach(const ModuleFile& file, const ParsedStruct& system, const Ancestry& ancestry, std::string_view body,
                         std::string_view forEachHook, const std::vector<ModuleFile>& files, std::ostream& err)
{
    const MethodDecl* hook = FindMethod(system, forEachHook);
    if (!ancestry.Has(kEntitySystemBase) || hook == nullptr || FindMethod(system, kForEach) == nullptr ||
        CanRunForEach(system, body, files))
        return;
    err << "warning: " << Place(file, hook->Line) << "the system '" << QualifiedName(system.Namespace, system.Name)
        << "' never runs its '" << kForEach << "', because its own '" << forEachHook
        << "' replaces the one that runs it. Fix: move one of the two to a system of its own.\n";
}

// Reports each method of `system` whose name is a hook's with a slip in it, a hook that hides the system's ForEach, and a
// system that has no hook and no constructor to do its work.
// Returns false when one is an error: a method that takes the world, or whose name differs in letter case only.
bool ReportHooks(const ModuleFile& file, const ParsedStruct& system, const Ancestry& ancestry, const std::vector<ModuleFile>& files,
                 std::ostream& err)
{
    const std::string name = QualifiedName(system.Namespace, system.Name);
    const std::string_view body = BodyOf(file.Source.Text, system);
    const std::string_view forEachHook = ForEachHook(body, ancestry, files);
    bool ok = true;
    bool misspelled = false;
    for (const MethodDecl& method : system.Methods)
    {
        const SystemHook* hook = HasAnotherBase(system, ancestry) ? nullptr : MisspelledHook(method.Name);
        if (hook == nullptr || FindMethod(system, hook->Name) != nullptr || ModuleUses(files, method.Name, UsesFunction))
            continue;
        const bool hidesForEach = hook->Name == forEachHook && ancestry.Has(kEntitySystemBase);
        const bool isError = TakesTheWorldFirst(method.Params) || EqualsIgnoreCase(method.Name, hook->Name);
        err << (isError ? "error: " : "warning: ") << Place(file, method.Line) << "nothing calls '" << method.Name
            << "' of the system '" << name << "'. Did you mean the hook '" << hook->Name << "'? Fix: write `" << hook->Declaration
            << "`"
            << (hidesForEach ? " in a system of its own, because here it would replace the one that runs 'ForEach'" : "")
            << ", or give a function of your own another name.\n";
        ok = ok && !isError;
        misspelled = true;
    }

    ReportHiddenForEach(file, system, ancestry, body, forEachHook, files, err);
    const bool canDoWork = HasAnotherBase(system, ancestry) || ancestry.Has(kEntitySystemBase) || CanDoWork(system, body) ||
                           std::any_of(ancestry.OwnTypes.begin(), ancestry.OwnTypes.end(),
                                       [&files](const ModuleType* type) { return CanDoWork(*type, files); });
    if (!misspelled && !canDoWork && !ModuleUsesType(files, file, system.HeadBegin, system.BodyEnd, system.Name))
    {
        std::vector<std::string> declarations;
        for (const SystemHook& hook : kHooks)
            declarations.push_back("`" + std::string(hook.Declaration) + "`");
        err << "warning: " << Place(file, system.DeclLine) << "the system '" << name
            << "' has no hook, so the engine never calls it. Fix: declare " << Join(declarations, ", ", " or ") << ".\n";
    }
    return ok;
}

// Reports each constant of `part` whose name is one slip from `constant`, when it has the type of that constant and nothing in
// the module uses it. `reported` holds the places of these errors, because many systems can have one base. `ancestry` is that
// of the system. Returns false when there is a new one.
bool ReportSlipsOf(const SystemConstant& constant, const SystemPart& part, const Ancestry& ancestry,
                   const std::vector<ModuleFile>& files, FlatSet<std::string>& reported, std::ostream& err)
{
    const ParsedStruct& declaring = part.Struct;
    const std::string_view text = files[part.File].Source.Text;
    bool ok = true;
    for (std::size_t at = FindWord(text, constant.Type, declaring.BodyBegin); at < declaring.BodyEnd;
         at = FindWord(text, constant.Type, at + constant.Type.size()))
    {
        const std::size_t begin = FunctionParser::SkipSpace(text, at + constant.Type.size());
        const std::string name = FirstToken(text.substr(begin, declaring.BodyEnd - begin));
        if (name.empty() || !OneSlipApart(ToLowerAscii(name), ToLowerAscii(constant.Name)) ||
            !IsTypeOfAStaticMember(text, at, declaring.Name) || IsFunctionDeclaration(text, begin, begin + name.size()) ||
            ModuleUses(files, name, UsesConstant))
            continue;
        const std::string place = Place(files[part.File], LineNumberAt(text, begin));
        if (!reported.Insert(place + name))
            continue;
        err << "error: " << place << "nothing reads '" << name << "' of the system '"
            << (part.Base.empty() ? QualifiedName(declaring.Namespace, declaring.Name) : part.Base) << "'";
        if (constant.IsForEntitySystemsOnly && !ancestry.Has(kEntitySystemBase))
            err << ", and only an ECS::EntitySystem uses a " << constant.Name
                << ". Fix: remove it, and write OnFixedUpdate for the code that runs in each fixed step";
        else
            err << ". Did you mean the constant '" << constant.Name << "'? Fix: write `static constexpr ECS::" << constant.Type
                << " " << constant.Name << " = ...;`";
        err << ", or give a constant of your own another name.\n";
        ok = false;
    }
    return ok;
}

// Reports the slips in the constants that the engine reads, in all parts of one system. When a part has the right name, a near
// name is no slip. Returns false when there is a new one.
bool ReportMisspelledConstants(const std::vector<SystemPart>& parts, const Ancestry& ancestry,
                               const std::vector<ModuleFile>& files, FlatSet<std::string>& reported, std::ostream& err)
{
    bool ok = true;
    for (const SystemConstant& constant : kConstants)
    {
        const bool hasRightName = std::any_of(parts.begin(), parts.end(), [&constant, &files](const SystemPart& part) {
            return ContainsWord(BodyOf(files[part.File].Source.Text, part.Struct), constant.Name);
        });
        for (std::size_t i = 0; i < parts.size() && !hasRightName; ++i)
            ok = ReportSlipsOf(constant, parts[i], ancestry, files, reported, err) && ok;
    }
    return ok;
}

} // namespace

const SystemHook* FindHook(std::string_view name)
{
    const auto hook = std::find_if(std::begin(kHooks), std::end(kHooks), [name](const SystemHook& h) { return h.Name == name; });
    return hook == std::end(kHooks) ? nullptr : hook;
}

std::vector<SystemPart> FindParts(const std::vector<ModuleFile>& files, std::size_t file, const ParsedStruct& system,
                                  const TypeHierarchy& types, std::string_view systemBase)
{
    std::vector<SystemPart> parts{SystemPart{system, {}, file, types.Of(system.Bases, system.Namespace)}};
    const std::vector<const ModuleType*> ownTypes = parts.front().Inherited.OwnTypes;
    for (const ModuleType* type : ownTypes)
    {
        Ancestry inherited = types.Of(type->Bases, type->Scope);
        if (IsSystem(inherited, systemBase))
            if (std::optional<ParsedStruct> base = StructParser::ParseType(files[type->File].Source.Text, type->Offset))
                parts.push_back(SystemPart{std::move(*base), type->CppName, type->File, std::move(inherited), type->IsTemplate});
    }
    return parts;
}

void AddChecks(const ModuleFile& file, const SystemPart& declaring, ReflectedSystem& system)
{
    const auto lineOf = [&declaring, &system](int line) { return declaring.Base.empty() ? line : system.Line; };
    // The engine's system bases have no virtual function, so an override is a function of another base. When that base is a
    // system, its own declaration of the function is the hook.
    for (const MethodDecl& method : declaring.Struct.Methods)
    {
        const SystemHook* hook = FindHook(method.Name);
        const bool known = std::any_of(system.Hooks.begin(), system.Hooks.end(),
                                       [hook](const DeclaredHook& declared) { return declared.Hook == hook; });
        if (hook != nullptr && !known && !method.IsOverride)
            system.Hooks.push_back(DeclaredHook{hook, declaring.Base, lineOf(method.Line)});
    }

    const std::string_view body = BodyOf(file.Source.Text, declaring.Struct);
    std::vector<NamedConstant> constants;
    for (const SystemConstantCheck& check : kConstantChecks)
    {
        const std::size_t at = FindConstant(body, check);
        const bool known = std::any_of(system.Constants.begin(), system.Constants.end(), [&check](const NamedConstant& named) {
            return named.Check == &check || (named.IsDeclared && named.Check->Constant == check.Constant);
        });
        if (at != std::string_view::npos && !known)
            constants.push_back(NamedConstant{&check, declaring.Base,
                                              lineOf(LineNumberAt(file.Source.Text, declaring.Struct.BodyBegin + at)),
                                              DeclaresMember(body, check.Constant)});
    }
    system.Constants.insert(system.Constants.end(), constants.begin(), constants.end());
}

void AddForEachChecks(const std::vector<ModuleFile>& files, const std::vector<SystemPart>& parts, const TypeHierarchy& types,
                      ReflectedSystem& system)
{
    const SystemPart& self = parts.front();
    if (!self.Inherited.Has(kEntitySystemBase))
        return;
    const std::string name = QualifiedName(system.Namespace, system.Name);
    const auto base = std::find_if(parts.begin(), parts.end(), IsPerEntityStruct);
    const std::span<const SystemPart> own(parts.begin(), base);
    const std::span<const SystemPart> bases(base, parts.end());
    const std::optional<EntityMember> member = FindEntityMember(own, files, system.Line);
    const bool isCadence = member && member->Name == kCadence;
    const bool isVirtual = IsForEachVirtual(bases);
    const std::string_view hook =
        bases.empty() ? std::string_view()
                      : ForEachHook(BodyOf(files[base->File].Source.Text, base->Struct), base->Inherited, files);
    const bool inheritsTwo = types.CountOf(kEntitySystemBase, self.Struct.Bases, self.Struct.Namespace) > 1;
    if (!bases.empty() && !isCadence && Declares(own, hook))
        return;
    if (isVirtual && !isCadence && !inheritsTwo && Declares(own, kForEach))
    {
        // The compiler checks a function with `override`.
        if (member && OnlyEntitySystemRunsForEach(own, bases, hook, files))
            system.ForEachChecks.push_back(ForEachCheck{
                "OverridesForEach", name, member->Line,
                "the engine never runs the 'ForEach' of the system '" + name + "', because it does not override the virtual one of its "
                    "base '" + base->Base + "'. Fix: give it the parameters of that one, with no `const` after them, and write `override`."});
        return;
    }

    if (member && !isCadence)
        system.ForEachChecks.push_back(ForEachCheck{
            "ForEachFits", name, member->Line,
            "the engine cannot run this 'ForEach' of the system '" + name +
                "'. Fix: declare it as `void ForEach(Component& component, float dt)`: a reference to each component, then "
                "`float dt`, and no `static`, `const` or `noexcept`."});

    if (member || bases.empty() || inheritsTwo)
    {
        const auto through = bases.empty() ? std::find_if(parts.begin() + 1, parts.end(), InheritsEntitySystem) : base;
        const std::string mistake = EntityMistake(name, std::span(through, parts.end()), inheritsTwo);
        system.ForEachChecks.push_back(ForEachCheck{
            inheritsTwo ? "HasAnUpdateHook" : "RunsItsForEach", name, member ? member->Line : system.Line,
            std::string("the engine never ") + (isCadence ? "uses the 'Cadence'" : "runs the 'ForEach'") + " of the system '" + name +
                "', because " + mistake + "."});
        return;
    }
    // The own hook of a base runs in place of the ForEach in this system too.
    if (HookRunsForEach(self.Inherited, bases, hook, files, types))
        AddRepeatedForEachChecks(files, bases, isVirtual, name, system);
}

bool IsSystem(const Ancestry& ancestry, std::string_view systemBase)
{
    return ancestry.Has(systemBase) || ancestry.Has(kEntitySystemBase);
}

bool Report(const std::vector<ModuleFile>& files, const TypeHierarchy& types, std::string_view systemBase, std::ostream& err)
{
    bool ok = true;
    FlatSet<std::string> reportedConstants;
    for (std::size_t i = 0; i < files.size(); ++i)
    {
        const ModuleFile& file = files[i];
        for (const UnregisteredType& type : FindUnregisteredTypes(file, i, types, {systemBase, kEntitySystemBase}, "system"))
            if (!ModuleUsesType(files, file, type.Begin, type.End, type.Name))
                err << "warning: " << Place(file, type.Line) << "the engine never runs the system '" << type.Name << "', because "
                    << type.Reason << ". Fix: " << type.Fix << ".\n";
        for (const ParsedStruct& s : file.Structs)
        {
            const Ancestry ancestry = types.Of(s.Bases, s.Namespace);
            if (!IsSystem(ancestry, systemBase))
                continue;
            const bool hooksAreRight = ReportHooks(file, s, ancestry, files, err);
            ok = ReportMisspelledConstants(FindParts(files, i, s, types, systemBase), ancestry, files, reportedConstants, err) &&
                 hooksAreRight && ok;
        }
    }
    return ok;
}

} // namespace GameEngine::ComponentScanner::SystemChecks
