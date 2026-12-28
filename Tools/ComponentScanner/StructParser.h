#pragma once

#include "SourceWarning.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ComponentScanner
{

// One data member. DeclLine/EndLine are the 1-based source line range the declaration
// spans (from the first token to its terminating ';'), so a marker comment captured from
// the raw text can be associated with the field it annotates. ArrayExtent is the text
// between the first '[' and the last ']' of an array declarator ("3", "kMaxWeights",
// "kCapacity + 1", "4][4" for a two-dimensional array); nullopt for a non-array field.
// Initializer is the default member initializer as written: the text after '=' ("1.0f",
// "{}", "{0.0f, 1.0f, 0.0f}") or a brace initializer with its braces ("{1.0f}"); nullopt when
// the field has none.
struct FieldDecl
{
    std::string Type;
    std::string Name;
    int DeclLine = -1;
    int EndLine = -1;
    std::optional<std::string> ArrayExtent;
    std::optional<std::string> Initializer;
};

// One member function as declared: the text between its parentheses and the 1-based line of its name. A destructor's
// name starts with '~'.
struct MethodDecl
{
    std::string Name;
    std::string Params;
    int Line = -1;
    bool IsOverride = false; // marked `override` or `final`, so a base declares it
    bool IsVirtual = false;  // marked `virtual`, so a function of a derived type can override it
};

struct ParsedStruct
{
    std::string Name;
    std::string Namespace; // fully-qualified, e.g. "GameEngine::Components"

    // 1-based line number of the "struct X" declaration head, so a raw-text struct marker
    // ("// @ge-no-add") can be associated with the struct it precedes. -1 when unknown.
    int DeclLine = -1;

    std::vector<FieldDecl> Fields;
    std::vector<MethodDecl> Methods;
    bool HasVirtual = false;

    // The `struct` keyword and the body between the braces, as offsets into the parsed source.
    std::size_t HeadBegin = 0;
    std::size_t BodyBegin = 0;
    std::size_t BodyEnd = 0;

    // The raw base-clause text (between ':' and '{'), e.g. "public ECS::ComponentBase".
    // Empty when the struct has no bases.
    std::string Bases;

    // Set when the body contains a bare ALL-CAPS macro invocation (e.g. a GE_*_FIELDS
    // field-injection macro). The scanner does not run the preprocessor, so fields hidden
    // behind such a macro are invisible; the struct is skipped rather than emitted with an
    // incomplete field list.
    std::optional<std::string> UnexpandedMacro;

    // The 1-based lines of the data members that are not in Fields, because the scanner cannot read their declarations: an
    // anonymous union, a member with a type that is defined with it, one with parentheses in its type, a call of a macro, or a
    // bit-field, which is in Fields.
    std::vector<int> UnreadMembers;
};

// The head of a struct or class with a body, at any depth. Bases is empty without a base clause. Offset is the position
// of its `struct` or `class` keyword in the source, and End the position after its body.
struct TypeHead
{
    std::string Name;
    std::string Bases;
    std::size_t Offset = 0;
    std::size_t End = 0;
    int Line = -1;
    bool IsTemplate = false;
};

// Lightweight C++ struct scanner over comment/literal-stripped source. Tracks namespace
// nesting so each struct gets a fully-qualified enclosing namespace, then brace-matches
// each struct body and extracts its top-level data members. A struct name may hold UTF-8
// letters (the bytes past ASCII), so a caller can name such a struct instead of missing it.
// A namespace nested deeper than kMaxNamespaceDepth is skipped whole with a warning.
namespace StructParser
{
constexpr int kMaxNamespaceDepth = 256;

std::vector<ParsedStruct> Parse(std::string_view source, std::vector<SourceWarning>& outWarnings);

// Every struct and class with a body, also the ones that Parse leaves out: a class, a template, and a type inside
// another type or a function body.
std::vector<TypeHead> FindTypes(std::string_view source);

// The struct or class whose keyword is at `offset`, with its members, or nullopt when none starts there. Its Namespace is
// empty.
std::optional<ParsedStruct> ParseType(std::string_view source, std::size_t offset);

// The position of a type's name after its `struct` or `class`, which ends at `pos`: past attributes, `alignas(16)`, and
// macros such as GAME_API and GAME_ALIGN(16). `outIsElaborated` tells that a word that looks like no macro came before the
// name: "struct Door front" names a type and defines none, unless a base clause follows.
std::size_t SkipToTypeName(std::string_view source, std::size_t pos, bool& outIsElaborated);
}

} // namespace GameEngine::ComponentScanner
