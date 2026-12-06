// Serialization's JSON text edits: setting, inserting and removing members of one object in authored
// JSON text leaves every other byte, and input an edit cannot read is refused whole with its reason.

#include "Serialization/JsonTextEdit.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>
#include <vector>

using GameEngine::Serialization::DescribeRefusal;
using GameEngine::Serialization::JsonTextEditResult;
using GameEngine::Serialization::JsonTextRefusal;
using GameEngine::Serialization::kEditNestingLimit;
using GameEngine::Serialization::RemoveObjectMembers;
using GameEngine::Serialization::SetObjectMember;

namespace
{

const std::vector<std::string> kProperties{"properties"};

// The edited text, or nothing when the edit is refused.
std::optional<std::string> TextOf(const JsonTextEditResult& result)
{
    if (!result)
        return std::nullopt;
    return result.Text;
}

std::optional<std::string> RemoveProperties(const std::string& text, std::vector<std::string> keys)
{
    return TextOf(RemoveObjectMembers(text, kProperties, keys));
}

std::optional<std::string> SetProperty(const std::string& text, const std::string& key, const std::string& value)
{
    return TextOf(SetObjectMember(text, kProperties, key, value));
}

// `text` with the first `from` replaced by `to`.
std::string Replaced(std::string text, const std::string& from, const std::string& to)
{
    const size_t at = text.find(from);
    EXPECT_NE(at, std::string::npos) << from;
    if (at != std::string::npos)
        text.replace(at, from.size(), to);
    return text;
}

// A file with four members in "properties"; each edit below names the text it must leave.
const std::string kFile = "{\n"
                          "  \"name\": \"a } \\\" \\\\ b\",\n"
                          "  \"properties\": {\n"
                          "    \"first\": [0.8, 0.9, 1.0],\n"
                          "    \"nested\": {\"inner\": [1, {\"deep\": \"} ]\"}]},\n"
                          "    \"quoted\": \"\\\"last\\\": 2\",\n"
                          "    \"last\": 1.33\n"
                          "  },\n"
                          "  \"textures\": {}\n"
                          "}\n";

// A file whose "deep" member makes the text `levels` levels deep, the top level included.
std::string NestedFile(size_t levels)
{
    return "{\"deep\": " + std::string(levels - 1, '[') + std::string(levels - 1, ']') + ", \"properties\": {\"a\": 1}}";
}

} // namespace

TEST(JsonTextEdit, RemovingTheFirstMemberTakesTheCommaAfterIt)
{
    EXPECT_EQ(RemoveProperties(kFile, {"first"}), "{\n"
                                                  "  \"name\": \"a } \\\" \\\\ b\",\n"
                                                  "  \"properties\": {\n"
                                                  "    \"nested\": {\"inner\": [1, {\"deep\": \"} ]\"}]},\n"
                                                  "    \"quoted\": \"\\\"last\\\": 2\",\n"
                                                  "    \"last\": 1.33\n"
                                                  "  },\n"
                                                  "  \"textures\": {}\n"
                                                  "}\n");
}

// The removed value is an object holding an array, an object and a string with brackets in it.
TEST(JsonTextEdit, RemovingAMiddleMemberWithANestedValueTakesItWhole)
{
    EXPECT_EQ(RemoveProperties(kFile, {"nested"}), "{\n"
                                                   "  \"name\": \"a } \\\" \\\\ b\",\n"
                                                   "  \"properties\": {\n"
                                                   "    \"first\": [0.8, 0.9, 1.0],\n"
                                                   "    \"quoted\": \"\\\"last\\\": 2\",\n"
                                                   "    \"last\": 1.33\n"
                                                   "  },\n"
                                                   "  \"textures\": {}\n"
                                                   "}\n");
}

// The key's name inside a string value is text, not a member: only the member "last" goes.
TEST(JsonTextEdit, RemovingTheLastMemberTakesTheCommaBeforeItAndNotTheKeyInAString)
{
    EXPECT_EQ(RemoveProperties(kFile, {"last"}), "{\n"
                                                 "  \"name\": \"a } \\\" \\\\ b\",\n"
                                                 "  \"properties\": {\n"
                                                 "    \"first\": [0.8, 0.9, 1.0],\n"
                                                 "    \"nested\": {\"inner\": [1, {\"deep\": \"} ]\"}]},\n"
                                                 "    \"quoted\": \"\\\"last\\\": 2\"\n"
                                                 "  },\n"
                                                 "  \"textures\": {}\n"
                                                 "}\n");
}

