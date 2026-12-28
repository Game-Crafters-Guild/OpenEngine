#!/usr/bin/env python3
"""Convert the scenes and prefabs of an older project to the form that this engine reads.

Usage:
    python convert_project.py [--dry-run] [--add-wind] [--packages <folder>]... <project folder>

The conversions run in this order; `project_conversion/` has one module for each:
  - blueprints: scene blueprints become prefabs;
  - part_names: the short name of an object with a long path becomes the path;
  - wind: a scene whose sea, grass or trees stand still without a Wind Volume is listed. `--add-wind` gives it the wind that
    it had.

Every other byte is kept: line endings, comments, order, quoting and spacing. Each file it changes is printed. When one
file cannot be converted, the script says what to repair and writes nothing. Running it twice is a no-op.

A part can stand in a prefab of a package. The script reads the packages of the project where the engine finds them, and
never writes them. `--packages` gives it one more folder to read.

The script refuses a folder under version control that has uncommitted changes, so the conversion is one change a user
reviews and can revert. `--dry-run` prints the same list for any folder and writes nothing. Close the editor on the
project first: an open editor writes `AssetDatabase.assetdb` and can write the old entries back.
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from project_conversion import blueprints, part_names, wind  # noqa: E402
from project_conversion.packages import package_folders  # noqa: E402
from project_conversion.project import Project, uncommitted_changes  # noqa: E402

CONVERSIONS = (blueprints.convert, part_names.convert)
NOTHING_CHANGED = "No file is changed. Repair these places, then run the script again."


def failed(problems: list[str], end: str) -> int:
    for problem in problems:
        print(f"error: {problem}", file=sys.stderr)
    print(end, file=sys.stderr)
    return 1


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("project", help="the project folder")
    parser.add_argument("--dry-run", action="store_true", help="print what would change; write nothing")
    parser.add_argument("--add-wind", action="store_true",
                        help="give each scene without a wind the wind that its sea, its grass or its trees had")
    parser.add_argument("--packages", action="append", default=[], metavar="FOLDER", type=Path,
                        help="a folder with prefabs of packages, to read only; can stand more than once")
    args = parser.parse_args(argv)
    sys.stdout.reconfigure(errors="backslashreplace")  # a console can lack a letter of a file name

    root = Path(args.project).resolve()
    if not root.is_dir():
        print(f"error: {root} is not a folder", file=sys.stderr)
        return 2
    if missing := [folder for folder in args.packages if not folder.is_dir()]:
        print(f"error: {missing[0]} is not a folder", file=sys.stderr)
        return 2
    project = Project(root, [*package_folders(root), *(folder.resolve() for folder in args.packages)])
    if project.problems:
        return failed(project.problems, NOTHING_CHANGED)
    changes = [] if args.dry_run else uncommitted_changes(root)
    if changes:
        print(f"error: {root} has {len(changes)} uncommitted change(s). Commit or stash them, then run the "
              "script again, so the conversion is one change you can review and revert.", file=sys.stderr)
        return 2
    if changes is None:
        print(f"note: {root} is not in a git work tree; the conversion cannot be reverted from version control.")

    for convert in CONVERSIONS:
        convert(project)
    wind.convert(project, args.add_wind)
    if project.problems:
        return failed(project.problems, NOTHING_CHANGED)
    if not args.dry_run and (problems := project.write()):
        return failed(problems, "Each other file has its old text." if problems[1:] else "No file is changed.")

    changed = project.changed_files()
    for path in changed:
        print(f"{'would change' if args.dry_run else 'changed'}: {path}")
    for new_path, path in project.renames.items():
        print(f"{'would rename' if args.dry_run else 'renamed'}: {path} -> {new_path}")
    print(f"{len(project.renames)} prefab(s) {'to rename' if args.dry_run else 'renamed'}, "
          f"{len(changed)} file(s) {'would change' if args.dry_run else 'changed'}.")
    for note in project.notes:
        print(note)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
