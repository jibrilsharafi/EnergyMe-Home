# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Jibril Sharafi
"""PlatformIO pre-script: patches the installed ESPAsyncWebServer so one request cannot fill the RAM.

The library stores headers, parameters and form fields without a limit, before the login. The patch
counts them with lib/request_budget. A patch that does not match the library exactly fails the build,
so a new library version needs a new patch: `diff -ru a b` between two copies of its src/.
"""

import re
import shutil
from pathlib import Path

LIBRARY = "ESPAsyncWebServer"


def patch_library(patch: str, src: Path) -> None:
    """Applies a unified diff to src, always starting from the .orig copies kept next to the files."""
    patched = {}
    for section in re.split(r"^(?:diff .*\n)?--- a/", patch, flags=re.MULTILINE)[1:]:
        name, _, *lines = section.splitlines()
        name = name.split("\t")[0]  # diff appends a timestamp
        original = src / f"{name}.orig"
        if not original.exists():
            shutil.copyfile(src / name, original)
        patched[src / name] = _apply(lines, original.read_text(encoding="utf-8").splitlines(), name)
    for path, content in patched.items():
        write_if_changed(path, content)


def _apply(lines: list[str], source: list[str], name: str) -> str:
    result, position = [], 0
    for line in lines:
        if hunk := re.match(r"@@ -(\d+)", line):
            start = int(hunk[1]) - 1
            result += source[position:start]
            position = start
        elif line.startswith("+"):
            result.append(line[1:])
        else:  # context or removed line: the library must have it exactly there
            if source[position : position + 1] != [line[1:]]:
                raise ValueError(f"{LIBRARY} patch does not match {name}:{position + 1}")
            if not line.startswith("-"):
                result.append(line[1:])
            position += 1
    return "\n".join(result + source[position:]) + "\n"


def write_if_changed(path: Path, content: str) -> None:
    if not path.exists() or path.read_text(encoding="utf-8") != content:
        path.write_text(content, encoding="utf-8", newline="\n")


def main(env) -> None:
    project = Path(env["PROJECT_DIR"])
    src = Path(env.subst("$PROJECT_LIBDEPS_DIR"), env["PIOENV"], LIBRARY, "src")
    if not src.exists():  # native has no web server
        return
    patch_library((project / "utils/patches" / f"{LIBRARY}.patch").read_text(encoding="utf-8"), src)
    write_if_changed(src / "request_budget.h", (project / "lib/request_budget/request_budget.h").read_text(encoding="utf-8"))


try:
    Import("env")  # noqa: F821  (PlatformIO SCons context)
except NameError:
    pass  # imported by the tests
else:
    main(env)  # noqa: F821
