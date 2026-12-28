#include "ReflectionEmitter.h"

#include "CppText.h"
#include "MemberCount.h"
#include "NumberFormat.h"
#include "SystemChecks.h"

#include "Types/FlatMap.h"

#include <algorithm>

namespace GameEngine::ComponentScanner::ReflectionEmitter
{
namespace
{

// "0" -> "0.0f", "1.5" -> "1.5f", "1E-05" -> "1E-05f": a float literal needs a point or an
// exponent before the suffix.
std::string CppFloatLiteral(double value)
{
    std::string text = NumberFormat::ShortestRoundTrip(value);
    if (text.find_first_of(".eE") == std::string::npos)
        text += ".0";
    return text + "f";
}

// The GE_REFLECT_FIELD_RANGE argument list ("Min, Max"); an omitted Max binds an open maximum.
std::string FieldRangeArgs(const FieldRange& range)
{
    const std::string max = range.Max ? CppFloatLiteral(*range.Max) : "::std::numeric_limits<float>::infinity()";
    return CppFloatLiteral(range.Min) + ", " + max;
}

std::string JoinNames(const std::vector<const ReflectedStruct*>& structs)
{
    std::string names;
    for (const ReflectedStruct* r : structs)
    {
        if (!names.empty())
            names += ", ";
        names += r->Name;
    }
    return names;
}

// Emit one cap-free registration block: a BEGIN, one FIELD per member, an END (addable) or
// END_NO_ADD (kept out of the Add Component menu), followed by the GE_REFLECT_* lines for
// fields and structs carrying metadata markers. A tag (no fields) registers with one
// GE_REGISTER_TAG_COMPONENT line instead of the block.
std::string FormatRegisterBlock(const std::string& qualified, const ReflectedStruct& r, const EnumTable& enums)
{
    const char* endMacro = r.IsAddable() ? "GE_REGISTER_COMPONENT_END" : "GE_REGISTER_COMPONENT_END_NO_ADD";

    std::string out;
    if (r.Fields.empty())
    {
        out += std::string(r.IsAddable() ? "GE_REGISTER_TAG_COMPONENT" : "GE_REGISTER_TAG_COMPONENT_NO_ADD") + "(" + qualified + ")\n";
    }
    else
    {
        out += "GE_REGISTER_COMPONENT_BEGIN(" + qualified + ")\n";
        for (const ReflectedField& f : r.Fields)
            out += "    GE_REGISTER_COMPONENT_FIELD(" + qualified + ", " + f.Name + ")\n";
        out += std::string(endMacro) + "(" + qualified + ")\n";
    }

    for (const ReflectedField& f : r.Fields)
        if (const std::optional<std::string> flagExpr = FieldFlagExpr(f))
            out += "GE_REFLECT_FIELD_FLAGS(" + qualified + ", " + f.Name + ", " + *flagExpr + ");\n";

    for (const ReflectedField& f : r.Fields)
        if (f.Tooltip)
            out += "GE_REFLECT_FIELD_TOOLTIP(" + qualified + ", " + f.Name + ", " + CppStringLiteral(*f.Tooltip) + ");\n";

    for (const ReflectedField& f : r.Fields)
        if (f.Label)
            out += "GE_REFLECT_FIELD_LABEL(" + qualified + ", " + f.Name + ", " + CppStringLiteral(*f.Label) + ");\n";

    for (const ReflectedField& f : r.Fields)
        if (f.Range)
            out += "GE_REFLECT_FIELD_RANGE(" + qualified + ", " + f.Name + ", " + FieldRangeArgs(*f.Range) + ");\n";

    if (r.DoNotSerialize)
        out += "GE_REFLECT_COMPONENT_DONOTSERIALIZE(" + qualified + ");\n";

    if (r.EditorOnly)
        out += "GE_REFLECT_COMPONENT_EDITORONLY(" + qualified + ");\n";

    if (r.Element)
        out += "GE_REFLECT_COMPONENT_HELD_BY_OTHERS(" + qualified + ");\n";

    if (r.EngineInternal)
        out += "GE_REFLECT_COMPONENT_ENGINE_INTERNAL(" + qualified + ", " + CppStringLiteral(r.Writer) + ");\n";
    else if (r.ReadOnly)
        out += "GE_REFLECT_COMPONENT_ENGINE_OWNED(" + qualified + ", " + CppStringLiteral(r.Writer) + ");\n";

    // Bind enum-typed fields to their value-name table (emitted above) for name serialization.
    for (const ReflectedField& f : r.Fields)
        if (const EnumDecl* ed = enums.Of(f))
            out += "GE_REFLECT_ENUM_FIELD(" + qualified + ", " + f.Name + ", " + ed->Name + ")\n";

    return out;
}

// The checks that each component has as many members as its table has fields: a scene does not save a member without one.
std::string FormatMemberChecks(const std::vector<ReflectedStruct>& reflected)
{
    std::vector<CountedStruct> counted;
    for (const ReflectedStruct& r : reflected)
        for (const SourcePlace& place : r.CheckedAt)
            counted.push_back(CountedStruct{QualifiedName(r.Namespace, r.Name), place.File, place.Line, r.Fields.size()});
    return MemberCount::EmitChecks(counted);
}

// The value-name table of an enum, and the check that the compiler makes of it for the type of each field that gets it.
std::string FormatEnumTable(const EnumDecl& declared)
{
    std::string out = "GE_REFLECT_ENUM_TABLE_BEGIN(" + declared.Name + ")\n";
    for (const EnumMember& member : declared.Members)
    {
        const std::string entry = "\"" + member.Name + "\", " + std::to_string(member.Value);
        out += member.Label ? "    GE_REFLECT_ENUM_TABLE_LABELED_VALUE(" + entry + ", " + CppStringLiteral(*member.Label) + ")\n"
                            : "    GE_REFLECT_ENUM_TABLE_VALUE(" + entry + ")\n";
    }
    out += "GE_REFLECT_ENUM_TABLE_END()\n";

    // A header after the enum can define a macro with the name of an enumerator, as system headers do with ERROR.
    for (const EnumMember& member : declared.Members)
        out += "#undef " + member.Name + "\n";
    out += "GE_REFLECT_ENUM_CHECK_BEGIN(" + declared.Name + ")\n";
    for (const EnumMember& member : declared.Members)
        out += "    GE_REFLECT_ENUM_CHECK_VALUE(" + member.Name + ")\n";
    out += "GE_REFLECT_ENUM_CHECK_END()\n";
    return out;
}

// Appends one FieldFlags enumerator to a "A | B" expression.
void AppendFlag(std::string& flags, const char* flag)
{
    if (!flags.empty())
        flags += " | ";
    flags += flag;
}

// A static_assert on `check`, a concept in ECS::Detail (GameSDK/System.h), with its template arguments. The #line before it
// puts the error at `line` of `file`.
std::string FormatSystemAssert(const std::string& file, int line, const std::string& check, const std::string& arguments,
                               const std::string& message)
{
    return StaticAssertAt(file, line, "::GameEngine::ECS::Detail::" + check + "<" + arguments + ">", message);
}

// The checks that the engine can create the system number `index`, which no type of the module inherits. The struct makes each
// compiler name the functions that an abstract type does not define; for an array, MSVC names none. It calls no constructor,
// so a missing default constructor gives only the error of CanBeCreated.
std::string FormatCreationChecks(const ReflectedSystem& system, const std::string& qualified, std::size_t index)
{
    const std::string because = "the engine cannot create the system '" + qualified + "', because it ";
    const std::string isAbstract = because + "is abstract: it does not define a function that is declared with `= 0`. Fix: define the "
                                             "function in the system with `override`. Make a base for the systems of another module a "
                                             "template. A system that inherits this one only through a template argument is not "
                                             "registered: inherit it directly.";
    const std::string hasNoConstructor = because + "has no public default constructor. Fix: declare one as public, or give each "
                                                   "parameter of its constructor a default value.";
    return FormatSystemAssert(system.File, system.Line, "IsNotAbstract", qualified, isAbstract) + "#line " +
           std::to_string(system.Line) + "\nnamespace { struct ge_system_object_" + std::to_string(index) + " { " + qualified +
           " ge_object; }; }\n" +
           FormatSystemAssert(system.File, system.Line, "CanBeCreated", qualified, hasNoConstructor);
}

// True when the registration asserts that the adapter can call the hook `name` of `system`: only for a hook that the scanner
// found in the text of the system.
bool AssertsHook(const ReflectedSystem& system, std::string_view name)
{
    return std::any_of(system.Hooks.begin(), system.Hooks.end(),
                       [name](const DeclaredHook& declared) { return declared.Hook->Name == name; });
}

// The concept that the registration asserts for `check` in `system`.
std::string_view ConceptFor(const SystemConstantCheck& check, const ReflectedSystem& system)
{
    return !check.ConceptBesideTheStepHook.empty() && AssertsHook(system, "OnFixedUpdate") ? check.ConceptBesideTheStepHook
                                                                                          : check.Concept;
}

// The asserts for each system, for its ForEach, for each hook that the system or a base of it declares, and for each constant
// that one of them names. A system that another type inherits can be a base only, so the engine need not be able to create it.
std::string FormatSystemChecks(const std::vector<ReflectedSystem>& systems)
{
    std::string out;
    for (std::size_t i = 0; i < systems.size(); ++i)
    {
        const ReflectedSystem& system = systems[i];
        const std::string qualified = QualifiedName(system.Namespace, system.Name);
        if (!system.IsABase)
            out += FormatCreationChecks(system, qualified, i);
        for (const ForEachCheck& check : system.ForEachChecks)
            out += FormatSystemAssert(system.File, check.Line, check.Concept, check.Arguments, check.Message);
        for (const DeclaredHook& declared : system.Hooks)
        {
            const std::string hook(declared.Hook->Name);
            std::string message = "the engine cannot call the hook '" + hook + "' of the system '" + qualified + "'";
            if (!declared.Base.empty())
                message += ", which its base '" + declared.Base + "' declares";
            message += ". Fix: declare it public as `" + std::string(declared.Hook->Declaration) + "`";
            if (!declared.Base.empty())
                message += " in the base or in the system, inherit the base as public";
            out += FormatSystemAssert(system.File, declared.Line, hook + "Fits", qualified,
                                      message + ", or give a function of your own another name.");
        }
        for (const NamedConstant& constant : system.Constants)
        {
            const std::string through = constant.Base.empty() ? "" : ", through its base '" + constant.Base + "',";
            out += FormatSystemAssert(system.File, constant.Line, std::string(ConceptFor(*constant.Check, system)), qualified,
                                      "the system '" + qualified + "'" + through + " " + std::string(constant.Check->Mistake));
        }
    }
    return out;
}

// Drop trailing whitespace and end with exactly one newline.
std::string TrimEndWithNewline(std::string text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.pop_back();
    return text + "\n";
}

} // namespace

std::optional<std::string> FieldFlagExpr(const ReflectedField& field)
{
    std::string flags;
    if (field.Hidden)
        AppendFlag(flags, "::GameEngine::ECS::FieldFlags::Hidden");
    if (field.ReadOnly)
        AppendFlag(flags, "::GameEngine::ECS::FieldFlags::ReadOnly");
    if (field.Transient)
        AppendFlag(flags, "::GameEngine::ECS::FieldFlags::Transient");
    if (flags.empty())
        return std::nullopt;
    return flags;
}

std::string EmitGeneratedCpp(const std::vector<ReflectedStruct>& reflected, const std::vector<std::string>& includes,
                             bool userMode, const EnumTable& enums)
{
    FlatMap<std::string, std::vector<const ReflectedStruct*>> byHeader;
    for (const ReflectedStruct& r : reflected)
        byHeader.GetOrInsert(r.Header).push_back(&r);

    std::string out;
    out += "// AUTO-GENERATED by ComponentScanner -- do not edit by hand.\n";
    out += "// Regenerate by running the ComponentScanner tool over the component headers.\n";
    out += "// One cap-free GE_REGISTER_COMPONENT_BEGIN/_FIELD/_END block per reflected\n";
    out += "// component struct (+ GE_REFLECT_FIELD_FLAGS / GE_REFLECT_FIELD_TOOLTIP metadata).\n";
    out += "\n";
    // User DLLs use the PCH-light registration header: the same GE_REGISTER_COMPONENT_*
    // macros, but the factory adds via type-erased bytes (no World::AddComponentImmediate<T>
    // template instantiation). The engine's own generated TU keeps the typed path.
    out += userMode
               ? "#include \"Components/ComponentRegistrationLite.h\"  // GE_REGISTER_COMPONENT_BEGIN/_FIELD/_END (type-erased)\n"
               : "#include \"Components/ComponentRegistration.h\"  // GE_REGISTER_COMPONENT_BEGIN/_FIELD/_END\n";
    out += "\n";

    for (const std::string& inc : includes)
    {
        const std::vector<const ReflectedStruct*>* structs = byHeader.Find(inc);
        if (structs != nullptr && !structs->empty())
            out += "#include \"" + inc + "\"  // " + JoinNames(*structs) + "\n";
        else
            out += "#include \"" + inc + "\"\n";
    }

    out += "\n";

    // Enum tables: one constexpr name<->value table per enum actually used by a reflected
    // field, emitted before the component blocks (the GE_REFLECT_ENUM_FIELD lines reference
    // GeEnumTables::<EnumName>). Sorted by name for a stable generated file.
    FlatMap<std::string, const EnumDecl*> usedEnums;
    for (const ReflectedStruct& r : reflected)
        for (const ReflectedField& f : r.Fields)
            if (const EnumDecl* ed = enums.Of(f))
                usedEnums.InsertOrAssign(ed->Name, ed);

    if (!usedEnums.Empty())
    {
        out += "// --- enum value-name tables (constexpr; bound to fields below) ---\n";
        for (const auto& [name, ed] : usedEnums)
            out += FormatEnumTable(*ed);
        out += "\n";
    }

    for (const std::string& inc : includes)
    {
        const std::vector<const ReflectedStruct*>* structs = byHeader.Find(inc);
        if (structs == nullptr)
            continue;
        for (const ReflectedStruct* r : *structs)
        {
            out += FormatRegisterBlock(QualifiedName(r->Namespace, r->Name), *r, enums);
            out += "\n";
        }
    }

    // Last, because each check has a #line.
    out += FormatMemberChecks(reflected);
    return TrimEndWithNewline(std::move(out));
}

std::string EmitSystemRegistrationCpp(const std::vector<ReflectedSystem>& systems,
                                      const std::vector<std::string>& includes)
{
    FlatMap<std::string, std::vector<const ReflectedSystem*>> byHeader;
    for (const ReflectedSystem& s : systems)
        byHeader.GetOrInsert(s.Header).push_back(&s);

    std::string out;
    out += "// AUTO-GENERATED by ComponentScanner --detect-system-base -- do not edit by hand.\n";
    out += "// One RegisterSystem<T> per ECS::SystemBase-derived user system. It leaves out a base that the engine\n";
    out += "// cannot create. Each started world has its own object of each system.\n";
    out += "\n";
    out += "#include \"GameSDK/System.h\"  // RegisterSystem + the typed Query API\n";
    out += "\n";

    for (const std::string& inc : includes)
    {
        std::string names;
        for (const ReflectedSystem* s : byHeader.GetOrInsert(inc))
        {
            if (!names.empty())
                names += ", ";
            names += s->Name;
        }
        out += "#include \"" + inc + "\"  // " + names + "\n";
    }
    out += "\n";

    out += "namespace {\n";
    int n = 0;
    for (const std::string& inc : includes)
    {
        for (const ReflectedSystem* s : byHeader.GetOrInsert(inc))
        {
            const std::string q = QualifiedName(s->Namespace, s->Name);
            out += "[[maybe_unused]] const bool ge_user_system_" + std::to_string(n++) + " =\n";
            out += "    ::GameEngine::ECS::Detail::RegisterSystem<" + q + ">(\"" + q + "\");\n";
        }
    }
    out += "} // namespace\n";

    if (const std::string checks = FormatSystemChecks(systems); !checks.empty())
        out += "\n// The engine must be able to create each system, and to use every hook and every constant that it declares.\n" +
               checks;

    return TrimEndWithNewline(std::move(out));
}

} // namespace GameEngine::ComponentScanner::ReflectionEmitter
