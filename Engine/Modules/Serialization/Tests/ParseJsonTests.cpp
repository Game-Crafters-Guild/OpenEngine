// Serialization's ParseJson: text that is not JSON is refused with the place and the reason, and the
// reason quotes the file's text bounded, so that it fits on one log line.

#include "Serialization/JsonRead.h"

#include <gtest/gtest.h>

#include <string>

using GameEngine::Serialization::ParseJson;

namespace
{

// The most bytes that the parse error of each text below takes. A larger line or column, or an excerpt
// with escapes, makes a longer error.
constexpr size_t kMostTestErrorBytes = 300u;

// The error of `text`, which is not JSON.
std::string ErrorOf(const std::string& text)
{
    nlohmann::json document;
    std::string error;
    EXPECT_FALSE(ParseJson(text, document, error));
    return error;
}

} // namespace

// The parse quotes the key it last read, and an unterminated key runs to the end of the text.
TEST(ParseJson, AnUnterminatedKeyIsQuotedBounded)
{
    const std::string error = ErrorOf("{\"" + std::string(100000, 'k'));
    EXPECT_LT(error.size(), kMostTestErrorBytes) << error.substr(0, kMostTestErrorBytes);
    EXPECT_TRUE(error.starts_with("parse error at line 1, column 100003: ")) << error.substr(0, kMostTestErrorBytes);
    EXPECT_TRUE(error.ends_with("kkk\" (100001 bytes); expected string literal")) << error.substr(0, kMostTestErrorBytes);
}

// The parser's last token of an invalid literal starts at the string before it. The excerpt ends at
// the literal.
TEST(ParseJson, AnInvalidLiteralAfterALongStringIsQuoted)
{
    const std::string error = ErrorOf("[\"" + std::string(100000, 's') + "\", tru]");
    EXPECT_LT(error.size(), kMostTestErrorBytes) << error.substr(0, kMostTestErrorBytes);
    EXPECT_TRUE(error.ends_with("sss\\\", tru]\" (100008 bytes)")) << error.substr(0, kMostTestErrorBytes);
}

// A bad escape late in a long string is in the excerpt.
TEST(ParseJson, ABadEscapeLateInALongStringIsQuoted)
{
    const std::string error = ErrorOf("\"" + std::string(1000, 'a') + "\\x\"");
    EXPECT_LT(error.size(), kMostTestErrorBytes) << error.substr(0, kMostTestErrorBytes);
    EXPECT_TRUE(error.ends_with("aaa\\\\x\" (1003 bytes)")) << error.substr(0, kMostTestErrorBytes);
}

// A token of at most 64 bytes is quoted whole, also when the parse fails at the first byte.
TEST(ParseJson, AShortTokenIsQuotedWhole)
{
    EXPECT_TRUE(ErrorOf("x").ends_with("; last read: \"x\"")) << ErrorOf("x");
    const std::string atTheLimit = ErrorOf("\"" + std::string(61, 'a') + "\\x\"");
    EXPECT_TRUE(atTheLimit.ends_with("; last read: \"\\\"" + std::string(61, 'a') + "\\\\x\"")) << atTheLimit;
}

// A number too large for a double is quoted bounded, after the place where it ends.
TEST(ParseJson, ANumberThatOverflowsIsQuotedBoundedWithItsPlace)
{
    const std::string error = ErrorOf("{\n  \"b\": 2,\n  \"a\": 1" + std::string(100000, '0') + "\n}");
    EXPECT_LT(error.size(), kMostTestErrorBytes) << error.substr(0, kMostTestErrorBytes);
    EXPECT_TRUE(error.starts_with("parse error at line 3, column 100008: number overflow parsing \"1000"))
        << error.substr(0, kMostTestErrorBytes);
    EXPECT_TRUE(error.ends_with("... (100001 bytes)")) << error.substr(0, kMostTestErrorBytes);
}

// A comment is refused, or it is ignored and the place of a fault after it still counts its lines.
TEST(ParseJson, ACommentIsIgnoredOnlyOnRequest)
{
    using GameEngine::Serialization::JsonComments;
    nlohmann::json document;
    std::string error;
    EXPECT_FALSE(ParseJson("// a\n{ \"a\": 1 }", document, error));
    EXPECT_TRUE(ParseJson("// a\n{ \"a\": 1 }", document, error, JsonComments::Ignored)) << error;
    EXPECT_EQ(document, nlohmann::json({{"a", 1}}));
    EXPECT_FALSE(ParseJson("/* a\n b */\n{ \"a\": }", document, error, JsonComments::Ignored));
    EXPECT_TRUE(error.starts_with("parse error at line 3, column 8: ")) << error;
}
