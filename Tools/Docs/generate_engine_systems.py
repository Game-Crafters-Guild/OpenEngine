"""Writes the texts that say which engine system to use for a need, from engine_systems.json: the docs page
getting-started/engine-systems.mdx, and the tables in the README.md and the llms.txt of the web package.

    python Tools/Docs/generate_engine_systems.py           writes the texts
    python Tools/Docs/generate_engine_systems.py --check   exits with 1 when a text differs from what it would write
"""
import argparse
import json
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True
kToolFolder = Path(__file__).resolve().parent
sys.path.insert(0, str(kToolFolder))

from engine_names import EngineNames  # noqa: E402

kRoot = kToolFolder.parent.parent
kTable = "Tools/Docs/engine_systems.json"
kDocsPage = "docs/getting-started/engine-systems.mdx"
kPackageTexts = ("Apps/WebLibrary/README.md", "Apps/WebLibrary/llms.txt")
kBlockBegin = "<!-- engine-systems: Tools/Docs/generate_engine_systems.py writes this part -->"
kBlockEnd = "<!-- engine-systems: end -->"
kWebStates = {"works": "Works", "preview": "Preview", "page": "In page code", "no": "Not yet"}

kPageHead = """---
# Tools/Docs/generate_engine_systems.py writes this page from Tools/Docs/engine_systems.json.
title: Engine systems
description: Which engine system to use for ground, roads, water, weather, light, characters, and screens, and what not to build by hand.
sidebar:
  order: 4
---

Find what you need in these tables before you write code for it or model it by hand. Use the engine's system. Write your own only when no row fits, and tell the person you work for.

The systems read each other. A road grades the terrain, grass grows on the graded ground, and one wind moves the grass, the trees, and the water. A part that you build by hand is outside all of this.

## Before you add a system

- **Components**: a name such as `Terrain` is a component. Add it with **Add Component** in the inspector, from a script, or with the tool `set_component`.
- **New scenes**: a new scene already has a global `WindVolume`, a `SkyEnvironment` with its sun, and a global `PostProcessVolume` with `HeightFogEffect`, `VolumetricClouds`, `AmbientOcclusionEffect`, `BloomEffect`, and `ColorGradeEffect`. Change these before you add a second one.
- **No C# type**: a script cannot add these components, because C# has no type for them: {unbound}. Add them in the inspector, with `set_component`, or from C++.
- **Terrain effects**: they go on the entity of a `TerrainModifierVolume`. In the inspector, use **Add Effect** on the volume. `set_component` takes the keys of the scene file, and each enum as a number and not as a name. For `TerrainNoiseEffect`, `Mode` 1 is `Generated`, and `Preset` 0, 1, and 2 are `Rolling`, `Smooth`, and `Rugged`.
- **Splines**: draw the curve of a `SplineComponent` in the Scene View, or write its points with `set_component`: `pointCount`, and `pointN.position` for each point, with N from 0. A position is in meters, in the space of the spline's entity. No C# call writes the points.
- **Presets**: for `VolumetricClouds`, `HeightFogEffect`, and `TerrainGrass`, pick the preset in the inspector, which writes all its values. A script or a tool that sets only the `Preset` field changes the name and not the look.
- **After each system**: look at the result with `take_screenshot`, and read `get_log`.

The column **Web page** says what a page can use with release {release} of the npm package `@game-crafters-guild/openengine-web`: **Works**, **Preview**, **In page code**, or **Not yet**. **In page code** means that the browser or your own code does it, without the engine's system. The package's `llms.txt` has the calls.
"""

kPackageHead = """## Which engine system to use

Find what you need in these two tables before you write your own version of it. Write your own only when no row fits, and tell the user.

### Works on a page

| You need | Use | Do not use |
|---|---|---|
"""

kPackageNotYet = """
### In the engine, not on a page yet

The engine has these systems for games that its editor makes. This version of the package gives a page no supported way to use them, also when a declaration file names the component. Tell the user before you build a stand-in.

| You need | The engine's system | On a page today |
|---|---|---|
"""


