#!/usr/bin/env python3
"""Gzip-compress ui/index.html into a PROGMEM byte array header ui_html.h."""

import gzip
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "ui" / "index.html"
DST = ROOT / "ui_html.h"


def main() -> None:
    raw = SRC.read_bytes()
    compressed = gzip.compress(raw, compresslevel=9)

    hex_bytes = ", ".join(f"0x{b:02x}" for b in compressed)
    lines = [
        "#pragma once",
        "#include <pgmspace.h>",
        "",
        f"const size_t UI_HTML_GZ_LEN = {len(compressed)};",
        "const uint8_t UI_HTML_GZ[] PROGMEM = {",
        f"  {hex_bytes}",
        "};",
        "",
    ]
    DST.write_text("\n".join(lines), encoding="utf-8")
    print(f"Generated {DST.name}: {len(raw)} bytes -> {len(compressed)} bytes gzipped")


if __name__ == "__main__":
    main()
