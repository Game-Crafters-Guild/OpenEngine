"""The names that the web package's guides can write in a code span, read from the package's TypeScript declarations:
calls on the page's objects, the components that the library exports, and their fields."""
import re
from pathlib import Path

kLibraryFolder = "Apps/WebLibrary"
kDeclarations = "ts/opengine.d.ts"
# The variables of the guides' examples, and the declared type of each.
kPageObjects = {"Engine": "EngineStatic", "engine": "Engine", "scene": "Scene", "entity": "Entity", "model": "Model",
                "fox": "Model", "lamp": "Entity", "floor": "Entity", "sky": "Entity", "view": "Light",
                "transform": "TransformView", "controls": "OrbitControls", "chunk": "QueryChunk", "q": "Query",
                "p": "DoubleColumn"}
# Names of the browser, of JavaScript and of npm, the placeholder of a component, and the field kinds of the engine that
# a declaration names in a comment.
kOtherNames = frozenset({"SharedArrayBuffer", "Infinity", "try", "await", "for", "let", "new", "width", "height",
                         "devicePixelRatio", "latest", "i", "k", "Component", "Double", "WorldPosition", "Float",
                         "Quat", "Mat4"})
# Whole spans that name nothing of the library: HTML, CSS, HTTP headers, npm commands, URL flags, and short forms.
kOtherSpans = frozenset({"navigator.gpu", '<script type="module">', "canvas { width: 100vw; height: 100vh; display: block }",
                         "Access-Control-Allow-Origin", "Content-Length", "Cross-Origin-Embedder-Policy: require-corp",
                         "Cross-Origin-Opener-Policy: same-origin", "Cross-Origin-Resource-Policy", "require-corp",
                         "npm install", "npm install @game-crafters-guild/openengine-web@alpha", "?gi=1", "?turntable=1",
                         "examples/<name>/", "index:version", "rotateX/Y/Z", "rotateX/Y/Z(degrees)"})
kRelease = re.compile(r"\d+\.\d+\.\d+-\w+\.\d+")
# What the package or its site gets from the build, so the tree does not hold it.
kBuiltPaths = frozenset({"types/components.d.ts", "models/"})
kFileName = re.compile(r"[\w.-]*\.(?:css|gepak|glb|gltf|js|md|mjs|wasm)")
kPath = re.compile(r"\.{0,2}[\w.-]*(?:/[\w.-]+)+/?|[\w-]+/")

kCodeSpan = re.compile(r"`([^`]+)`")
kFence = re.compile(r"^```.*?^```", re.S | re.M)
kComment = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
kInterface = re.compile(r"^export (?:interface|declare class) (\w+)(?:<[^{]*>)?(?: extends (\w+))?[^{\n]*\{(.*?)(?:^|(?<=\{))\}", re.S | re.M)
kMember = re.compile(r"^    (?:readonly )?(\w+)\??(?:<[^(]*>)?(\([^;]*?\))?: ([^;]+);", re.M)
kChain = re.compile(r"(?<![\w.'/])(\w+)((?:\.\w+)+)")
kString = re.compile(r"'[^']*'|\"[^\"]*\"")
kName = re.compile(r"[A-Za-z_]\w*")
kComponentWrite = re.compile(r"\.set\((\w+), \{([^}]*)\}")


class PageNames:
    """Resolves the code spans of a page guide against the declarations of the web package under `root`. A name after
    a dot must be a member of the object before it. Any other name must be a word of the declarations."""

    def __init__(self, root: Path):
        self.library = root / kLibraryFolder
        declarations = self.library / kDeclarations
        text = declarations.read_text(encoding="utf-8")
        for module in re.findall(r"^export \* from '\./([\w/]+)\.js';", text, re.M):
            text += (declarations.parent / f"{module}.d.ts").read_text(encoding="utf-8")
        text = kComment.sub("", text)
        self.words = set(re.findall(r"\w+", text))
        self.bases = {name: base for name, base, _ in kInterface.findall(text)}
        self.members = {name: {member: kind for member, _, kind in kMember.findall(body)}
                        for name, _, body in kInterface.findall(text)}

    def Unknown(self, text: str) -> list[str]:
        """The code spans of `text`, outside its fenced examples, that name nothing in the declarations."""
        return [span for span in kCodeSpan.findall(kFence.sub("", text)) if not self._Resolves(span)]

    def _Resolves(self, span: str) -> bool:
        for component, body in kComponentWrite.findall(span):
            fields = re.findall(r"(?:^|,)\s*(\w+)", body)
            if component in self.members and not set(fields) <= self.members[component].keys():
                return False
        if span in kOtherSpans or kFileName.fullmatch(span) or kRelease.fullmatch(span):
            return True
        if kPath.fullmatch(span):
            return span in kBuiltPaths or span.startswith("..") or (self.library / span).exists()
        # A text inside code is free. A span that is only a text, such as a mesh's name, is a name like the others.
        code = kString.sub("", span) or span
        if any(not self._HasMember(kPageObjects.get(owner, ""), chain[1:].split("."))
               for owner, chain in kChain.findall(code) if not owner.isdigit()):
            return False
        return all(name in self.words or name in kPageObjects or name in kOtherNames for name in kName.findall(code))

    def _HasMember(self, owner: str, chain: list[str]) -> bool:
        while owner and chain[0] not in self.members.get(owner, {}):
            owner = self.bases.get(owner, "")
        if not owner:
            return False
        kind = self.members[owner][chain[0]]
        kinds = [word for word in re.findall(r"\w+", kind) if word in self.members]
        return len(chain) == 1 or not kinds or self._HasMember(kinds[0], chain[1:])
