"""Tests 04_files_organization: the loose_feature_file pattern over the folders in Fixtures/FeatureFolders/, and the function heads
that one_free_function_file counts over the fixtures in Fixtures/."""
import os
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
kGateFolder = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, kGateFolder)

import gate_common  # noqa: E402
import rule_files_organization  # noqa: E402

kFixtureRoot = os.path.join(kGateFolder, "Fixtures", "FeatureFolders")


def loose_files(folder):
    """Returns the files under one fixture folder that loose_feature_file counts, relative to the fixture root."""
    paths = []
    for directory, _, names in os.walk(os.path.join(kFixtureRoot, folder)):
        paths.extend(os.path.relpath(os.path.join(directory, name), kFixtureRoot).replace(os.sep, "/") for name in names)
    return loose_paths(paths)


def loose_paths(paths):
    """Returns the paths of a list that loose_feature_file counts."""
    return sorted(site.file for site in rule_files_organization.loose_feature_sites(sorted(paths)))


class FeatureFolderRuleTests(unittest.TestCase):
    def test_three_files_of_one_feature_in_a_flat_folder_count_three(self):
        self.assertEqual(loose_files("Flat"), ["Flat/ProjectPickerCard.h", "Flat/ProjectPickerImportView.h", "Flat/ProjectPickerModal.h"])

    def test_the_same_files_in_the_feature_folder_count_zero(self):
        self.assertEqual(loose_files("Foldered"), [])

    def test_files_that_share_one_word_of_five_letters_count_zero(self):
        self.assertEqual(loose_files("OneShortWord"), [])

    def test_a_straggler_beside_its_feature_folder_counts_one(self):
        self.assertEqual(loose_files("Straggler"), ["Straggler/ProjectPickerRecentList.h"])

    def test_trailing_owner_words_leave_the_feature(self):
        self.assertEqual(loose_paths(["P/SceneViewPanel.cpp", "P/SceneViewPanelMenus.cpp", "P/SceneViewQuad.cpp", "P/Other.cpp"]),
                         ["P/SceneViewPanel.cpp", "P/SceneViewPanelMenus.cpp", "P/SceneViewQuad.cpp"])

    def test_owner_words_alone_are_no_feature(self):
        self.assertEqual(loose_paths(["P/InspectorPanel.cpp", "P/InspectorPanelTabs.cpp", "P/InspectorPanelSearch.cpp", "P/Other.cpp"]), [])

    def test_two_files_of_a_feature_count_zero(self):
        self.assertEqual(loose_paths(["P/ProjectPickerCard.h", "P/ProjectPickerModal.h", "P/Other.h"]), [])

    def test_a_folder_named_for_the_feature_in_another_case_or_plural_counts_zero(self):
        self.assertEqual(loose_paths([f"P/{folder}/{feature}{kind}.h" for folder, feature in (("MARKUPS", "Markup"), ("Entities", "Entity"))
                                      for kind in ("Card", "Row", "List")] + ["P/MARKUPS/Toolbar.h", "P/Entities/Toolbar.h"]), [])

    def test_a_feature_that_holds_every_file_of_its_folder_counts_zero(self):
        self.assertEqual(loose_paths(["Network/SplineNetworkGraph.cpp", "Network/SplineNetworkJunction.cpp", "Network/SplineNetworkSolver.cpp"]), [])

    def test_the_longest_feature_names_the_folder(self):
        sites = rule_files_organization.loose_feature_sites(["P/Other.h", "P/SplineFenceCard.h", "P/SplineFenceList.h", "P/SplineFenceRow.h",
                                                             "P/SplineRecipe.h"])
        self.assertEqual([site.piece for site in sites], ["the folder P/SplineFence/"] * 3 + ["the folder P/Spline/"])

    def test_a_prefixed_sub_feature_inside_its_parent_folder_counts_zero(self):
        self.assertEqual(loose_paths(["Sky/SkySun/SkySunRow.h", "Sky/SkySun/SkySunPathCaptions.h", "Sky/SkySun/SkySunPathRows.h",
                                      "Sky/SkySun/SkySunPathSwitch.h"]), [])

    def test_a_prefixed_sub_feature_in_a_flat_folder_counts(self):
        self.assertEqual(loose_paths(["Sky/SkyDayCurveRow.h", "Sky/SkySunPathCaptions.h", "Sky/SkySunPathRows.h", "Sky/SkySunPathSwitch.h"]),
                         ["Sky/SkySunPathCaptions.h", "Sky/SkySunPathRows.h", "Sky/SkySunPathSwitch.h"])

    def test_a_feature_that_does_not_start_with_its_folder_name_counts(self):
        self.assertEqual(loose_paths(["Humanoid/HumanoidRig.h", "Humanoid/KHRHumanoidImporter.h", "Humanoid/KHRHumanoidShared.cpp",
                                      "Humanoid/KHRHumanoidShared.h"]),
                         ["Humanoid/KHRHumanoidImporter.h", "Humanoid/KHRHumanoidShared.cpp", "Humanoid/KHRHumanoidShared.h"])

    def test_a_feature_inside_a_plural_or_scope_root_folder_counts(self):
        self.assertEqual(len(loose_paths(["Assets/AssetBrowserCard.h", "Assets/AssetBrowserGrid.h", "Assets/AssetBrowserRow.h",
                                          "Assets/TextureImporter.h"])), 3)
        self.assertEqual(len(loose_paths(["M/Source/Other.cpp", "M/Source/SourceControlA.cpp", "M/Source/SourceControlB.cpp",
                                          "M/Source/SourceControlC.cpp"])), 3)


