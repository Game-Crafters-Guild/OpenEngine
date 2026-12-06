"""Class 04, files and organization: one-function files, files named for a function, free-function headers beside a hub, and helpers
copied into another file with the same name and body.

The counts are a structural approximation: a class is a struct or class definition line, a free function is a function head (on
one line or over several) that is not Class::Method. The head match does not track scope, so a call statement in a function body
can also match. Helper names shared by several files are reported, not gated: a shared name is often a different function. Tiny
struct files, files over 1500 lines and headers with many classes are listed by the inventory but not gated.

A loose feature file (loose_feature_file) is a file of a feature that sits in a flat folder, not in the folder named for the
feature. The scope is Apps/Editor/Source, Apps/Editor/Include and the Source and Include folders of Engine/Modules. A feature is a
leading run of PascalCase words of the file name, without the trailing owner words of kOwnerWords; it has at least two words, or
one word of at least six letters. A file counts when two other files of its folder start with its feature (the longest such
feature names the file's folder), or when its folder has a subfolder named for the feature. A feature that a folder name on the
path starts with (case and a plural ending aside) is the folder's own and counts nothing, and so is a feature that every file of
its folder starts with, and a feature that starts with the name of its own folder when that name is a singular feature (not
Source, Include or a plural such as Assets). Examples:
ProjectPickerModal.h, ProjectPickerCard.h and ProjectPickerImportView.h in Panels/ count three (ProjectPicker);
SceneViewPanel.cpp, SceneViewPanelMenus.cpp and SceneViewPanelQuad.cpp count three (SceneView); ProjectPickerRecentList.h beside
Panels/ProjectPicker/ counts one; KHRHumanoidImporter.h, KHRHumanoidShared.h and KHRHumanoidShared.cpp among other files in
Humanoid/ count three (KHRHumanoid does not start with Humanoid). Non-examples: SceneOutline.h, SceneSaver.h and SceneTabs.h
count zero (Scene is one word of five letters); PhysicsBody.cpp, PhysicsWorld.cpp and PhysicsQuery.cpp in
Engine/Modules/Physics/Source/ count zero (the module folder is the feature's folder); SplineNetworkGraph.cpp,
SplineNetworkJunction.cpp and SplineNetworkSolver.cpp alone in Network/ count zero (every file of the folder starts with
SplineNetwork); SkySunPathRows.h, SkySunPathSwitch.h and SkySunPathCaptions.h in Sky/SkySun/ count zero (SkySunPath starts with
SkySun).
"""
import os
import re
from collections import defaultdict

from gate_common import Site

CLASS_ID = "04_files_organization"
PATTERNS = ["one_free_function_file", "named_for_a_function", "free_functions_beside_hub", "duplicate_helper_bodies", "loose_feature_file"]
# Counted and printed, never a failure.
REPORTED = ["shared_helper_names"]

