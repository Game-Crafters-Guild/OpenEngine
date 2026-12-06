#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <memory>
#include <vector>
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/UIElement.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/Controls/Accordion.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextArea.h"
#include "UI/Controls/TextField.h"
#include "UI/Internal/AttributeAccess.h"

using namespace GameEngine;
using namespace GameEngine::UIParsing;

TEST(XMLParserTests, ParsesSimpleTreeWithIdAndClass) {
    const std::string xml = R"(<?xml version="1.0"?>
<UI id="root" class="btn">
    <Panel id="p1"/>
</UI>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);
    EXPECT_EQ(UIAttributeAccess::GetDebugTypeName(*root), "UI");
    EXPECT_EQ(root->GetId(), "root");
    EXPECT_TRUE(root->HasClass("btn"));
    ASSERT_EQ(root->GetChildren().size(), 1u);
    EXPECT_EQ(UIAttributeAccess::GetDebugTypeName(*root->GetChildren()[0]), "Panel");
    EXPECT_EQ(root->GetChildren()[0]->GetId(), "p1");
}

TEST(XMLParserTests, NameAttributeAliasesToId) {
    const std::string xml = R"(<UIElement name="alias-id" />)";
    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);
    EXPECT_EQ(root->GetId(), "alias-id");
}

TEST(XMLParserTests, LabelInnerTextAndTextAttributeBothWork) {
    UIRegistration::RegisterBuiltInControls();

    const std::string xml = R"(<UIElement>
        <label id="a">Hello</label>
        <label id="b" text="World"/>
    </UIElement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);
    ASSERT_EQ(root->GetChildren().size(), 2u);

    auto* a = dynamic_cast<Label*>(root->GetChildren()[0].get());
    auto* b = dynamic_cast<Label*>(root->GetChildren()[1].get());
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_EQ(a->GetText(), "Hello");
    EXPECT_EQ(b->GetText(), "World");
}

// A layout keeps an element's inner text without the XML blanks around it: space, tab, line feed and carriage
// return. A vertical tab or a form feed is not an XML blank, so it stays in the text.
TEST(XMLParserTests, LayoutInnerTextLosesOnlyTheXmlBlanksAroundIt)
{
    UIRegistration::RegisterBuiltInControls();

    const std::string xml = "<UIElement>\n"
                            "  <label id=\"blanks\">\n\t Hello world \t\n  </label>\n"
                            "  <label id=\"controls\"> \v Hello \f\n</label>\n"
                            "</UIElement>\n";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    auto* blanks = dynamic_cast<Label*>(root->FindById("blanks"_sid));
    auto* controls = dynamic_cast<Label*>(root->FindById("controls"_sid));
    ASSERT_NE(blanks, nullptr);
    ASSERT_NE(controls, nullptr);
    EXPECT_EQ(blanks->GetText(), "Hello world");
    EXPECT_EQ(controls->GetText(), "\v Hello \f");
}


TEST(XMLParserTests, TextAreaReadonlyAndTextInputResolveFromMarkup)
{
    // Both entries reach a document only through the built-in tag set, and both fail QUIETLY
    // if they go missing: an unbound `readonly` is dropped by ApplyAttributes and an
    // unregistered <textinput> falls back to a bare UIElement. So the document path is what
    // has to assert them, not the presence of a registration call.
    UIRegistration::RegisterBuiltInControls();

    const std::string xml = R"(<UIElement>
        <textarea id="ro" readonly="true" value="locked"/>
        <textarea id="rw" value="editable"/>
        <textinput id="ti"/>
    </UIElement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);

    auto* readOnly = dynamic_cast<TextArea*>(root->FindById("ro"_sid));
    ASSERT_NE(readOnly, nullptr);
    EXPECT_TRUE(readOnly->IsReadOnly());

    // The negative control: without it, a SetReadOnly bound to the wrong default would pass
    // the arm above for the wrong reason.
    auto* writable = dynamic_cast<TextArea*>(root->FindById("rw"_sid));
    ASSERT_NE(writable, nullptr);
    EXPECT_FALSE(writable->IsReadOnly());

    EXPECT_NE(dynamic_cast<TextInput*>(root->FindById("ti"_sid)), nullptr);
}