TEST(JsonTextEdit, RemovingTheOnlyMemberLeavesAnEmptyObject)
{
    EXPECT_EQ(RemoveProperties("{\"properties\": {\"only\": 1}, \"name\": \"x\"}", {"only"}),
              "{\"properties\": {}, \"name\": \"x\"}");
}

TEST(JsonTextEdit, CrlfLineEndsStay)
{
    EXPECT_EQ(RemoveProperties("{\r\n  \"properties\": {\r\n    \"a\": 1,\r\n    \"b\": 2\r\n  }\r\n}\r\n", {"a"}),
              "{\r\n  \"properties\": {\r\n    \"b\": 2\r\n  }\r\n}\r\n");
}

TEST(JsonTextEdit, AByteOrderMarkStays)
{
    EXPECT_EQ(RemoveProperties("\xEF\xBB\xBF{\"properties\": {\"a\": 1, \"b\": 2}}", {"b"}),
              "\xEF\xBB\xBF{\"properties\": {\"a\": 1}}");
    EXPECT_EQ(SetProperty("\xEF\xBB\xBF{\"properties\": {\"a\": 1}}", "a", "2"),
              "\xEF\xBB\xBF{\"properties\": {\"a\": 2}}");
}

// The reader takes the last copy of a key written twice, so an edit in place could change a copy it
// does not take. An edit is refused when the edited object or an object on its path holds a key
// twice, and the refusal names that key and its object.
TEST(JsonTextEdit, AKeyWrittenTwiceWhereTheEditGoesIsRefusedWithItsName)
{
    const std::string inEdited = "{\"properties\": {\"a\": 1, \"b\": 2, \"a\": 3}}";
    const std::vector<JsonTextEditResult> edits{
        RemoveObjectMembers(inEdited, kProperties, std::vector<std::string>{"a"}),
        RemoveObjectMembers(inEdited, kProperties, std::vector<std::string>{"b"}),
        SetObjectMember(inEdited, kProperties, "a", "4"), SetObjectMember(inEdited, kProperties, "c", "4")};
    for (const JsonTextEditResult& result : edits)
    {
        EXPECT_EQ(result.Refusal, JsonTextRefusal::KeyWrittenTwice);
        EXPECT_EQ(result.ObjectPath, kProperties);
        EXPECT_EQ(result.Key, "a");
    }
    const JsonTextEditResult onThePath =
        SetObjectMember("{\"name\": 1, \"properties\": {\"a\": 1}, \"name\": 2}", kProperties, "a", "4");
    EXPECT_EQ(onThePath.Refusal, JsonTextRefusal::KeyWrittenTwice);
    EXPECT_TRUE(onThePath.ObjectPath.empty());
    EXPECT_EQ(onThePath.Key, "name");
}

// A key written twice in an object that the edit neither changes nor walks through stays as written.
TEST(JsonTextEdit, AKeyWrittenTwiceElsewhereIsLeftAlone)
{
    const std::string text = "{\"textures\": {\"t\": 1, \"t\": 2}, \"properties\": {\"a\": 1, \"b\": 2}}";
    EXPECT_EQ(SetProperty(text, "a", "3"), Replaced(text, "\"a\": 1", "\"a\": 3"));
    EXPECT_EQ(RemoveProperties(text, {"b"}), Replaced(text, ", \"b\": 2", ""));
}

TEST(JsonTextEdit, NothingToRemoveLeavesTheTextAsItIs)
{
    EXPECT_EQ(RemoveProperties(kFile, {"absent"}), kFile);
}