kClassDefinition = re.compile(r"^\s*(?:template\s*<[^>]*>\s*)?(?:class|struct)\s+(?:alignas\s*\([^)]*\)\s*)?(?:\w+\s+)?(\w+)\s*(?::[^;{]*)?\{?\s*$|^\s*(?:class|struct)\s+(\w+)\s*(?::[^;{]*)?\{")
kEnumDefinition = re.compile(r"^\s*enum\s+(?:class\s+)?(\w+)")
# After the `)` each optional part takes the whitespace before it and the ending takes the whitespace after it, so a run of spaces
# before a line end the head cannot take (a macro's `\`, a `= delete;`) is split one way only. With a bare `\s*` between each pair
# of optional parts, the matcher would try every split of the run among them before it fails.
kFunctionHeadStart = r"^\s*(?:\[\[nodiscard\]\]\s*)?(?:template\s*<[^>]*>\s*)?(?:static\s+|inline\s+|constexpr\s+|extern\s+|virtual\s+|explicit\s+)*"
kFunctionHeadEnd = r"\s*\(([^;{]*)\)(?:\s*const)?(?:\s*noexcept(?:\([^)]*\))?)?(?:\s*override)?(?:\s*->\s*[\w:<>]+)?\s*(?:(?P<ending>\{|;)\s*)?$"
kFunctionHead = re.compile(kFunctionHeadStart + r"(?:[\w:<>,\s\*&]+?)\s+(?P<name>[\w:~]+)" + kFunctionHeadEnd)
# The same head with an operator's name through its symbol (`Foo::operator==`, `operator<<`, `Foo::operator new[]`); `operator()`
# reads its `()` as its parameters. The return type refuses the word `operator`, so a conversion operator's type is never a name.
# The refusal runs at each character of the return type, so `_function_head` tries this head only on a line that holds the word.
kOperatorFunctionHead = re.compile(kFunctionHeadStart + r"(?:(?!\boperator\b)[\w:<>,\s\*&])+?\s+(?P<name>(?:\w+::)*operator(?:\s*(?:\[\]|[-+*/%^&|~!=<>,]+)|\s+(?:new|delete)(?:\s*\[\])?)|[\w:~]+)" + kFunctionHeadEnd)
# A constructor or destructor head has no return type: Foo::Foo(, Outer::Foo::~Foo(, Foo<T>::Foo(.
kConstructorHead = re.compile(r"^\s*(?P<name>(?:\w+::)*(?P<owner>\w+)(?:<[^>]*>)?::~?(?P=owner))\s*\(([^;{]*)\)\s*(?:noexcept(?:\([^)]*\))?)?\s*(?P<ending>\{|;)?\s*$")
# A conversion operator's head has no return type either: Foo::operator bool(, Foo<T>::operator const T&(.
# The words of the type it converts to are taken one at a time with the whitespace between them, so a run of spaces has one split.
kConversionHead = re.compile(r"^\s*(?:template\s*<[^>]*>\s*)?(?:inline\s+)?(?P<name>(?:\w+(?:<[^>]*>)?::)*operator)\s+[\w:<>\*&]+(?:\s+[\w:<>\*&]+)*\s*\(\s*\)(?:\s*const)?(?:\s*noexcept(?:\([^)]*\))?)?\s*(?:(?P<ending>\{|;)\s*)?$")
# An initializer line that ends with the body after its last initializer: `: Base(value) {}`, `: m_Value{0} {`, `: Base(value) { }`.
# A `{` after anything else opens a brace initializer (`, m_Count{}`, `: m_Table{`) or a lambda (`[this] {`), not the body.
kBodyAfterInitializer = re.compile(r"[)}]\s*\{\s*\}?\s*$")
kControlWords = {"if", "for", "while", "switch", "return", "else", "do", "catch", "sizeof", "static_assert", "alignas", "decltype", "define", "namespace", "using", "typedef", "delete", "new", "throw", "co_return"}
kVerbName = re.compile(r"^(Compute|Build|Resolve|Apply|Collect|Make|Create|Get|Set|Find|Load|Save|Parse|Format|Write|Read|Convert|Draw|Emit|Pick|Place|Snap|Rename|Replace|Restore|Register|Scan|Sync|Update|Validate|Derive|Project|Extract|Merge|Split|Fit|Clamp|Pack|Unpack|Encode|Decode|Hash|Measure|Refresh|Run|Launch|Open|Close|Query|Sample|Seed|Spawn|Tick|Step|Walk|Trim|Strip|Ensure|Attach|Detach|Mount|Patch|Record|Capture|Tokenize|Classify|Quantize|Layout|Describe|Prepare|Install|Bind|Resize|Flush|Reset|Clear|Begin|End|Insert|Remove|Append|Try|Is|Has|Can|Should|Select|Choose|Compare|Count|Copy|Move|Fill|Generate|Dump|Print|Report|Warm|Prewarm|Schedule|Dispatch|Submit|Upload|Download|Fetch|Serialize|Deserialize|Export|Import|Compile|Link|Stage|Promote|Adopt|Inherit|Heal|Detect|Surface)[A-Z]")
kOwnerSuffix = re.compile(r"(Service|System|Controller|Manager|Panel|Inspector|Registry|Cache|Builder|Loader|Writer|Reader|Handler|Tracker|Provider|Tests?|Model|View|State|Policy|Queue|Pool|Ring|Context|Collector|Gate|Runner|Surfacer|Launcher|Watchdog|Bridge|Session|Store|Table|Map|Set|Query|Command|Dialog|Rules?|Spec|Desc|Info|Options|Settings|Plan|Ops)$")
kHubFolders = {"Apps/Editor/Source", "Apps/Editor/Include", "Engine/Include/Engine", "Engine/Source/Engine", "Engine/Include/Core", "Engine/Source/Core", "Engine/Include/Engine/Rendering", "Engine/Source/Engine/Rendering"}
kSourceSuffix = re.compile(r"\.(cpp|h|hpp|mm|inl)$")
kFeatureScope = re.compile(r"^(Apps/Editor/(Source|Include)/|Engine/Modules/[^/]+/(Source|Include)/)")
kPascalWord = re.compile(r"[A-Z]+(?![a-z])|[A-Z][a-z0-9]*|[a-z0-9]+")
# Words that name the kind of a file, not its feature: SceneViewPanel belongs to the feature SceneView.
kOwnerWords = {"Panel", "Inspector", "Modal", "Tests"}
kMinFeatureFiles = 3
kMinOneWordLetters = 6
kScopeRootNames = {"Source", "Include"}
kFeatureFolderPiece = "the folder "
# Names every subsystem defines for itself; two files defining one of them is not a duplicate helper.
kCommonNames = {"main", "WinMain", "DllMain", "operator", "Register", "Initialize", "Shutdown", "Update", "Create", "Destroy", "Get", "Set", "Describe", "Tick", "Reset", "Clear", "Apply", "Render", "Draw", "Build", "Load", "Save", "Begin", "End", "Run", "Stop", "Start", "Add", "Remove", "Find", "Compile", "Flush", "Resize", "Poll"}


