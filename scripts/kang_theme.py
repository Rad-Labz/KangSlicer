#!/usr/bin/env python3
"""Recolours OrcaSlicer's sources and icons to the KangSlicer theme.

Run it again after merging a newer OrcaSlicer; files that are already recoloured stay as they are.
"""
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parent.parent

# OrcaSlicer colour -> KangSlicer colour. The dark map in StateColor.cpp is also read backwards and is
# applied repeatedly, so its colours must stay distinct: hence near-duplicates such as #000001/#000002.
ACCENT = {
    "009688": "FF2D9B", "009789": "FF2D9B", "00675B": "FF2D9A",   # accent, light / dark mode
    "26A69A": "FF5CB3", "008172": "FF5CB2", "52C7B8": "FF8FCA",   # hovered
    "BFE1DE": "FFC9E4", "223C3C": "3D1229",                       # accent at 25 %
    "E5F0EE": "FFE6F3", "283232": "2A0F1E",                       # accent at 10 %
}
DARK = {
    "2D2D31": "000001", "2D2D30": "000002", "36363C": "0D0D11", "36363B": "0D0D10", "36363D": "0D0D12",
    "242428": "0A0A0D", "333337": "15151A", "3E3E45": "1A1A21", "4D4D54": "2A2A33", "4C4C55": "2A2A34",
    "4A4A51": "33333D", "54545B": "2A2A32", "27272A": "2A2A30", "2D2D29": "2A2A2F",
}
RGB = [
    (r"\b0, ?150, ?136\b", "255, 45, 155"),
    (r"\b0, ?137, ?123\b", "201, 26, 116"),
    (r"\b(?:38, ?166, ?154|48, ?221, ?112)\b", "255, 92, 179"),
    (r"\b0x00, ?0x96, ?0x88\b", "0xFF, 0x2D, 0x9B"),
    (r"\b0, 0\.588, 0\.533\b", "1.f, 0.176f, 0.608f"),
]


def mapper(table):
    pattern = re.compile(r"(#|0x)(" + "|".join(table) + r")(?![0-9A-Fa-f])", re.I)
    return lambda text: pattern.sub(lambda m: m[1] + table[m[2].upper()], text)


def recolour(folder, suffixes, *steps):
    changed = 0
    for path in sorted((ROOT / folder).rglob("*")):
        if path.suffix not in suffixes or not path.is_file():
            continue
        old = path.read_bytes().decode("utf-8", "surrogateescape")
        new = old
        for step in steps:
            new = step(new)
        if new != old:
            path.write_bytes(new.encode("utf-8", "surrogateescape"))
            changed += 1
    print(f"{folder}: {changed} files changed")


def rgb(text):
    for pattern, value in RGB:
        text = re.sub(pattern, value, text)
    return text


if __name__ == "__main__":
    recolour("src/slic3r", {".cpp", ".hpp"}, mapper({**ACCENT, **DARK}), rgb)
    recolour("resources/web", {".css", ".html", ".js", ".svg"}, mapper({**ACCENT, **DARK}), rgb)
    recolour("resources/images", {".svg"}, mapper({**ACCENT, "2D2D31": "000001"}))