// Input the edit cannot read is refused whole, so the caller writes nothing.
TEST(JsonTextEdit, InputThatIsNotValidJsonIsRefused)
{
    EXPECT_EQ(RemoveProperties("<materialx/>", {"a"}), std::nullopt) << "a MaterialX source";
    EXPECT_EQ(RemoveProperties("{\"properties\": {\"a\": 1,}}", {"a"}), std::nullopt) << "a trailing comma";
    EXPECT_EQ(RemoveProperties("{\"properties\": {\"a\": 1}} trailing", {"a"}), std::nullopt) << "text after the root";
    EXPECT_EQ(RemoveProperties("{\"properties\": {\"a\": \"open}}", {"a"}), std::nullopt) << "an open string";
    EXPECT_EQ(RemoveProperties("{\"properties\": 3}", {"a"}), std::nullopt) << "not an object";
    EXPECT_EQ(RemoveProperties("{\"name\": 1}", {"a"}), std::nullopt) << "no properties";
    EXPECT_EQ(RemoveProperties("{\"properties\": {}, \"properties\": {\"a\": 1}}", {"a"}), std::nullopt)
        << "properties written twice";
    EXPECT_EQ(SetProperty("{\"properties\": {\"a\": 1,}}", "a", "2"), std::nullopt) << "a set: a trailing comma";
    EXPECT_EQ(RemoveObjectMembers("<materialx/>", kProperties, std::vector<std::string>{"a"}).Refusal,
              JsonTextRefusal::NotJson);
}

// Text that is not valid JSON is refused with the place of the error. Valid JSON whose top level is not
// an object is not told that its JSON is wrong.
TEST(JsonTextEdit, NotJsonNamesThePlaceOfTheError)
{
    const JsonTextEditResult broken = SetObjectMember("{\n  \"properties\": {\"a\": 1,}\n}\n", kProperties, "a", "2");
    EXPECT_EQ(broken.Refusal, JsonTextRefusal::NotJson);
    EXPECT_NE(DescribeRefusal(broken).find("the text is not valid JSON (parse error at line 2, column"),
              std::string::npos)
        << DescribeRefusal(broken);
    EXPECT_EQ(DescribeRefusal(RemoveObjectMembers("[1]", kProperties, std::vector<std::string>{"a"})),
              "the text does not hold an object at its top level");
}

// Text that is not valid JSON is told so, however many brackets it holds: only text that parses has a
// depth to refuse.
TEST(JsonTextEdit, TextThatIsNotJsonIsToldSoWhateverBracketsItHolds)
{
    const std::string brackets(300, '[');
    EXPECT_EQ(SetObjectMember("{\"properties\": {\"a\": 1}} // " + brackets, kProperties, "a", "2").Refusal,
              JsonTextRefusal::NotJson)
        << "a comment after valid JSON";
    EXPECT_EQ(RemoveObjectMembers("plain text " + brackets, kProperties, std::vector<std::string>{"a"}).Refusal,
              JsonTextRefusal::NotJson)
        << "plain text";
}

// Only the addressed object's own members go: not a key of the same name in a nested object or at the
// root. A key written with a JSON escape (\u0063 for "c") is the key it decodes to, as the reader of
// the line decodes it.
TEST(JsonTextEdit, OnlyTheAddressedObjectsOwnMembersGo)
{
    const std::string text = "{\"properties\": {\"a\": {\"b\": 1}, \"b\": 2, \"\\u0063\": 3}, \"b\": 4}";
    EXPECT_EQ(RemoveProperties(text, {"b"}), "{\"properties\": {\"a\": {\"b\": 1}, \"\\u0063\": 3}, \"b\": 4}");
    EXPECT_EQ(RemoveProperties(text, {"c"}), "{\"properties\": {\"a\": {\"b\": 1}, \"b\": 2}, \"b\": 4}");
}

TEST(JsonTextEdit, TabsLiteralsAndAnEmptyListOfNamesStay)
{
    const std::string text = "{\"properties\":\t{\"a\":\t-1.5e+3,\t\"b\": true,\t\"c\": null}}";
    EXPECT_EQ(RemoveProperties(text, {}), text);
    EXPECT_EQ(RemoveProperties(text, {"b"}), "{\"properties\":\t{\"a\":\t-1.5e+3,\t\"c\": null}}");
}

// For every set of names, the edit of a valid file gives a text that reads as the input without those
// members: it never refuses, keeps a named member or loses another one.
TEST(JsonTextEdit, AnyResultReadsAsTheInputWithoutTheNamedMembers)
{
    const std::vector<std::string> names{"first", "nested", "quoted", "last"};
    for (unsigned mask = 0; mask < (1u << names.size()); ++mask)
    {
        std::vector<std::string> removed;
        for (size_t index = 0; index < names.size(); ++index)
            if (mask & (1u << index))
                removed.push_back(names[index]);
        const std::optional<std::string> result = RemoveProperties(kFile, removed);
        ASSERT_TRUE(result.has_value()) << "a valid file was refused: mask " << mask;
        nlohmann::json expected = nlohmann::json::parse(kFile);
        for (const std::string& name : removed)
            expected["properties"].erase(name);
        EXPECT_EQ(nlohmann::json::parse(*result, nullptr, false), expected) << "names removed: mask " << mask;
    }
}

