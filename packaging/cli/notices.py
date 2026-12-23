#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Writes cli/NOTICES.txt: the licenses of the crates cruciblecli is built from.

    packaging/cli/notices.py

Nearly all of them are MIT, which asks for its notice to go with the program.
`cruciblecli --licenses` prints the file, and the terminal download carries it.

Run it after changing a dependency. It reads cli/Cargo.lock and the license
files in the crates' own sources, which cargo fetches if they are not here. A
test in cli/src/main.rs fails while the file and the lock name different
crates.
"""
import json
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
CLI = ROOT / "cli"

HEAD = """\
Third-party notices of cruciblecli
==================================

Crucible is MIT licensed. See LICENSE. This file carries the notices of the
crates that cruciblecli, its terminal program, is built from, as each crate
gives them. It names everything in cli/Cargo.lock, which is more than any one
program has in it: some are for another system, some only take part in
building it, and some belong to parts of a library that are left out.

`cruciblecli --licenses` prints this file. The engine that cruciblecli drives
has notices of its own, which `crucible-engine --licenses` prints.

packaging/cli/notices.py wrote this from cli/Cargo.lock and the crates' own
license files.
"""

# What is in the program and is no crate of Cargo.lock.
BESIDES = [
    ("The Rust standard library, MIT OR Apache-2.0",
     "https://github.com/rust-lang/rust",
     """\
Copyright (c) The Rust Project Contributors

Permission is hereby granted, free of charge, to any
person obtaining a copy of this software and associated
documentation files (the "Software"), to deal in the
Software without restriction, including without
limitation the rights to use, copy, modify, merge,
publish, distribute, sublicense, and/or sell copies of
the Software, and to permit persons to whom the Software
is furnished to do so, subject to the following
conditions:

The above copyright notice and this permission notice
shall be included in all copies or substantial portions
of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF
ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED
TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT
SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR
IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE."""),
    ("The syntax definitions syntect carries, from Sublime Text's packages",
     "https://github.com/sublimehq/Packages",
     """\
Permission to copy, use, modify, sell and distribute this
software is granted. This software is provided "as is" without
express or implied warranty, and with no claim as to its
suitability for any purpose."""),
]

# A crate that leaves the choice open is taken under the first of these it
# offers. They are the ones that ask the least, and MIT is most of them.
CHOICE = ["MIT", "Zlib", "BSD-3-Clause", "BSL-1.0", "Unlicense", "0BSD", "Apache-2.0"]

LICENSE_FILE = re.compile(r"(licen[sc]e|copying|unlicense|notice|copyright|authors)", re.I)
RULE = "-" * 70


def fail(said):
    sys.exit(f"notices.py: {said}")


def crates():
    """Every crate of the lock but the program itself, by name and version."""
    asked = subprocess.run(["cargo", "metadata", "--locked", "--format-version", "1",
                            "--manifest-path", str(CLI / "Cargo.toml")],
                           capture_output=True, text=True, check=False)
    if asked.returncode != 0:
        fail(asked.stderr.strip())
    found = [p for p in json.loads(asked.stdout)["packages"] if p["source"]]
    return sorted(found, key=lambda p: (p["name"].lower(), p["version"]))


def words(text):
    """`text` as it is compared: the same license is wrapped many ways."""
    return " ".join(re.sub(r"[“”]", '"', text).lower().split())


def is_mit(text):
    said = words(text)
    return "permission is hereby granted, free of charge" in said and "without warranty of any kind" in said


def files(crate):
    """The license files in a crate's own folder, or in a LICENSES one."""
    folder = pathlib.Path(crate["manifest_path"]).parent
    out = []
    for entry in sorted(folder.iterdir()):
        if LICENSE_FILE.search(entry.name) and entry.suffix.lower() not in (".rs", ".toml", ".yml"):
            inside = sorted(p for p in entry.iterdir() if p.is_file()) if entry.is_dir() else [entry]
            out.extend((p.name, p.read_text(encoding="utf-8", errors="replace")) for p in inside)
    return out


