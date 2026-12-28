#!/usr/bin/env python3
"""Finds the source files that link on macOS and not on Windows, because they do not include the definition of a template.

    python3 Tools/Scripts/find_missing_template_includes.py [--build build/macos-arm64-ninja]

libEngine.dylib exports each template that an engine source instantiates, so a call without the definition links on macOS.
On Windows cmake/GenerateEngineExportsDef.cmake takes the template instantiations out of the exports of Engine.dll. The
script reads the objects of a finished build with a macOS Ninja preset and compiles nothing. An object that includes the
definition has its own copy, so a template that an object needs from outside shows a missing include:

  FAILS  only libEngine.dylib gives it. The program does not link on Windows.
  LEANS  another object of the same program has a copy by chance. The program links on Windows only while that object has
         a copy there too.

An explicit instantiation in the program (`template ...;` or GE_INSTANTIATE_ENGINE_COMPONENT) gives a template on purpose
and is no fault. A file that only macOS compiles is named too. Exit code: 0 without a FAILS line, 1 with one, 2 when the
folder has no finished build, or when the script cannot read each link line of it."""
import argparse
import collections
import concurrent.futures
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OBJECTS_PER_CALL = 40
PARALLEL_CALLS = 4
EXPLICIT_INSTANTIATION = re.compile(r"^\s*(?:template\s+(?!<)|GE_INSTANTIATE_ENGINE_COMPONENT\()([^;]*);", re.M)


class UnreadableBuild(Exception):
    """Something that the script would pass over. Its faults would stay hidden."""


def read_programs(ninja: Path) -> tuple[dict[str, str], dict[str, list[str]]]:
    """The source of each object, and the objects of each program and shared library, with those of its static libraries."""
    # A step after the link can add outputs before the colon, for example gtest_discover_tests with POST_BUILD.
    rule = re.compile(r"^build ([^:]+): [A-Z]+_(COMPILER|EXECUTABLE_LINKER|(?:SHARED|MODULE|STATIC)_LIBRARY_LINKER)"
                      r"__(\S+)_[A-Za-z]* (.*)$")
    sources, static_libraries, links = {}, {}, {}
    with ninja.open(encoding="utf-8") as lines:
        for line in lines:
            if not line.startswith("build "):
                continue
            match = rule.match(line)
            if not match:
                if "_LINKER__" in line:
                    raise UnreadableBuild(f"build.ninja links {line.split(':')[0].split()[1]} in a way that this script does not know. "
                                          "Extend read_programs().")
                continue
            output, kind, target, inputs = match[1].split()[0], match[2], match[3], match[4].split(" || ")[0].split()
            if kind == "COMPILER":
                sources[output] = inputs[0]
            elif kind == "STATIC_LIBRARY_LINKER":
                static_libraries[output] = [part for part in inputs if part.endswith(".o")]
            else:
                links[target] = inputs
    objects = {target: [part for name in dict.fromkeys(inputs) for part in static_libraries.get(name, [name]) if part.endswith(".o")]
               for target, inputs in links.items()}
    return sources, objects


def read_names(build: Path, flags: list[str], files: set[str], wanted: set[bytes]) -> dict[str, set[bytes]]:
    """The wanted symbol names of each file."""
    ordered = sorted(files)
    names = collections.defaultdict(set)

    def read(group: list[str]) -> bytes:
        result = subprocess.run(["nm", "-A", *flags, *group], cwd=build, capture_output=True)
        if result.returncode:
            raise UnreadableBuild(f"nm cannot read each object. Build again. {result.stderr.decode(errors='replace').strip()[-300:]}")
        return result.stdout

    groups = [ordered[first:first + OBJECTS_PER_CALL] for first in range(0, len(ordered), OBJECTS_PER_CALL)]
    with concurrent.futures.ThreadPoolExecutor(PARALLEL_CALLS) as pool:
        for output in pool.map(read, groups):
            for line in output.split(b"\n"):
                place, _, name = line.rpartition(b" ")
                if name in wanted:
                    names[place.split(b":")[0].decode()].add(name)
    return names


