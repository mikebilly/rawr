#!/usr/bin/env python3
"""Rawr 17U fork: release notes = the tag message's first line, then the CHANGELOG.md section of this version
("## <name>", unwrapped so GitHub does not break lines mid-sentence), then .github/release-footer.md.
A section heading also matches when it starts with <name> and a space ("## Unreleased (on the debug build ...)").
Usage: release_notes.py <name> <tag message file> [--no-footer] > notes.md
The debug build (debug.yml) uses: release_notes.py Unreleased <header file> --no-footer
Right after a release there is no Unreleased section: the debug notes then carry the latest release's section, so
the debug page (and its notification e-mail) never comes out empty."""
import re
import sys

name, tag_msg_file = sys.argv[1], sys.argv[2]
footer = "--no-footer" not in sys.argv[3:]
tag_msg = open(tag_msg_file, encoding="utf-8").read().strip()
summary = tag_msg.splitlines()[0] if tag_msg else ""

def read_section(match):
    lines, inside, found = [], False, None
    for line in open("CHANGELOG.md", encoding="utf-8").read().splitlines():
        if line.startswith("## "):
            if inside:
                break
            heading = line[3:].strip()
            inside = match(heading)
            if inside:
                found = heading
            continue
        if inside:
            lines.append(line)
    return found, lines


_, section = read_section(lambda h: h == name or h.startswith(name + " "))
if section and name == "Unreleased":
    # new since the last release: say what the debug build sits on, with that release's page for the rest
    latest, _ = read_section(lambda h: h != "Unreleased" and not h.startswith("Unreleased "))
    if latest:
        while section and not section[-1].strip(): section.pop()
        section = section + ["", f"Also in this build: everything in {latest} "
                             f"(https://github.com/utalpt/rawr/releases/tag/v{latest})."]
elif not section and name == "Unreleased":
    # nothing new since the last release: the debug build is that release, say so and carry its notes
    latest, section = read_section(lambda h: True)
    if latest:
        section = [f"Nothing new since {latest}: this build has the same changes as that release."] + section

# Join wrapped lines: a new block starts at a blank line, a heading or a list item.
out = []
for line in section:
    new_block = line == "" or line.startswith("#") or re.match(r"^\s*[-*] ", line)
    if out and not new_block and out[-1] != "" and not out[-1].startswith("#"):
        out[-1] = out[-1].rstrip() + " " + line.strip()
    else:
        out.append(line)
body = "\n".join(out).strip()

parts = []
if summary:
    parts.append(summary)
if body:
    parts.append("## What's new\n\n" + body)
elif len(tag_msg.splitlines()) > 1:
    parts.append(tag_msg)  # no CHANGELOG section: the whole tag message, as before
else:
    sys.stderr.write(f"warning: no CHANGELOG.md section '## {name}'\n")
if footer:
    parts.append(open(".github/release-footer.md", encoding="utf-8").read().strip())
print("\n\n".join(parts))
