#!/usr/bin/env python3
"""Azahar Link: makes src/citra_qt/discord_icons.h, the tables for the game icons in the Discord
status, from two public collections:

    git clone --depth 1 https://github.com/ninstar/Rich-Presence-U-DB
    git clone --depth 1 --filter=blob:none --no-checkout https://github.com/ghost-land/3dsdb
    python3 tools/discord_icons.py Rich-Presence-U-DB 3dsdb > src/citra_qt/discord_icons.h

Only names and title ids are taken over; the pictures stay there, Discord loads them from there
(at the revision used here, so later changes there do not break the addresses; short: Discord takes
at most 128 characters)."""
import csv
import os
import re
import subprocess
import sys
import unicodedata


def key(title):
    """as IconKey() in discord_impl.cpp: letters and digits only, without accents and case"""
    title = title.replace("\u2122", "").replace("\u00ae", "").replace("\u00a9", "")
    return "".join(c for c in unicodedata.normalize("NFKD", title).casefold() if c.isalnum())


def git(repo, *args):
    return subprocess.run(["git", "-C", repo, *args], check=True, capture_output=True, text=True).stdout


root, icons = sys.argv[1:3]
have = {f.lower() for f in os.listdir(root + "/titles/ctr")}
table = {}
with open(root + "/titles/ctr.csv", encoding="utf-8-sig") as f:
    for row in csv.DictReader(f):
        files = {r: f"{row['ID']}.{r.lower()}.jpg" for r in ("US", "EU", "JP")}
        files = {r: n for r, n in files.items() if n.lower() in have}
        if not files:
            continue
        for region in ("US", "EU", "JP"):
            title = key(row[region + " TITLE"] or "")
            if title:
                table.setdefault(title, files.get(region) or next(iter(files.values())))
print("""// Made by tools/discord_icons.py - do not edit.
// Game titles and icon names from ninstar's Rich Presence U database
// (https://github.com/ninstar/Rich-Presence-U-DB), Open Database License (ODbL) 1.0; title ids
// of the icons in ghost-land's 3DS-dB (https://github.com/ghost-land/3dsdb), GPL-3.0.

#pragma once

#include <array>
#include <string_view>
#include <utility>
#include "common/common_types.h"

namespace DiscordRPC {
""")
print(f'''inline constexpr const char* GAME_ICONS_URL =
    "https://raw.githubusercontent.com/ninstar/Rich-Presence-U-DB/{git(root, "rev-parse", "--short=12", "HEAD").strip()}/"
    "titles/ctr/";
inline constexpr const char* TITLE_ICONS_URL =
    "https://raw.githubusercontent.com/ghost-land/3dsdb/{git(icons, "rev-parse", "--short=12", "HEAD").strip()}/db/3ds/";
''')
print(f"inline constexpr std::array<std::pair<std::u16string_view, const char*>, {len(table)}> GAME_ICONS{{{{")
for title, name in sorted(table.items()):
    text = "".join(c if ord(c) < 128 else "".join(f"\\u{u:04x}" for u in memoryview(c.encode("utf-16-le")).cast("H")) for c in title)
    print(f'    {{u"{text}", "{name}"}},')
print("}};\n")
found = {}
for path in git(icons, "ls-tree", "-r", "--name-only", "HEAD", "db/3ds").splitlines():
    m = re.fullmatch(r"db/3ds/(.+)/00040000([0-9A-F]{8})/icon\.jpg", path)
    if m:
        found[int(m[2], 16)] = m[1]
folders = sorted(set(found.values()))
print(f"inline constexpr std::array<const char*, {len(folders)}> TITLE_ICON_FOLDERS{{{{")
for folder in folders:
    print(f'    "{folder}",')
print("}};\n")
print("""// the low half of a title id 00040000XXXXXX00: XXXXXX and, in place of 00, the folder; sorted""")
print(f"inline constexpr std::array<u32, {len(found)}> TITLE_ICONS{{{{")
values = [f"0x{(tid & 0xFFFFFF00) | folders.index(folder):08X}" for tid, folder in sorted(found.items()) if not tid & 0xFF]
assert len(values) == len(found) and len(folders) < 256
for i in range(0, len(values), 8):
    print("    " + ", ".join(values[i : i + 8]) + ",")
print("""}};

} // namespace DiscordRPC""")
