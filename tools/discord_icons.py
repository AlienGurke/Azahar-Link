#!/usr/bin/env python3
"""Azahar Link: makes src/citra_qt/discord_icons.h, the table "game title -> icon" for the
Discord status, from ninstar's Rich Presence U database (ODbL 1.0):

    git clone --depth 1 https://github.com/ninstar/Rich-Presence-U-DB
    python3 tools/discord_icons.py Rich-Presence-U-DB > src/citra_qt/discord_icons.h

Only names are taken over; the pictures stay there, Discord loads them from there."""
import csv
import os
import sys
import unicodedata


def key(title):
    """as IconKey() in discord_impl.cpp: letters and digits only, without accents and case"""
    title = title.replace("\u2122", "").replace("\u00ae", "").replace("\u00a9", "")
    return "".join(c for c in unicodedata.normalize("NFKD", title).casefold() if c.isalnum())


root = sys.argv[1]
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
// (https://github.com/ninstar/Rich-Presence-U-DB), Open Database License (ODbL) 1.0.

#pragma once

#include <array>
#include <string_view>
#include <utility>

namespace DiscordRPC {
""")
print(f"inline constexpr std::array<std::pair<std::u16string_view, const char*>, {len(table)}> GAME_ICONS{{{{")
for title, name in sorted(table.items()):
    text = "".join(c if ord(c) < 128 else "".join(f"\\u{u:04x}" for u in memoryview(c.encode("utf-16-le")).cast("H")) for c in title)
    print(f'    {{u"{text}", "{name}"}},')
print("""}};

} // namespace DiscordRPC""")