def is_template(name: str) -> bool:
    """True when the function of this readable name, or a class that it belongs to, has template arguments."""
    if "{lambda" in name or name.startswith(("guard variable", "typeinfo", "vtable")):
        return False
    name = re.sub(r"\[abi:\w+\]", "", name).split("::$_")[0].replace("(anonymous namespace)", "anonymous")
    name = re.sub(r"operator\s*(?:<=>|<<=|>>=|<<|>>|<=|>=|->|<|>|\(\))", "operator#", name)
    name = re.sub(r"\boperator [^(]+\(", "operator#(", name)  # A conversion, such as `operator std::span<int>()`.
    depth, begin = 0, 0
    for index, character in enumerate(name):
        if character == "<":
            depth += 1
        elif character == ">":
            depth -= 1
        elif depth == 0 and character == " ":
            begin = index + 1  # What stands before the name is the type that the function returns.
        elif depth == 0 and character == "(":
            return "<" in name[begin:index]
    return "<" in name[begin:]


def read_instantiated(source: Path) -> set[str]:
    """The words of the explicit instantiations in a source file."""
    try:
        text = source.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return set()
    return set(re.findall(r"\w+", " ".join(EXPLICIT_INSTANTIATION.findall(text))))


def get_last_argument(name: str) -> str:
    """`Foo` for `bool World::Has<ns::Foo>(Entity)`."""
    words = re.findall(r"\w+", name.split(">(")[0].split(">::")[0].rsplit("<", 1)[-1])
    return words[-1] if words else ""


def find_faults(build: Path) -> tuple[dict[tuple[str, str, str], set[str]], int, int]:
    """The programs for each (kind, source file, function), and how many programs were read and were not built."""
    sources, objects = read_programs(build / "build.ninja")
    unread = sorted(program for program, parts in objects.items() if not all((build / part).is_file() for part in parts))
    for program in unread:
        del objects[program]
    if not objects:
        raise UnreadableBuild(f"No program in {build} is complete. Build the test programs of your change first.")

    # An Itanium name has its template arguments between I and E. The readable name decides.
    exported = subprocess.run(["nm", "-gjU", build / "lib/libEngine.dylib"], capture_output=True, check=True).stdout.split(b"\n")
    wanted = {name for name in exported if name.startswith(b"__Z") and b"GameEngine" in name and b"I" in name}
    needs = read_names(build, ["-gu"], {part for parts in objects.values() for part in parts}, wanted)
    candidates = sorted({name for names in needs.values() for name in names})
    text = subprocess.run(["c++filt"], input=b"\n".join(candidates), capture_output=True, check=True).stdout.decode()
    readable = {name: line for name, line in zip(candidates, text.split("\n")) if is_template(line)}

    gives = read_names(build, ["-gU"], {part for parts in objects.values() for part in parts}, set(readable))
    instantiated = {}

    def gives_on_purpose(part: str, name: bytes) -> bool:
        if part not in instantiated:
            instantiated[part] = read_instantiated(Path(sources[part])) if part in sources else set()
        return name in gives.get(part, ()) and get_last_argument(readable[name]) in instantiated[part]

    found = collections.defaultdict(set)
    for program, parts in objects.items():
        for name in {name for part in parts for name in needs.get(part, ()) if name in readable}:
            if any(gives_on_purpose(part, name) for part in parts):
                continue
            kind = "LEANS" if any(name in gives.get(part, ()) for part in parts) else "FAILS"
            for part in parts:
                if name in needs.get(part, ()):
                    source = Path(sources.get(part, part))
                    source = source.relative_to(ROOT) if source.is_relative_to(ROOT) else source
                    found[kind, source.as_posix(), readable[name]].add(program)

    return found, len(objects), len(unread)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", type=Path, default=ROOT / "build/macos-arm64-ninja")
    build = parser.parse_args().build.resolve()
    if not (build / "lib/libEngine.dylib").is_file() or not (build / "build.ninja").is_file():
        print(f"{build} has no finished build. Build the targets of your change with a macOS Ninja preset first.", file=sys.stderr)
        return 2
    try:
        found, read, unread = find_faults(build)
    except UnreadableBuild as error:
        print(error, file=sys.stderr)
        return 2

    for (kind, source, name), programs in sorted(found.items()):
        print(f"{kind} {source}: {name} [{', '.join(sorted(programs))}]")
    fails = {source for kind, source, _ in found if kind == "FAILS"}
    leans = {source for kind, source, _ in found if kind == "LEANS"} - fails
    print(f"Programs read: {read}. Files that do not link on Windows: {len(fails)}. Files that lean on another object: {len(leans)}.")
    if unread:
        print(f"Programs that are not built and were not read: {unread}.")
    if found:
        print("Include the header that defines the template: ECS/ECSTemplates.h for the functions of ECS::World. "
              "The call can also be in a header that the file includes.")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