// A set replaces the value's text only, whatever it spans: the key, the comma and the lines around it
// stay. A key written with a JSON escape keeps its spelling.
TEST(JsonTextEdit, SetReplacesOnlyTheValuesText)
{
    EXPECT_EQ(SetProperty(kFile, "nested", "[0.5, 1]"),
              Replaced(kFile, "{\"inner\": [1, {\"deep\": \"} ]\"}]}", "[0.5, 1]"));
    const std::string lines = "{\n  \"properties\": {\n    \"a\": [\n      1,\n      2\n    ],\n    \"b\": 3\n  }\n}\n";
    EXPECT_EQ(SetProperty(lines, "a", "[1, 4]"), "{\n  \"properties\": {\n    \"a\": [1, 4],\n    \"b\": 3\n  }\n}\n");
    const std::string escaped = "{\"properties\": {\"" + std::string(1, '\\') + "u0063\": 3}}";
    EXPECT_EQ(SetProperty(escaped, "c", "5"), Replaced(escaped, ": 3", ": 5"));
}

// The object path reaches below the top level, for a set and a removal alike.
TEST(JsonTextEdit, AnEditReachesAnObjectBelowTheTopLevel)
{
    const std::string text = "{\"textures\": {\"albedo\": {\"guid\": \"g\", \"tiling\": 1}}, \"tiling\": 1}";
    const std::vector<std::string> albedo{"textures", "albedo"};
    EXPECT_EQ(TextOf(SetObjectMember(text, albedo, "tiling", "2")),
              "{\"textures\": {\"albedo\": {\"guid\": \"g\", \"tiling\": 2}}, \"tiling\": 1}");
    EXPECT_EQ(TextOf(RemoveObjectMembers(text, albedo, std::vector<std::string>{"tiling"})),
              "{\"textures\": {\"albedo\": {\"guid\": \"g\"}}, \"tiling\": 1}");
}

// A set into an object that the text does not hold inserts every missing object on the path.
TEST(JsonTextEdit, SetInsertsTheMissingObjectsOnThePath)
{
    EXPECT_EQ(TextOf(SetObjectMember("{\"a\": 1}", std::vector<std::string>{"textures", "albedo"}, "tiling", "2")),
              "{\"a\": 1, \"textures\": {\"albedo\": {\"tiling\": 2}}}");
}

// After one member on a line of its own, a new member takes a line of its own with that indent.
TEST(JsonTextEdit, InsertAfterTheFirstMemberTakesItsIndent)
{
    EXPECT_EQ(SetProperty("{\n  \"properties\": {\n    \"a\": 1\n  }\n}\n", "b", "2"),
              "{\n  \"properties\": {\n    \"a\": 1,\n    \"b\": 2\n  }\n}\n");
    EXPECT_EQ(SetProperty("{\"properties\": {\"a\": 1}}", "b", "2"), "{\"properties\": {\"a\": 1, \"b\": 2}}");
}

// After the last of several members, a new member copies the separator between the last two.
TEST(JsonTextEdit, InsertAfterTheLastMemberCopiesTheSeparatorBeforeIt)
{
    EXPECT_EQ(SetProperty(kFile, "added", "true"), Replaced(kFile, "1.33\n", "1.33,\n    \"added\": true\n"));
    EXPECT_EQ(SetProperty("{\"properties\": {\"a\": 1,  \"b\": 2}}", "c", "3"),
              "{\"properties\": {\"a\": 1,  \"b\": 2,  \"c\": 3}}");
}

// An empty object on one line takes the member on that line. An empty object that spans lines takes
// it on a line of its own, one indent step in from the closing brace.
TEST(JsonTextEdit, InsertIntoAnEmptyObject)
{
    EXPECT_EQ(SetProperty("{\"properties\": {}}", "a", "1"), "{\"properties\": {\"a\": 1}}");
    EXPECT_EQ(SetProperty("{\n    \"name\": \"x\",\n    \"properties\": {\n    }\n}\n", "a", "1"),
              "{\n    \"name\": \"x\",\n    \"properties\": {\n        \"a\": 1\n    }\n}\n");
}

