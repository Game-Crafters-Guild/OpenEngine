#include "MemberCount.h"

#include "CppText.h"

#include "Types/FlatSet.h"

namespace GameEngine::ComponentScanner::MemberCount
{
namespace
{

// Each compiler names this function with its error, so the name says the fix.
constexpr const char* kFunction = "ge_write_each_member_as_a_type_and_a_name_without_a_macro_or_an_if";

// A build with /W4 and /WX must not stop at the names of a binding, which nothing reads.
constexpr const char* kChecksBegin = "#ifdef _MSC_VER\n#pragma warning(push)\n#pragma warning(disable : 4101 4189)\n#endif\n";
constexpr const char* kChecksEnd = "#ifdef _MSC_VER\n#pragma warning(pop)\n#endif\n";

// A structured binding needs one name for each member. The function is a template that only a decltype uses, so the compiler
// checks it, names the component and emits no code. Each name starts with "ge_", because a header of the game can have a macro
// such as `Count` or `value`.
std::string EmitBinding(const CountedStruct& counted)
{
    std::string names;
    for (std::size_t i = 0; i < counted.MemberCount; ++i)
        names += (i == 0 ? "ge_member_" : ", ge_member_") + std::to_string(i);
    const std::string function = kFunction;
    return LineDirective(counted.File, counted.Line) + "template <class ge_component> auto " + function +
           "(ge_component* ge_value) { [[maybe_unused]] auto& [" + names + "] = *ge_value; } using ge_checked = decltype(" + function +
           "(static_cast<::" + counted.CppName + "*>(nullptr)));\n";
}

} // namespace

std::string EmitChecks(const std::vector<CountedStruct>& structs)
{
    if (structs.empty())
        return {};
    std::string out = kChecksBegin;
    FlatSet<std::string> checked;
    for (const CountedStruct& counted : structs)
    {
        if (!checked.Insert(counted.CppName + LineDirective(counted.File, counted.Line)))
            continue;
        out += "namespace ge_member_count_" + std::to_string(checked.Size()) + " {\n";
        out += counted.MemberCount > 0
                   ? EmitBinding(counted)
                   : StaticAssertAt(counted.File, counted.Line, "::std::is_empty_v<::" + counted.CppName + ">",
                                    "the scanner found no member in '" + counted.CppName +
                                        "', and it has one. Fix: write each member as `Type Name;`, without a macro.");
        out += "}\n";
    }
    return out + kChecksEnd;
}

} // namespace GameEngine::ComponentScanner::MemberCount
