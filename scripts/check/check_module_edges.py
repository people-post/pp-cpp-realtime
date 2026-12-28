#!/usr/bin/env python3
"""Each module includes only what it builds on.

A module's files (modules/<name>/, tests included) may include its own headers, the modules below it, pp-cpp-core's
capabilities below it, pp-cpp-media, and pp-cpp-common and -crypto. Amp and the mesh (amp/, mesh/) are live's alone, but
for one shared word: the media channel byte (mesh/types/MediaChannel.h), which pp-cpp-media labels its packets with,
live carries and calls read (projects/calls-through-live CT005). Of core/product/, one header: the host's mesh settings.
SDL (<SDL3/…>) is pp-cpp-media's alone: no file here includes it (pp-specs cpp-source-layout CS022). Anything else is
refused: what calls need of chats, groups, delivery or prices they ask through ports of their own (pp-specs
programs/dependency-graph DG011, DG014).

What a module builds on is cmake/PpRealtime.cmake's PP_CAPABILITY_BELOW_<name> table, read here, so the two cannot drift.
The links are held by the build itself (a module linking a pp_* target above it fails its configure). An include in angle
brackets is held to the same rules when its first folder is a module, a pinned library's or a name of the chat side:
modules/ is on every module's include path, so it compiles just as well.

Usage: scripts/check/check_module_edges.py [--self-test]
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (".h", ".hpp", ".cpp", ".cc", ".mm")
QUOTED = re.compile(r'^\s*#\s*(?:include|import)\s*"([^"]+)"', re.M)
ANGLED = re.compile(r'^\s*#\s*(?:include|import)\s*<([^>]+)>', re.M)
# pp-cpp-core's capabilities and their include folders (core/<folder>/…).
CORE = {
    "base": {"types", "base", "error", "runtime", "diagnostics", "sockets", "tls", "crypto"},
    "people": {"directory", "people"},
    "payment": {"payment"},
    "net": {"net"},
}
# The pinned libraries every module may include: pp-cpp-common, pp-cpp-crypto, pp-cpp-media.
LIBRARIES = {"common", "crypto", "media"}
# Amp and the mesh, and the module that binds them.
NETWORK = {"amp", "mesh"}
BINDING = {"live"}
# A mesh header a module may include by name (CT005): one word with no behaviour, the same in every module that has it.
SHARED_WORDS = {"mesh/types/MediaChannel.h": {"calls"}}
# The one header of core/product/ a module may include: the host's mesh settings as values, which the app hands to the
# modules that run on its mesh (pp-specs programs/dependency-graph DG008, 2.4). The rest of product/ is the apps'.
HOST_SETTINGS = {"core/product/MeshConfig.h": {"live", "calls"}}


def below() -> dict[str, set[str]]:
    text = (ROOT / "cmake" / "PpRealtime.cmake").read_text(encoding="utf-8")
    table = {m.group(1): set(m.group(2).split()) for m in re.finditer(r"set\(PP_CAPABILITY_BELOW_(\w+)\s+([^)]*)\)", text)}
    if not table:
        sys.exit("cmake/PpRealtime.cmake: no PP_CAPABILITY_BELOW_<name> table")
    return table


def refused(own: str, text: str, table: dict[str, set[str]]) -> list[str]:
    """The includes of `text`, a file of module `own`, that it may not have, each with why."""
    wrong = []
    ours = set(table) | NETWORK | LIBRARIES | {"core"}
    angled = ANGLED.findall(text)
    wrong += [f"<{h}> (SDL is pp-cpp-media's: reach the platform through media)" for h in angled if h.startswith("SDL3")]
    for header in QUOTED.findall(text) + [h for h in angled if h.split("/", 1)[0] in ours]:
        if "/" not in header:
            continue  # beside the file
        if ".." in header.split("/"):
            wrong.append(f"{header} (name a header by its path under modules/, not by ..)")
            continue
        top, rest = header.split("/", 1)
        if top == own or top in LIBRARIES:
            continue
        if top in NETWORK:
            if own not in BINDING and own not in SHARED_WORDS.get(header, set()):
                wrong.append(f"{header} (Amp and the mesh are live's)")
        elif top in table:
            if top not in table[own]:
                wrong.append(f"{header} ({top} is not below {own})")
        elif top == "core":
            folder = rest.split("/", 1)[0]
            if own not in HOST_SETTINGS.get(header, set()) and not any(folder in CORE[c] for c in table[own] if c in CORE):
                wrong.append(f"{header} (core/{folder} is not below {own})")
        else:
            wrong.append(f"{header} (not a module here, pp-cpp-core or a pinned library)")
    return wrong


def self_test() -> int:
    table = below()
    failed = 0
    for own, line, want in (
        ("calls", '#include "live/a.h"', True),
        ("live", '#include "calls/a.h"', False),
        ("live", "#include <calls/a.h>", False),
        ("live", '  #  include "mesh/a.h"  // why', True),
        ("calls", '#include "mesh/a.h"', False),
        ("calls", "#import <amp/a.h>", False),
        ("calls", '#include "mesh/types/MediaChannel.h"', True),
        ("calls", '#include "mesh/types/Other.h"', False),
        ("calls", '#include "media/a.h"', True),
        ("calls", '#include"conversation/a.h"', False),
        ("live", '#include "delivery/a.h"', False),
        ("calls", '#include "../live/a.h"', False),
        ("calls", '#include "core/people/a.h"', True),
        ("calls", '#include "core/product/MeshConfig.h"', True),
        ("calls", '#include "core/product/Other.h"', False),
        ("live", "#include <SDL3/SDL.h>", False),
        ("live", "#include <vector>\n#include <gtest/gtest.h>", True),
        ("live", '// #include "calls/a.h"', True),
        ("live", '#include "beside.h"', True),
    ):
        if (not refused(own, line, table)) != want:
            print(f"FAIL: {own} with {line!r} is {'refused' if want else 'let through'}")
            failed = 1
    if not failed:
        print("module edges self-test: ok")
    return failed


def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        return self_test()
    table = below()
    wrong: list[str] = []
    files = subprocess.run(["git", "ls-files", "modules"], cwd=ROOT, check=True, capture_output=True, text=True).stdout.splitlines()
    for rel in files:
        if not rel.endswith(SOURCE):
            continue
        own = rel.split("/")[1]
        if own not in table:
            wrong.append(f"{rel}: modules/{own} is no module of cmake/PpRealtime.cmake")
            continue
        text = (ROOT / rel).read_text(encoding="utf-8", errors="ignore")
        wrong += [f"{rel}: {own} includes {why}" for why in refused(own, text, table)]
    for line in wrong:
        print(f"FAIL: {line}")
    if wrong:
        return 1
    print(f"module edges: ok ({len(table)} modules)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