// An object written on one line in a file written on lines takes a new member on that line, with one
// member or none.
TEST(JsonTextEdit, InsertIntoAnObjectWrittenOnOneLineStaysOnThatLine)
{
    const std::string text = "{\n    \"textures\": {\"albedo\": {\"guid\": \"g\"}},\n    \"properties\": {}\n}\n";
    EXPECT_EQ(TextOf(SetObjectMember(text, std::vector<std::string>{"textures", "albedo"}, "tiling", "2")),
              Replaced(text, "\"g\"}", "\"g\", \"tiling\": 2}"));
    EXPECT_EQ(SetProperty(text, "a", "1"), Replaced(text, "{}", "{\"a\": 1}"));
}

TEST(JsonTextEdit, InsertKeepsTabsAndCrlf)
{
    EXPECT_EQ(SetProperty("{\n\t\"properties\": {\n\t\t\"a\": 1\n\t}\n}\n", "b", "2"),
              "{\n\t\"properties\": {\n\t\t\"a\": 1,\n\t\t\"b\": 2\n\t}\n}\n");
    EXPECT_EQ(SetProperty("{\r\n  \"properties\": {\r\n    \"a\": 1\r\n  }\r\n}\r\n", "b", "2"),
              "{\r\n  \"properties\": {\r\n    \"a\": 1,\r\n    \"b\": 2\r\n  }\r\n}\r\n");
    EXPECT_EQ(SetProperty("{\r\n  \"name\": 1,\r\n  \"properties\": {\r\n  }\r\n}\r\n", "a", "1"),
              "{\r\n  \"name\": 1,\r\n  \"properties\": {\r\n    \"a\": 1\r\n  }\r\n}\r\n");
}

// A new member on a line of its own takes the line end of the object it goes into, not the first line's.
TEST(JsonTextEdit, InsertTakesTheLineEndOfItsObject)
{
    EXPECT_EQ(SetProperty("{\n  \"properties\": {\r\n    \"a\": 1\r\n  }\r\n}\r\n", "b", "2"),
              "{\n  \"properties\": {\r\n    \"a\": 1,\r\n    \"b\": 2\r\n  }\r\n}\r\n");
    EXPECT_EQ(SetProperty("{\n  \"name\": 1,\n  \"properties\": {\r\n  }\r\n}\r\n", "a", "1"),
              "{\n  \"name\": 1,\n  \"properties\": {\r\n    \"a\": 1\r\n  }\r\n}\r\n");
}

// A refusal names the step of the path that is missing or does not hold an object.
TEST(JsonTextEdit, ARefusalNamesTheStepThatIsMissingOrNotAnObject)
{
    const JsonTextEditResult missing = RemoveObjectMembers("{\"name\": 1}", kProperties, std::vector<std::string>{"a"});
    EXPECT_EQ(missing.Refusal, JsonTextRefusal::ObjectMissing);
    EXPECT_TRUE(missing.ObjectPath.empty());
    EXPECT_EQ(missing.Key, "properties");

    const JsonTextEditResult scalar =
        SetObjectMember("{\"textures\": {\"albedo\": 3}}", std::vector<std::string>{"textures", "albedo"}, "a", "1");
    EXPECT_EQ(scalar.Refusal, JsonTextRefusal::NotAnObject);
    EXPECT_EQ(scalar.ObjectPath, std::vector<std::string>{"textures"});
    EXPECT_EQ(scalar.Key, "albedo");
}

// A set whose text would not read as the input with the member set is refused: here the value text
// is not one JSON value.
TEST(JsonTextEdit, ASetThatWouldNotReadAsTheEditIsRefused)
{
    EXPECT_EQ(SetObjectMember("{\"properties\": {\"a\": 1}}", kProperties, "a", "1, \"b\": 2").Refusal,
              JsonTextRefusal::ResultDiffers);
    EXPECT_EQ(SetObjectMember("{\"properties\": {\"a\": 1}}", kProperties, "a", "NaN").Refusal,
              JsonTextRefusal::ResultDiffers);
}