def FirstUpper(text: str) -> str:
    return text[:1].upper() + text[1:]


def GuideLink(root: Path, page: str) -> str:
    """A link from the docs page to `page`, a path under docs/, with the title that the page gives itself."""
    title = re.search(r"^title: (.+)$", (root / "docs" / page).read_text(encoding="utf-8"), re.M)
    return f"[{title[1]}](../{page})"


def ComponentsWithoutScriptType(table: dict, names: EngineNames) -> list[str]:
    """The components that the table tells the reader to use and that C# has no type for, in the order of the table."""
    used = (name for group in table["groups"] for row in group["rows"] for name in names.ComponentsIn(row["use"]))
    return [name for name in dict.fromkeys(used) if name not in names.scriptTypes]


def DocsPage(table: dict, root: Path, names: EngineNames) -> str:
    unbound = ", ".join(f"`{name}`" for name in ComponentsWithoutScriptType(table, names))
    parts = [kPageHead.replace("{release}", table["webRelease"]).replace("{unbound}", unbound)]
    for group in table["groups"]:
        parts.append(f"\n## {group['title']}\n\n| You need | Use | Do not use | Web page | Guides |\n|---|---|---|---|---|\n")
        for row in group["rows"]:
            guides = ", ".join(GuideLink(root, page) for page in row["docs"]) or "None yet"
            parts.append(f"| {row['need']} | {row['use']} | {FirstUpper(row['avoid'])} | {kWebStates[row['web']['state']]} | {guides} |\n")
    return "".join(parts)


def PackageBlock(table: dict, names: EngineNames) -> str:
    works, notYet = [], []
    for row in (row for group in table["groups"] for row in group["rows"]):
        state, use = row["web"]["state"], row["web"]["use"]
        if state == "no":
            systems = names.ComponentsIn(row["use"]) or names.CallsIn(row["use"])
            notYet.append(f"| {row['need']} | {', '.join(f'`{name}`' for name in systems)} | {use} |\n")
        else:
            label = "Preview: " if state == "preview" else ""
            works.append(f"| {row['need']} | {label}{use} | {FirstUpper(row['avoid'])} |\n")
    return "".join([kPackageHead, *works, kPackageNotYet, *notYet])


def WithBlock(text: str, block: str, name: str) -> str:
    """`text` with `block` between its two marker lines."""
    if text.count(kBlockBegin) != 1 or text.count(kBlockEnd) != 1:
        raise ValueError(f"{name} must hold the two marker lines once each: {kBlockBegin} and {kBlockEnd}")
    head, _, rest = text.partition(kBlockBegin)
    return f"{head}{kBlockBegin}\n\n{block}\n{kBlockEnd}{rest.partition(kBlockEnd)[2]}"


def Texts(root: Path) -> dict[str, str]:
    """Each generated file's path and the text that it must hold."""
    table = json.loads((root / kTable).read_text(encoding="utf-8"))
    names = EngineNames(root)
    block = PackageBlock(table, names)
    texts = {name: WithBlock((root / name).read_text(encoding="utf-8"), block, name) for name in kPackageTexts}
    return {kDocsPage: DocsPage(table, root, names), **texts}


def StaleTexts(root: Path) -> list[str]:
    """The generated files under `root` that differ from what the table gives."""
    return [name for name, text in Texts(root).items()
            if not (root / name).is_file() or (root / name).read_text(encoding="utf-8") != text]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="write nothing; exit with 1 when a text is stale")
    arguments = parser.parse_args()
    stale = StaleTexts(kRoot)
    if arguments.check:
        for name in stale:
            print(f"{name} is stale: run python Tools/Docs/generate_engine_systems.py")
        return 1 if stale else 0
    texts = Texts(kRoot)
    for name in stale:
        (kRoot / name).write_text(texts[name], encoding="utf-8", newline="\n")
        print(f"wrote {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