class FunctionHeadTests(unittest.TestCase):
    def test_a_free_function_whose_signature_wraps_counts_as_a_one_function_file(self):
        source = gate_common.load_source(os.path.join(kGateFolder, "Fixtures"), "wrapped_free_function.h")
        sites = [site for site in rule_files_organization.Rule([]).scan_file(source) if site.pattern == "one_free_function_file"]
        self.assertEqual([(site.line, site.piece) for site in sites], [(7, "the utility header of the module that owns SpawnPrefab, beside its kin")])


kFreeFunction = "bool IsFooActive()\n{\n    return true;\n}\n"


def scan_sources(texts):
    """Scans each text as a .cpp of its own in a scratch folder and returns the class 04 sites, finish() included, as (file, pattern)."""
    with tempfile.TemporaryDirectory() as root:
        rule = rule_files_organization.Rule([])
        sites = []
        for index, text in enumerate(texts):
            path = f"Class{index}.cpp"
            with open(os.path.join(root, path), "w", encoding="utf-8") as file:
                file.write(text)
            sites.extend(rule.scan_file(gate_common.load_source(root, path)))
        sites.extend(rule.finish())
    return [(site.file, site.pattern) for site in sites if site.pattern != "shared_helper_names"]


class ConstructorHeadTests(unittest.TestCase):
    def test_a_constructor_or_destructor_makes_a_cpp_its_class_s_file(self):
        members = {
            "constructor": "Foo::Foo(int value)\n{\n}\n",
            "destructor": "Foo::~Foo()\n{\n}\n",
            "nested class constructor": "Outer::Foo::Foo()\n{\n}\n",
            "template class constructor": "template <typename T>\nFoo<T>::Foo()\n{\n}\n",
            "noexcept constructor": "Foo::Foo(Foo&& other) noexcept\n{\n}\n",
            "constructor whose head wraps": "Foo::Foo(int first,\n         int second)\n{\n}\n",
            "constructor with an initializer list": "Foo::Foo(int value)\n    : m_Value(value)\n    , m_Count(0)\n{\n}\n",
        }
        for shape, member in members.items():
            with self.subTest(shape):
                self.assertEqual(scan_sources([kFreeFunction + member]), [])

    def test_an_initializer_list_is_not_a_free_function(self):
        constructor = "Foo::Foo(int value)\n    : Base(value)\n{\n}\n\nFoo::~Foo()\n{\n}\n"
        self.assertEqual(scan_sources([constructor, constructor.replace("Foo", "Bar")]), [])

    def test_a_body_on_the_last_initializer_line_ends_the_list(self):
        # Load after the constructor is seen in both files, so it is one duplicate; a list that runs on would take Load as its line.
        lists = {
            "empty body after a call": "    : Base(value) {}\n",
            "empty body after a brace initializer": "    : m_Value{0} {}\n",
            "body that opens after a brace initializer": "    : Base(value), m_Count{1} {\n}\n",
            "body with a space inside": "    : Base(value) { }\n",
        }
        for shape, initializers in lists.items():
            with self.subTest(shape):
                constructor = "Foo::Foo(int value)\n" + initializers + "\nbool Load()\n{\n    return true;\n}\n"
                self.assertEqual(scan_sources([constructor, constructor]), [("Class1.cpp", "duplicate_helper_bodies")])

    def test_a_brace_initializer_does_not_end_the_list(self):
        lists = {
            "empty brace initializer": "    : m_Count{}\n    , Base(value)\n{\n}\n",
            "brace initializer over two lines": "    : m_Table{\n          1, 2}\n    , Base(value)\n{\n}\n",
        }
        for shape, initializers in lists.items():
            with self.subTest(shape):
                constructor = "Foo::Foo(int value)\n" + initializers
                self.assertEqual(scan_sources([constructor, constructor.replace("Foo", "Bar")]), [])

    def test_a_constructor_inside_a_class_is_not_a_free_function(self):
        # Both files define the same constructor in a class of the same name. The head with three words is not read as a class, so
        # there the initializer list alone shows the constructor.
        impl = "namespace {0}\n{{\n{1}\n{{\n    explicit Impl(Pool& pool)\n        : m_Pool(pool)\n    {{\n    }}\n    Pool& m_Pool;\n}};\n}}\n"
        for head in ("struct Impl", "class ENGINE_API Impl final"):
            with self.subTest(head):
                self.assertEqual(scan_sources([impl.format("A", head), impl.format("B", head)]), [])

    def test_a_file_with_one_free_function_and_no_member_stays_a_one_function_file(self):
        # Trace::Trace(...); is a call to a function named for its namespace, not a constructor definition.
        calls = "bool IsFooActive()\n{\n    Trace::Trace(\"active\");\n    return true;\n}\n"
        self.assertEqual(scan_sources([kFreeFunction]), [("Class0.cpp", "one_free_function_file")])
        self.assertEqual(scan_sources([calls]), [("Class0.cpp", "one_free_function_file")])


