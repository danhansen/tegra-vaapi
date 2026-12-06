#!/usr/bin/env python3
"""Import VP8 default probabilities from the pinned BSD-licensed libvpx source."""

import argparse
import hashlib
from pathlib import Path
import re

SOURCES = (
    ("default_coef_probs.h", "65f3e309ce3435c4fbd2aaaf1ebcd4cebdb7c863eb7df699934cef95bc0c5829", (
        ("default_coef_probs", "coefficients", 1056),
    )),
    ("vp8_entropymodedata.h", "ab8a3b098b24f67da0851b6b93c6a460629d83048e041d91125ea993dfad8e8d", (
        ("vp8_ymode_prob", "luma_mode", 4),
        ("vp8_uv_mode_prob", "chroma_mode", 3),
    )),
    ("entropymv.c", "e3e701a2a35ca866826cc434ce416bf91548240776f5a48ca24038f4bea182e7", (
        ("vp8_default_mv_context", "motion", 38),
    )),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sources", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    lines = [
        "// SPDX-License-Identifier: BSD-3-Clause",
        "// Copyright (c) 2010, The WebM Project authors. All rights reserved.",
        "// Numeric tables from libvpx 9b75f381cfc0482c7ccde92ca0fc83773706b0c5.",
        "// See third_party/libvpx/LICENSE and tools/import-vp8-default-probabilities.py.",
    ]
    for filename, checksum, tables in SOURCES:
        data = (args.sources / filename).read_bytes()
        if hashlib.sha256(data).hexdigest() != checksum:
            raise ValueError(f"unexpected libvpx revision for {filename}")
        source = re.sub(r"/\*.*?\*/|//[^\n]*", "", data.decode(), flags=re.S)
        for original, name, count in tables:
            body = re.search(rf"\b{original}\b[^;={{}}]*=\s*\{{(.*?)\}}\s*;", source, re.S)[1]
            values = [int(value) for value in re.findall(r"\b\d+\b", body)]
            if len(values) != count or not all(1 <= value <= 255 for value in values):
                raise ValueError(f"unexpected probability dimensions for {original}")
            lines.extend(("", f"constexpr std::array<unsigned char, {count}> {name}{{"))
            for offset in range(0, count, 16):
                lines.append("    " + ", ".join(str(value) for value in values[offset:offset + 16]) + ",")
            lines.append("};")
    args.output.write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