TEST(XMLParserTests, UnknownTagFallsBackToUIElementWithOriginalName)
{
    const std::string xml = R"(<bogus id='x' class='c' />)";
    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);
    EXPECT_EQ(UIAttributeAccess::GetDebugTypeName(*root), "bogus");
    EXPECT_EQ(root->GetId(), "x");
    EXPECT_TRUE(root->HasClass("c"));
}

TEST(XMLParserTests, UMLElementBaseTagIsRegistered)
{
    UIRegistration::RegisterBuiltInControls();
    const std::string xml = R"(<uielement id='root'><label id='l' text='ok'/></uielement>)";
    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);
    EXPECT_EQ(UIAttributeAccess::GetDebugTypeName(*root), "uielement");
    ASSERT_EQ(root->GetChildren().size(), 1u);
    auto* lbl = dynamic_cast<Label*>(root->GetChildren()[0].get());
    ASSERT_NE(lbl, nullptr);
    EXPECT_EQ(lbl->GetText(), "ok");
}

TEST(XMLParserTests, AccordionModeParsesFromAttribute)
{
    UIRegistration::RegisterBuiltInControls();
    const std::string xml = R"(<UIElement>
        <Accordion id="acc" mode="exclusive" />
    </UIElement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);

    UIElement* el = root->FindById("acc"_sid);
    ASSERT_NE(el, nullptr);
    auto* acc = dynamic_cast<Accordion*>(el);
    ASSERT_NE(acc, nullptr);
    EXPECT_EQ(acc->GetMode(), Accordion::Mode::Exclusive);
}

TEST(XMLParserTests, DropdownModeParsesFromAttribute)
{
    UIRegistration::RegisterBuiltInControls();
    const std::string xml = R"(<UIElement>
        <Dropdown id="dd" mode="os" />
    </UIElement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);

    UIElement* el = root->FindById("dd"_sid);
    ASSERT_NE(el, nullptr);
    auto* dd = dynamic_cast<Dropdown*>(el);
    ASSERT_NE(dd, nullptr);
    EXPECT_EQ(dd->GetMode(), Dropdown::Mode::Native);
}

// Each option of the options attribute is its comma field without the spaces around it.
TEST(XMLParserTests, DropdownOptionsAttributeTrimsEachOption)
{
    UIRegistration::RegisterBuiltInControls();
    const std::string xml = R"(<UIElement>
        <Dropdown id="dd" options="  Low ,  Medium , High  " />
    </UIElement>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    auto* dd = dynamic_cast<Dropdown*>(root->FindById("dd"_sid));
    ASSERT_NE(dd, nullptr);

    const std::vector<std::string> expected = {"Low", "Medium", "High"};
    for (size_t index = 0; index < expected.size(); ++index)
    {
        dd->SetSelectedIndex(static_cast<int>(index));
        EXPECT_EQ(dd->GetSelectedLabel(), expected[index]);
    }
}


TEST(XMLParserTests, FindByIdUsesCanonicalId)
{
    const std::string xml = R"(<UI id="root">
        <Panel name="childA" />
        <Panel id="x" name="alias" />
    </UI>)";

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);

    UIElement* byNameOnly = root->FindById("childA"_sid);
    ASSERT_NE(byNameOnly, nullptr);
    EXPECT_EQ(UIAttributeAccess::GetDebugTypeName(*byNameOnly), "Panel");
    EXPECT_EQ(byNameOnly->GetId(), "childA");

    // When both id and name are provided, id remains canonical (name is ignored).
    UIElement* byAlias = root->FindById("alias"_sid);
    EXPECT_EQ(byAlias, nullptr);

    UIElement* byId = root->FindById("x"_sid);
    ASSERT_NE(byId, nullptr);
    EXPECT_EQ(UIAttributeAccess::GetDebugTypeName(*byId), "Panel");
    EXPECT_EQ(byId->GetId(), "x");
}

// Parses the layout the given number of times and returns the log messages that name its file.
static std::vector<std::string> LogMessagesWhileParsing(const std::string& xml, const std::string& file, int loads)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto messages = std::make_shared<std::vector<std::string>>();
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [messages](const Logger::LogMessage& msg) { messages->emplace_back(msg.Message.c_str()); });
    Logger::Log::AddSink(std::move(sink));

    for (int load = 0; load < loads; ++load)
    {
        std::unique_ptr<UIElement> root;
        EXPECT_TRUE(XMLParser::ParseLayoutFromString(xml, root, file));
    }
    Logger::Log::Flush();
    sinkPtr->UnregisterCallback(callbackId);

    std::vector<std::string> naming;
    std::copy_if(messages->begin(), messages->end(), std::back_inserter(naming),
                 [&file](const std::string& m) { return m.find(file) != std::string::npos; });
    return naming;
}