class MemberHeadTests(unittest.TestCase):
    def test_a_const_member_makes_a_cpp_its_class_s_file(self):
        members = {
            "space before const": "bool Foo::IsActive() const\n{\n    return true;\n}\n",
            "tab before const": "bool Foo::IsActive()\tconst\n{\n    return true;\n}\n",
            "const noexcept and a body on the head line": "bool Foo::IsActive() const noexcept {\n    return true;\n}\n",
        }
        for shape, member in members.items():
            with self.subTest(shape):
                self.assertEqual(scan_sources([kFreeFunction + member]), [])

    def test_code_after_a_block_comment_on_the_same_line_is_read(self):
        member = "/* Reads the flag. */ bool Foo::IsActive()\n{\n    return true;\n}\n"
        self.assertEqual(scan_sources([kFreeFunction + member]), [])


def namespace_functions(text):
    """Returns the names that class 04 reads as namespace-scope functions in a text, in order."""
    _, functions, _, _ = rule_files_organization._analyze(list(gate_common.code_lines(text.split("\n"))))
    return [function[0] for function in functions]


class NextLineBraceClassTests(unittest.TestCase):
    def test_the_members_of_a_class_whose_brace_is_on_the_next_line_are_not_free_functions(self):
        # The free function after each class is still read, so a class that never closes is seen too.
        classes = {
            "class with a member function": "class Foo\n{\npublic:\n    bool IsActive() const\n    {\n        return true;\n    }\n};\n",
            "struct with a constructor": "struct Foo\n{\n    Foo(int value)\n    {\n    }\n};\n",
            "nested class": "class Outer\n{\n    struct Inner\n    {\n        void Run()\n        {\n        }\n    };\n\n    void Stop()\n    {\n    }\n};\n",
            "class after a template line": "template <typename T>\nclass Foo\n{\n    T Get() const\n    {\n        return T();\n    }\n};\n",
            "base list that wraps": "class Foo : public Bar,\n            public Baz\n{\n    void Run()\n    {\n    }\n};\n",
            "base list on the next line": "struct Foo\n    : public Bar\n{\n    void Run()\n    {\n    }\n};\n",
        }
        for shape, text in classes.items():
            with self.subTest(shape):
                self.assertEqual(namespace_functions(text + kFreeFunction), ["IsFooActive"])

    def test_a_class_head_that_does_not_reach_its_own_brace_hides_no_function(self):
        # Each text ends with a free function that must still be read: a head that is not closed by its own `{` or `;` must not
        # leave a class open over it.
        texts = {
            "two heads in #if branches before one brace": "#if X\nclass Foo : public A\n#else\nclass Foo : public B\n#endif\n{\n    int m;\n};\n" + kFreeFunction,
            "two heads in #if branches, the second with its brace": "#if X\nclass Foo : public A\n#else\nclass Foo : public B {\n#endif\n    int m;\n};\n" + kFreeFunction,
            "two heads in #if branches, a member function":"#if X\nclass Foo : public A\n#else\nclass Foo : public B\n#endif\n{\n    void Run()\n    {\n    }\n};\n" + kFreeFunction,
            "a head on the last line of a class": "class A\n{\n    void Run()\n    {\n    }\n    struct Foo\n};\n" + kFreeFunction,
            "a member declaration that closes its class": "class A\n{\n    struct Foo\n        m_Foo; };\n" + kFreeFunction,
            "a head on the last line of a namespace": "namespace N\n{\nclass Foo\n}\n" + kFreeFunction,
            "a head in a macro call over lines": "GE_REFLECT(\n    class Foo\n)\n" + kFreeFunction,
            "a head in a macro call over lines in a class": "class A\n{\n    GE_REFLECT(\n        class Foo\n    )\n};\n" + kFreeFunction,
            "a head in a macro call over lines, then a namespace": "GE_REFLECT(\n    class Foo\n)\nnamespace N\n{\n" + kFreeFunction + "}\n",
            "a head in a macro call over lines, then a class": "GE_REFLECT(\n    class Foo\n)\nclass Bar\n{\n    void Run()\n    {\n    }\n};\n" + kFreeFunction,
        }
        for shape, text in texts.items():
            with self.subTest(shape):
                self.assertEqual(namespace_functions(text), ["IsFooActive"])

    def test_a_struct_type_name_before_a_semicolon_opens_no_class(self):
        # `struct Foo` with a `;` before any `{` declares a variable, so the function after it is at namespace scope.
        self.assertEqual(namespace_functions("struct Foo\n    *g_Foo = nullptr;\n" + kFreeFunction), ["IsFooActive"])