def _function_head(code_lines, index):
    """Returns the function, constructor or conversion operator head match for the head that starts at code_lines[index] and the index of the head's
    last line. A head whose parentheses do not close on its first line continues on the next lines until they close; a `;` or `{`
    before they close ends the search with no match."""
    code = code_lines[index][1]
    last = index
    while code.count("(") > code.count(")"):
        if last + 1 == len(code_lines) or ";" in code or "{" in code:
            return None, index
        last += 1
        code += " " + code_lines[last][1].strip()
    if "operator" in code:
        return kOperatorFunctionHead.match(code) or kConstructorHead.match(code) or kConversionHead.match(code), last
    return kFunctionHead.match(code) or kConstructorHead.match(code), last


def _initializer_list_end(code_lines, index):
    """Returns the index of the last line of the initializer list that starts on the line after the head at code_lines[index] (the
    lines from `: Base(value)` to the line before the body's `{`), or index when no list follows."""
    last = index
    for position in range(index + 1, len(code_lines)):
        stripped = code_lines[position][1].strip()
        if not stripped:
            continue
        if stripped.startswith("{"):
            return last
        if ";" in stripped or (last == index and not stripped.startswith(":")):
            return index
        if kBodyAfterInitializer.search(stripped):
            return position
        last = position
    return index


def _opens_body_on_next_line(code_lines, index):
    """True when the next line with code after code_lines[index] starts with `{`: the Allman form of a function definition."""
    for _, code, _ in code_lines[index + 1:]:
        stripped = code.strip()
        if stripped:
            return stripped.startswith("{")
    return False


def _body_text(code_lines, index):
    """The text of the function body that opens at or after code_lines[index], from its `{` to the matching `}`, with all
    whitespace removed, so two copies that differ only in layout compare equal."""
    parts = []
    depth = 0
    opened = False
    for _, code, _ in code_lines[index:]:
        for character in code:
            if character == "{":
                depth += 1
                opened = True
            if opened and not character.isspace():
                parts.append(character)
            if character == "}" and opened:
                depth -= 1
                if depth == 0:
                    return "".join(parts)
    return "".join(parts)