// A name no handler takes reaches nothing: the loader names the file, the line, the element and
// the attribute, once for each, however often the layout loads.
TEST(XMLParserTests, UnknownAttributeIsReportedOnceWithFileLineElementAndName)
{
    const std::string xml = "<UIElement id=\"root\">\n"
                            "  <Label id=\"caption\" class=\"row\" text=\"Name\" disabled=\"true\"/>\n"
                            "</UIElement>\n";
    const std::vector<std::string> reports = LogMessagesWhileParsing(xml, "UnknownAttributeProbe.uxml", 2);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_NE(reports[0].find("'disabled'"), std::string::npos) << reports[0];
    EXPECT_NE(reports[0].find("<label>"), std::string::npos) << reports[0];
    EXPECT_NE(reports[0].find("line 2"), std::string::npos) << reports[0];
}

// Stylesheets read data- names and dir through attribute selectors, so the loader keeps them on
// the element and does not report them.
TEST(XMLParserTests, DataAndDirAttributesAreNotReportedUnknown)
{
    const std::string xml = "<UIElement id=\"root\">\n"
                            "  <Label id=\"tab\" data-role=\"assets\" dir=\"rtl\" disabled=\"true\"/>\n"
                            "</UIElement>\n";
    const std::vector<std::string> reports = LogMessagesWhileParsing(xml, "SelectorAttributeProbe.uxml", 1);
    ASSERT_EQ(reports.size(), 1u);
    EXPECT_NE(reports[0].find("'disabled'"), std::string::npos) << reports[0];

    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root, "SelectorAttributeProbe.uxml"));
    UIElement* tab = root->FindById("tab"_sid);
    ASSERT_NE(tab, nullptr);
    const std::string* role = UIAttributeAccess::FindAuthoredAttribute(*tab, "data-role");
    ASSERT_NE(role, nullptr);
    EXPECT_EQ(*role, "assets");
}

// The report comes when a template is instantiated, so each template node keeps its file and the
// line of its start tag.
TEST(XMLParserTests, TemplateNodeKeepsItsFileAndLine)
{
    const std::string xml = "<UIElement>\n  <Label/>\n\n  <Label/>\n</UIElement>\n";
    std::unique_ptr<UITemplateNode> root;
    ASSERT_TRUE(XMLParser::ParseLayoutTemplateFromString(xml, root, "TemplateLines.uxml"));
    ASSERT_EQ(root->Children.size(), 2u);
    EXPECT_EQ(root->Children[1]->SourceLine, 4);
    EXPECT_EQ(root->Children[1]->SourceFileName(), "TemplateLines.uxml");
}

// A layout splits the class attribute at spaces and keeps no empty class.
TEST(XMLParserTests, LayoutClassAttributeSplitsAtSpaces)
{
    const std::string xml = "<UIElement class=\" a  b \"/>";
    std::unique_ptr<UIElement> root;
    ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
    ASSERT_TRUE((bool)root);
    EXPECT_EQ(root->GetClasses(), (std::vector<std::string>{"a", "b"}));
}

// A template splits the class attribute at runs of white space and keeps no empty class.
TEST(XMLParserTests, TemplateClassAttributeSplitsAtRunsOfWhiteSpace)
{
    const std::string xml = "<UIElement class=\"  a\tb\n  c \"/>";
    std::unique_ptr<UITemplateNode> root;
    ASSERT_TRUE(XMLParser::ParseLayoutTemplateFromString(xml, root));
    EXPECT_EQ(root->Classes, (std::vector<std::string>{"a", "b", "c"}));
}

// A template keeps an element's inner text as its text attribute, without the spaces and line breaks around it.
TEST(XMLParserTests, TemplateInnerTextLosesTheSpaceAroundIt)
{
    const std::string xml = "<UIElement>\n  <Label>\n    Hello world \t\n  </Label>\n</UIElement>\n";
    std::unique_ptr<UITemplateNode> root;
    ASSERT_TRUE(XMLParser::ParseLayoutTemplateFromString(xml, root));
    ASSERT_EQ(root->Children.size(), 1u);
    const std::string* text = root->Children[0]->FindAttribute("text");
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(*text, "Hello world");
}