class OperatorHeadTests(unittest.TestCase):
    def test_an_operator_defined_outside_its_class_makes_a_cpp_its_class_s_file(self):
        members = {
            "conversion": "Foo::operator bool() const\n{\n    return true;\n}\n",
            "conversion to a const reference": "Foo::operator const Bar&() const\n{\n    return m_Bar;\n}\n",
            "conversion of a class template": "template <typename T>\nWrapper<T>::operator bool() const\n{\n    return true;\n}\n",
            "conversion to a class template": "Foo::operator std::vector<int>() const noexcept\n{\n    return {};\n}\n",
            "inline templated conversion on one line": "template <typename T> inline Foo::operator T() const {\n    return {};\n}\n",
            "assignment": "Foo& Foo::operator=(const Foo& other)\n{\n    return *this;\n}\n",
            "compound assignment": "Vector3& Vector3::operator+=(const Vector3& other)\n{\n    return *this;\n}\n",
            "comparison of a nested class": "bool Outer::Inner::operator<(const Inner& other) const\n{\n    return true;\n}\n",
            "comparison with a space before the symbol": "bool Foo::operator ==(const Foo& other) const\n{\n    return true;\n}\n",
            "comparison whose head wraps": "bool Foo::operator==(const Foo& left,\n                     const Foo& right) const\n{\n    return true;\n}\n",
            "subscript": "Bar& Foo::operator[](size_t index)\n{\n    return m_Bars[index];\n}\n",
            "arrow": "Bar* Foo::operator->() const\n{\n    return m_Bar;\n}\n",
            "three-way comparison": "std::strong_ordering Foo::operator<=>(const Foo& other) const\n{\n    return m_Value <=> other.m_Value;\n}\n",
            "operator new": "void* Foo::operator new(std::size_t size)\n{\n    return Allocate(size);\n}\n",
            "operator delete[]": "void Foo::operator delete[](void* pointer)\n{\n    Free(pointer);\n}\n",
        }
        for shape, member in members.items():
            with self.subTest(shape):
                self.assertEqual(scan_sources([kFreeFunction + member]), [])

    def test_an_operator_is_not_read_as_a_free_function(self):
        # Each text ends with a free function that must still be read, and the type of a conversion operator must not be read as a name.
        texts = {
            "conversion": "Foo::operator bool() const\n{\n    return true;\n}\n",
            "conversion with two spaces before its type": "Foo::operator  bool() const\n{\n    return true;\n}\n",
            "templated conversion": "template <typename T>\nFoo::operator T() const\n{\n    return {};\n}\n",
            "conversion with no class read": "    explicit operator bool() const\n    {\n        return true;\n    }\n",
            "conversion declared with no class read": "    explicit operator bool() const;\n",
            "free comparison": "bool operator==(const A& left, const B& right)\n{\n    return true;\n}\n",
            "free operator new": "void* operator new(std::size_t size)\n{\n    return nullptr;\n}\n",
        }
        for shape, text in texts.items():
            with self.subTest(shape):
                self.assertEqual(namespace_functions(text + kFreeFunction), ["IsFooActive"])

    def test_a_name_that_only_holds_the_word_operator_reads_as_any_name(self):
        # The line holds the letters `operator`, so the operator head reads it; `Cooperator` is a type, not the word.
        text = "Cooperator MakeCooperator()\n{\n    return {};\n}\n"
        self.assertEqual(namespace_functions(text + kFreeFunction), ["MakeCooperator", "IsFooActive"])

    def test_a_free_operator_beside_one_free_function_leaves_a_one_function_file(self):
        # A free operator is neither a member nor a second helper function.
        free_operator = "bool operator==(const A& left, const B& right)\n{\n    return true;\n}\n"
        self.assertEqual(scan_sources([kFreeFunction + free_operator]), [("Class0.cpp", "one_free_function_file")])


if __name__ == "__main__":
    unittest.main()