def _analyze(code_lines):
    """Returns the class definitions, the namespace-scope function heads (name, line, has a body, body text or None), the enum count
    and whether the file defines a member function (Class::Method), which makes a .cpp the implementation of a class rather than a
    loose function."""
    classes, functions, enums = [], [], 0
    defines_member = False
    depth = 0
    # The depths of the classes whose `{` has been read.
    class_stack = []
    # The depth of a class head whose `{` has not been read yet (Allman, a base list over lines), or None. It is one head, not a
    # stack: a second head before a `{` (two heads in #if branches) takes its place.
    pending_class = None
    # The parentheses opened minus closed since the pending head, counted from its own line.
    pending_parentheses = 0
    head_end = -1
    for index, (line_number, code, _) in enumerate(code_lines):
        stripped = code.strip()
        if not stripped or stripped.startswith("#"):
            continue
        # The substring tests skip the expensive matches on lines that cannot match them.
        class_match = kClassDefinition.match(code) if ("class" in code or "struct" in code) else None
        if class_match and not stripped.endswith(";"):
            classes.append((class_match.group(1) or class_match.group(2), line_number))
            pending_class = depth
            pending_parentheses = 0
        if "enum" in code and kEnumDefinition.match(code) and not stripped.endswith(";"):
            enums += 1
        # A line inside a head that wraps belongs to that head and is not matched again.
        head, last = _function_head(code_lines, index) if "(" in code and index > head_end else (None, index)
        in_class_constructor = False
        if head:
            ending = head.group("ending")
            if ending is None:
                # The initializer list belongs to the constructor head, so its lines are not read as function heads.
                list_end = _initializer_list_end(code_lines, last)
                # An out-of-line constructor is always qualified, so a list after a head with no `::` belongs to a constructor
                # inside its class, never a free function, also when its class is not on the stack.
                in_class_constructor = list_end != last and "::" not in head.group("name")
                last = list_end
                ending = "{" if kBodyAfterInitializer.search(code_lines[last][1]) else None
            head_end = last
            if in_class_constructor:
                head = None
        if head and not class_stack and pending_class is None:
            name = head.group("name")
            # An m_ name is a member initializer before an Allman constructor body, never a free function.
            if name.split("::")[-1] not in kControlWords and not name.startswith(("operator", "m_")):
                has_body = ending == "{" or (ending is None and _opens_body_on_next_line(code_lines, last))
                if "::" not in name:
                    functions.append((name, line_number, has_body, _body_text(code_lines, index) if has_body else None))
                elif has_body:
                    defines_member = True
        depth += code.count("{") - code.count("}")
        if class_stack and depth <= class_stack[-1]:
            class_stack.pop()
        if pending_class is not None:
            pending_parentheses += code.count("(") - code.count(")")
            # A `)` that closes a parenthesis opened before the head ends a macro call or argument list that only names the class.
            # A depth above the head is its `{`. A `;` ends a declaration that names the class, and a depth below the head ends the
            # scope it was named in.
            if pending_parentheses < 0:
                pending_class = None
            elif depth > pending_class:
                class_stack.append(pending_class)
                pending_class = None
            elif ";" in stripped or depth < pending_class:
                pending_class = None
    return classes, functions, enums, defines_member


def _words(name):
    return kPascalWord.findall(name)


def _feature(words):
    """Returns the feature that the leading words name, without trailing owner words, or None when it is too short to be one."""
    words = list(words)
    while words and words[-1] in kOwnerWords:
        words.pop()
    if len(words) >= 2 or (len(words) == 1 and sum(character.isalpha() for character in words[0]) >= kMinOneWordLetters):
        return "".join(words)
    return None


def _folded_word(word):
    """A word in lower case without a plural ending, so Markups, Entities and MARKUPS match Markup and Entity."""
    word = word.lower()
    return word[:-3] + "y" if word.endswith("ies") else word[:-1] if word.endswith("s") else word


def _folded_words(name):
    """The words of a name in lower case without a plural ending, so Markups/ and WebGPU/ match the features Markup and WebGpu."""
    return [_folded_word(word) for word in _words(name)]


def _is_own_folder(feature, folder):
    """True when a folder name on the path starts with the words of the feature, or when the feature starts with the words of its own
    folder and that folder name is a feature: the file is in the feature's folder or in its parent feature's folder."""
    feature_words = _folded_words(feature)
    if any(_folded_words(name)[:len(feature_words)] == feature_words for name in folder.split("/")):
        return True
    # A plural folder (Assets/, Systems/) or a scope root (Source/, Include/) is a category, not a parent feature.
    own_name = os.path.basename(folder)
    own_words = _folded_words(own_name)
    if own_name in kScopeRootNames or not own_words or _words(own_name)[-1].lower() != own_words[-1]:
        return False
    return _feature(_words(own_name)) is not None and feature_words[:len(own_words)] == own_words


