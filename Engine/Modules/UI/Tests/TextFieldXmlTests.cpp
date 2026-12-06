#include <gtest/gtest.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "Types/ParseNumber.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/UIElement.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/TextField.h"

using namespace GameEngine;
using namespace GameEngine::UIParsing;

namespace {

UIElement* FindById(UIElement* root, StringId id)
{
    return root ? root->FindById(id) : nullptr;
}

// The number at the end of the id of a float field's text input ("float-input-<N>").
std::optional<int64_t> InputIdNumber(const UIElement& field)
{
    constexpr std::string_view kPrefix = "float-input-";
    for (const auto& child : field.GetChildren())
    {
        if (!dynamic_cast<const TextInput*>(child.get()))
            continue;
        const std::string& id = child->GetId();
        if (!id.starts_with(kPrefix))
            return std::nullopt;
        return ParseInt(std::string_view(id).substr(kPrefix.size()));
    }
    return std::nullopt;
}

} // namespace

TEST(TextFieldXmlTests, TextFieldElementParsesToTextField)
{
    UIRegistration::RegisterBuiltInControls();

    const char* xml = R"(
<uielement id="root">
  <TextField id="field" value="Hello" />
</uielement>
)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE(root);

    UIElement* el = FindById(root.get(), "field"_sid);
    ASSERT_NE(el, nullptr);

    auto* tf = dynamic_cast<TextField*>(el);
    ASSERT_NE(tf, nullptr);
    EXPECT_EQ(tf->GetValue(), "Hello");
}

TEST(TextFieldXmlTests, InputTagAliasesToTextField)
{
    UIRegistration::RegisterBuiltInControls();

    const char* xml = R"(
<uielement id="root">
  <input id="legacy" value="42" />
</uielement>
)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE(root);

    UIElement* el = FindById(root.get(), "legacy"_sid);
    ASSERT_NE(el, nullptr);

    auto* tf = dynamic_cast<TextField*>(el);
    ASSERT_NE(tf, nullptr);
    EXPECT_EQ(tf->GetValue(), "42");
}

// Inspector layouts opt a free-text field into the value-field click behaviour
// declaratively, without a subclass.
TEST(TextFieldXmlTests, SelectAllOnMouseFocusAttributeOverridesTheDefault)
{
    UIRegistration::RegisterBuiltInControls();

    const char* xml = R"(
<uielement id="root">
  <TextField id="default" value="a" />
  <TextField id="optedIn" value="b" selectallonmousefocus="true" />
  <TextField id="optedOut" value="c" selectallonmousefocus="false" />
</uielement>
)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE(root);

    auto* byDefault = dynamic_cast<TextField*>(FindById(root.get(), "default"_sid));
    auto* optedIn = dynamic_cast<TextField*>(FindById(root.get(), "optedIn"_sid));
    auto* optedOut = dynamic_cast<TextField*>(FindById(root.get(), "optedOut"_sid));
    ASSERT_NE(byDefault, nullptr);
    ASSERT_NE(optedIn, nullptr);
    ASSERT_NE(optedOut, nullptr);

    EXPECT_FALSE(byDefault->SelectsAllOnMouseFocus());
    EXPECT_TRUE(optedIn->SelectsAllOnMouseFocus());
    EXPECT_FALSE(optedOut->SelectsAllOnMouseFocus());
}

TEST(TextFieldXmlTests, LowercaseTextfieldTagAlsoWorks)
{
    UIRegistration::RegisterBuiltInControls();

    const char* xml = R"(
<uielement id="root">
  <textfield id="lower" value="x" />
</uielement>
)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE(root);

    UIElement* el = FindById(root.get(), "lower"_sid);
    ASSERT_NE(el, nullptr);

    auto* tf = dynamic_cast<TextField*>(el);
    ASSERT_NE(tf, nullptr);
    EXPECT_EQ(tf->GetValue(), "x");
}

// A field from a layout and a field that the program builds number their text inputs from one counter. The layout's
// field is made in the engine library and the other in this program, so two counters would repeat a number.
TEST(TextFieldXmlTests, ALayoutFieldAndAProgramFieldNeverShareAnInputId)
{
    UIRegistration::RegisterBuiltInControls();

    FloatField builtBefore;
    std::unique_ptr<UIElement> layoutField;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(R"(<FloatField id="fromLayout" />)", layoutField));
    ASSERT_NE(dynamic_cast<FloatField*>(layoutField.get()), nullptr);
    FloatField builtAfter;

    const std::optional<int64_t> before = InputIdNumber(builtBefore);
    const std::optional<int64_t> fromLayout = InputIdNumber(*layoutField);
    const std::optional<int64_t> after = InputIdNumber(builtAfter);
    ASSERT_TRUE(before && fromLayout && after);
    EXPECT_LT(*before, *fromLayout);
    EXPECT_LT(*fromLayout, *after);
}