def is_of(license_id, name, text):
    """Whether a file is the text of `license_id`."""
    said = words(text)
    return {
        "MIT": is_mit(text),
        "Zlib": "this software is provided 'as-is'" in said and "altered source versions" in said,
        "BSD-3-Clause": "redistributions in binary form must reproduce" in said,
        "BSL-1.0": "boost software license" in said,
        "Unlicense": "released into the public domain" in said,
        "0BSD": "permission to use, copy, modify, and/or distribute this software for any" in said,
        "Apache-2.0": "apache license" in said and "terms and conditions for use" in said,
        "WTFPL": "want to public license" in said,
        "Unicode": "unicode" in name.lower() or "unicode, inc" in said,
    }.get(license_id, False)


def texts(crate, lent):
    """What a crate asks to be passed on. `lent` is what others from the same
    repository ship: a few leave the file out of the crate."""
    given = crate["license"] or ""
    offered = set(re.split(r"\s+(?:OR|AND|WITH)\s+|\s*/\s*|[()]", given))
    # Data under a license of its own goes with whichever of the others.
    wanted = [["Unicode"]] if any(x.startswith("Unicode") for x in offered) else []
    wanted.insert(0, [x for x in CHOICE if x in offered] or [x for x in offered if x and not x.startswith("Unicode")])
    here = files(crate)
    out = []
    for choices in wanted:
        for source in (here, lent):
            match = next((text for one in choices for name, text in source if is_of(one, name, text)), None)
            if match:
                out.append(match)
                break
        else:
            fail(f"{crate['name']} {crate['version']} ({given}) has no text for {' or '.join(choices)}")
    # And what it says it was itself made from.
    out.extend(text for name, text in here if re.match(r"(?i)(third|notice)", name) and text not in out)
    return out


def tidy(text):
    """A license as it was written, without the spaces after its lines."""
    lines = [line.rstrip() for line in text.replace("\r\n", "\n").replace("\ufeff", "").split("\n")]
    return "\n".join(lines).strip("\n")


def repository(crate):
    # WezTerm's crates name the repository from before and after it moved.
    where = (crate["repository"] or crate["name"]).lower().rstrip("/")
    where = re.sub(r"(\.git|/tree/.*)$", "", where)
    return where.replace("/wez/wezterm", "/wezterm/wezterm")


def main():
    found = crates()
    shared = {}
    for crate in found:
        shared.setdefault(repository(crate), []).extend(files(crate))

    # The same words are printed once, for all that come with them.
    by_text = {}
    for crate in found:
        for text in texts(crate, shared[repository(crate)]):
            group = by_text.setdefault(words(text), (tidy(text), []))
            name = f"{crate['name']} {crate['version']}"
            if name not in group[1]:
                group[1].append(name)

    wide = max(len(f"{c['name']} {c['version']}") for c in found)
    out = [HEAD, "", "CRATES", ""]
    out += [f"{c['name']} {c['version']}".ljust(wide) + f"  {c['license']}" for c in found]
    out += ["", "", "BESIDES THE CRATES", ""]
    for what, where, text in BESIDES:
        out += [what, where, "", text, "", ""]
    out += ["THEIR LICENSES", ""]
    for text, names in sorted(by_text.values(), key=lambda g: g[1][0].lower()):
        out += ["", RULE]
        row = ""
        for name in names:
            if row and len(row) + len(name) + 2 > len(RULE):
                out.append(row + ",")
                row = name
            else:
                row = f"{row}, {name}" if row else name
        out += [row, RULE, "", text, ""]
    said = "\n".join(out).rstrip("\n") + "\n"
    (CLI / "NOTICES.txt").write_text(said, encoding="utf-8")
    print(f"cli/NOTICES.txt: {len(found)} crates, {len(by_text)} texts, {len(said.encode()) // 1024} KB")


if __name__ == "__main__":
    main()