def loose_feature_sites(paths):
    """Returns one loose_feature_file site per file of a feature that is not in the feature's folder (the module docstring has the
    rule); the piece names the folder the file belongs in."""
    files_by_folder = defaultdict(list)
    subfolders = defaultdict(set)
    for path in paths:
        folder, name = os.path.split(path)
        files_by_folder[folder].append(name)
        parts = folder.split("/")
        for depth in range(1, len(parts)):
            subfolders["/".join(parts[:depth])].add(parts[depth])
    sites = []
    for folder, names in sorted(files_by_folder.items()):
        features_of = {}
        files_of = defaultdict(int)
        for name in names:
            words = _words(kSourceSuffix.sub("", name))
            features = {_feature(words[:length]) for length in range(1, len(words) + 1)} - {None}
            features_of[name] = sorted(feature for feature in features if not _is_own_folder(feature, folder))
            for feature in features_of[name]:
                files_of[feature] += 1
        for name in sorted(names):
            stragglers = [feature for feature in features_of[name] if feature in subfolders[folder]]
            shared = [feature for feature in features_of[name] if kMinFeatureFiles <= files_of[feature] < len(names)]
            chosen = max(stragglers or shared, key=len, default=None)
            if chosen:
                sites.append(Site(f"{folder}/{name}", 1, "loose_feature_file", f"{kFeatureFolderPiece}{folder}/{chosen}/"))
    return sites


def inventory_lines(sites):
    """Returns one line per folder with loose feature files, the largest first: the folder, its count and each feature's count."""
    features_by_folder = defaultdict(lambda: defaultdict(int))
    for site in sites:
        if site.pattern == "loose_feature_file":
            folder, feature = site.piece[len(kFeatureFolderPiece):].rstrip("/").rsplit("/", 1)
            features_by_folder[folder][feature] += 1
    rows = sorted(features_by_folder.items(), key=lambda row: (-sum(row[1].values()), row[0]))
    return [f"loose_feature_file {folder}: {sum(features.values())} ("
            + ", ".join(f"{feature} {count}" for feature, count in sorted(features.items(), key=lambda item: (-item[1], item[0]))) + ")"
            for folder, features in rows]


class Rule:
    def __init__(self, files):
        self.m_FeatureFiles = [path for path in files if kFeatureScope.match(path)]
        self.m_HelperFiles = defaultdict(set)
        # (name, body) -> {path: line}: the files that define a helper of that name with that exact body.
        self.m_HelperBodies = defaultdict(dict)

    def scan_file(self, source):
        path = source.path
        classes, functions, enums, defines_member = _analyze(source.code)
        stem = kSourceSuffix.sub("", os.path.basename(path))
        in_hub_folder = os.path.dirname(path) in kHubFolders
        defined = [function for function in functions if function[2]] if path.endswith(".cpp") else functions
        for name, line_number, has_body, body in functions:
            if has_body and path.endswith((".cpp", ".h", ".inl")):
                self.m_HelperFiles[name].add(path)
                self.m_HelperBodies[(name, body)].setdefault(path, line_number)
        sites = []
        if not classes and not defines_member and len(defined) == 1 and enums == 0:
            sites.append(Site(path, defined[0][1], "one_free_function_file", f"the utility header of the module that owns {defined[0][0]}, beside its kin"))
        if kVerbName.match(stem) and not kOwnerSuffix.search(stem):
            sites.append(Site(path, 1, "named_for_a_function", "a file named for the class it holds, or the owner's utility header for the function"))
        if in_hub_folder and not classes and defined and path.endswith(".h"):
            sites.append(Site(path, defined[0][1], "free_functions_beside_hub", "the owning module's utility header for these functions"))
        return sites

    def finish(self):
        sites = loose_feature_sites(self.m_FeatureFiles)
        # A copy: the same name and the same body, in another file; a renamed copy is not seen. Every file after the first in path
        # order is one site, so a third copy adds a site.
        for (name, _), where in sorted(self.m_HelperBodies.items()):
            if len(where) < 2:
                continue
            paths = sorted(where)
            for path in paths[1:]:
                sites.append(Site(path, where[path], "duplicate_helper_bodies", f"one {name} in the owner's utility header; the same body is in {len(paths)} files ({'; '.join(paths)})"))
        # A shared name is reported, not gated: the same name with a different body is often a different function.
        for name, files in sorted(self.m_HelperFiles.items()):
            if len(files) >= 2 and name not in kCommonNames and len(name) > 3:
                paths = sorted(files)
                sites.append(Site(paths[0], 0, "shared_helper_names", f"{name} is defined in {len(paths)} files ({'; '.join(paths)})"))
        return sites