// The clause names the key and its object, so that the caller's line can state the fix.
TEST(JsonTextEdit, DescribeRefusalNamesTheKeyAndItsObject)
{
    EXPECT_EQ(DescribeRefusal(SetObjectMember("{\"properties\": {\"a\": 1, \"a\": 2}}", kProperties, "a", "3")),
              "the key \"a\" is written twice in \"properties\"");
    EXPECT_EQ(DescribeRefusal(SetObjectMember("{\"a\": 1, \"a\": 2}", {}, "b", "3")),
              "the key \"a\" is written twice at the top level");
    EXPECT_EQ(DescribeRefusal(RemoveObjectMembers("{}", kProperties, std::vector<std::string>{"a"})),
              "there is no key \"properties\" at the top level");
    EXPECT_EQ(DescribeRefusal(SetObjectMember("{\"t\": {\"u\": 3}}", std::vector<std::string>{"t", "u"}, "a", "1")),
              "the key \"u\" in \"t\" does not hold an object");
    EXPECT_EQ(DescribeRefusal(SetObjectMember("{\"a\": 1}", {}, "a", "2")), "");
    const std::string longKey(1000, 'k');
    EXPECT_LT(DescribeRefusal(SetObjectMember("{\"" + longKey + "\": 1, \"" + longKey + "\": 2}", {}, "b", "3")).size(),
              200u);
}

// The check that a result reads as the edit recurses once per level. Text at the limit takes an edit;
// one level more is refused, and so is a value that would go past the limit.
TEST(JsonTextEdit, TextNestedToTheLimitTakesTheEdit)
{
    const std::string atLimit = NestedFile(kEditNestingLimit);
    EXPECT_EQ(SetProperty(atLimit, "a", "2"), Replaced(atLimit, "\"a\": 1", "\"a\": 2"));
    EXPECT_EQ(RemoveProperties(atLimit, {"a"}), Replaced(atLimit, "\"a\": 1", ""));

    const std::string pastLimit = NestedFile(kEditNestingLimit + 1);
    EXPECT_EQ(SetObjectMember(pastLimit, kProperties, "a", "2").Refusal, JsonTextRefusal::TooDeep);
    EXPECT_EQ(RemoveObjectMembers(pastLimit, kProperties, std::vector<std::string>{"a"}).Refusal,
              JsonTextRefusal::TooDeep);
    const std::string deepValue(kEditNestingLimit - 1, '[');
    EXPECT_EQ(SetObjectMember("{\"properties\": {}}", kProperties, "a", deepValue + std::string(deepValue.size(), ']'))
                  .Refusal,
              JsonTextRefusal::TooDeep);
}

// A member nested 100,000 deep that the edit does not touch: the edit is refused with the limit, and the
// process survives it.
TEST(JsonTextEdit, TextNestedDeeperThanTheLimitIsRefused)
{
    const std::string deep = NestedFile(100000);
    const JsonTextEditResult set = SetObjectMember(deep, kProperties, "a", "2");
    EXPECT_EQ(set.Refusal, JsonTextRefusal::TooDeep);
    EXPECT_EQ(DescribeRefusal(set), "the text nests objects and arrays more than 256 levels deep");
    EXPECT_EQ(RemoveObjectMembers(deep, kProperties, std::vector<std::string>{"a"}).Refusal, JsonTextRefusal::TooDeep);
}

// A bracket inside a string is text: it neither adds a level nor closes one.
TEST(JsonTextEdit, BracketsInAStringAreNotLevels)
{
    const size_t inner = kEditNestingLimit - 1;
    const std::string atLimit =
        "{\"deep\": " + std::string(inner, '[') + "\"[{\\\"\"" + std::string(inner, ']') + ", \"properties\": {\"a\": 1}}";
    EXPECT_EQ(SetProperty(atLimit, "a", "2"), Replaced(atLimit, "\"a\": 1", "\"a\": 2"));

    const size_t half = 200;
    const std::string hidden = "{\"deep\": " + std::string(half, '[') + "\"" + std::string(half, ']') + "\", " +
                               std::string(half, '[') + std::string(2 * half, ']') + ", \"properties\": {\"a\": 1}}";
    EXPECT_EQ(SetObjectMember(hidden, kProperties, "a", "2").Refusal, JsonTextRefusal::TooDeep);
}
