"""The engine names that an agent guide can write in a code span, read from the committed code: components with their
fields and enum values, script calls and events, MCP tools, editor commands, native calls, and files."""
import json
import re
from pathlib import Path

kComponentList = "Engine/Scripting/engine-api/component-classes.txt"
kComponentMirrors = "Managed/Scripting.Bindings/Generated/Components"
kScriptApi = "Engine/Scripting/engine-api"
kToolSources = "mcp/src/tools"
kEditorCommands = "Apps/Editor/Source/DebugServer/DebugHandlers.cpp"
# Components that have no generated mirror: their fields come from the header that declares them.
kComponentHeaders = ("Engine/Include/Components/Terrain/TerrainModifierEffects.h",
                     "Engine/Modules/PhysicsECS/Include/PhysicsECS/Components")
# The scene schemas: `set_component` writes a component that has no generated mirror through its schema.
kSceneSchemas = ("Engine/Source/Scene/BuiltInSceneSchemas.cpp",
                 "Engine/Modules/TerrainECS/Source/Scene/TerrainSceneSchemas.cpp")
# The header that declares each native function a guide can name.
kNativeCalls = {
    "Spline::EvaluateAtDistance": "Engine/Modules/Spline/Include/Spline/SplineEvaluator.h",
    "TerrainECS::ResolveSurfaceHeightQuery": "Engine/Modules/TerrainECS/Include/TerrainECS/SurfaceHeightQuery.h",
}
# Keys that `set_component` takes for a spline's points, as the tool's own description names them.
kSplineKeys = frozenset({"pointCount", "pointN.position"})
kToolDescriptions = "mcp/src/tools/scene.ts"
# The folders that a file path in a guide starts from.
kPathRoots = ("", "Engine/Assets", "docs")
# Spans that name no engine code: file kinds, the folder of a project's own files, and the web package and its guide.
kPlainSpans = frozenset({".css", ".uxml", "Assets", "@game-crafters-guild/openengine-web", "llms.txt"})

kCodeSpan = re.compile(r"`([^`]+)`")
kMirrorEnum = re.compile(r"public enum (\w+)[^{]*\{([^}]*)\}")
kMirrorStruct = re.compile(r"^    public partial struct (\w+)[^\n]*\n    \{(.*?)^    \}", re.S | re.M)
kMirrorField = re.compile(r"^        public (?!struct|readonly|const|static)([\w<>?.]+) (\w+)(?=;|\n        \{)", re.M)
kHeaderEnum = re.compile(r"enum class (\w+)[^{;]*\{([^}]*)\}")
kHeaderStruct = re.compile(r"^struct (\w+)\s*\n\{(.*?)^\};", re.S | re.M)
kHeaderField = re.compile(r"^    (?:\w+::)*(\w+) (\w+)\s*(?:=[^;]*|\{[^;]*\})?;", re.M)
kRegisteredSchema = re.compile(r"make_unique<(\w+)Schema>")
kLineComment = re.compile(r"//[^\n]*")


class EngineNames:
    """Resolves the code spans of a guide against the code under `root`."""

    def __init__(self, root: Path):
        self.root = root
        self.components: dict[str, dict[str, str]] = {}
        self.enums: dict[str, list[str]] = {}
        self.scriptTypes: set[str] = set()
        self._ReadHeaders()
        self._ReadMirrors()
        self._ReadComponentList()
        self.sceneSchemas = {name for path in kSceneSchemas for name in kRegisteredSchema.findall(self._Read(path))}
        self.calls = self._ReadCalls()
        self.tools = self._ReadTools()

    def _Read(self, path: str) -> str:
        return (self.root / path).read_text(encoding="utf-8")

    def _ReadHeaders(self) -> None:
        for entry in kComponentHeaders:
            path = self.root / entry
            for header in sorted(path.glob("*.h")) if path.is_dir() else [path]:
                text = kLineComment.sub("", header.read_text(encoding="utf-8"))
                for name, body in kHeaderEnum.findall(text):
                    self.enums[name] = re.findall(r"^\s*(\w+)", body, re.M)
                for name, body in kHeaderStruct.findall(text):
                    self.components[name] = {field: kind for kind, field in kHeaderField.findall(body)}

    def _ReadMirrors(self) -> None:
        for mirror in sorted((self.root / kComponentMirrors).rglob("*.g.cs")):
            text = mirror.read_text(encoding="utf-8")
            for name, body in kMirrorEnum.findall(text):
                self.enums[name] = re.findall(r"(\w+)\s*=", body)
            for name, body in kMirrorStruct.findall(text):
                self.scriptTypes.add(name)
                self.components[name] = {field: kind.rstrip("?") for kind, field in kMirrorField.findall(body)}

    def _ReadComponentList(self) -> None:
        for name in re.findall(r"^(\w+):", self._Read(kComponentList), re.M):
            self.components.setdefault(name, {})

    def _ReadCalls(self) -> set[str]:
        calls = set()
        for path in sorted((self.root / kScriptApi).glob("*.json")):
            api = json.loads(path.read_text(encoding="utf-8"))
            calls.update(entry["id"] for kind in ("functions", "events") for entry in api.get(kind, []))
        return calls

    def _ReadTools(self) -> set[str]:
        tools = set(re.findall(r'\{"(\w+)",\s*0x[0-9A-F]+u\}', self._Read(kEditorCommands)))
        for path in sorted((self.root / kToolSources).glob("*.ts")):
            tools.update(re.findall(r'^\s*name: "(\w+)"', path.read_text(encoding="utf-8"), re.M))
        return tools

    def ComponentsIn(self, text: str) -> list[str]:
        """The components that `text` names in code spans, in the order of their first use."""
        return list(dict.fromkeys(span for span in kCodeSpan.findall(text) if span in self.components))

    def CallsIn(self, text: str) -> list[str]:
        """The script calls that `text` names in code spans, in the order of their first use."""
        return list(dict.fromkeys(span for span in kCodeSpan.findall(text) if span in self.calls))

    def Unknown(self, text: str) -> list[str]:
        """The code spans of `text` that name nothing in the code. A field or an enum value resolves
        through the components that the same text names."""
        named = self.ComponentsIn(text)
        return [span for span in kCodeSpan.findall(text) if not self._Resolves(span, named)]

    def _Resolves(self, span: str, named: list[str]) -> bool:
        if span in kPlainSpans or span in self.components or span in self.calls or span in self.tools:
            return True
        if span in kSplineKeys:
            return re.search(rf"\b{re.escape(span)}\b", self._Read(kToolDescriptions)) is not None
        if span in kNativeCalls:
            return re.search(rf"\b{span.rpartition('::')[2]}\(", self._Read(kNativeCalls[span])) is not None
        if "/" in span:
            return any((self.root / base / span).exists() for base in kPathRoots)
        component, dot, field = span.partition(".")
        if dot:
            return field in self.components.get(component, {})
        fields = [self.components[name] for name in named]
        return any(span in own or any(span in self.enums.get(kind, ()) for kind in own.values()) for own in fields)
