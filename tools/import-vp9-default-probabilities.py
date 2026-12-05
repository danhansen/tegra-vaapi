#!/usr/bin/env python3
"""Import only the VP9 default tables from the pinned libvpx reference source."""

import argparse
import hashlib
from pathlib import Path
import re

SOURCES = {
    "vp9_entropy.c": ("e8cb9feae0a5792d4f0f9517348f55a93ccbb9dd55cbd208202e654f43017b8a", [
        (f"default_coef_probs_{size}x{size}", f"coeff_{size}", 396) for size in (4, 8, 16, 32)
    ]),
    "vp9_entropymode.c": ("2aa4b84e51c685e064b840c4e83b4d231adb6f956295f3c1d8a9abfa1a200082", [
        ("vp9_kf_y_mode_prob", "key_y_mode", 900),
        ("vp9_kf_uv_mode_prob", "key_uv_mode", 90),
        ("vp9_kf_partition_probs", "key_partitions", 48),
        ("default_partition_probs", "inter_partitions", 48),
        ("default_if_y_probs", "inter_y_mode", 36),
        ("default_if_uv_probs", "inter_uv_mode", 90),
        ("default_inter_mode_probs", "inter_mode", 21),
        ("default_intra_inter_p", "intra_inter", 4),
        ("default_comp_inter_p", "compound_inter", 5),
        ("default_comp_ref_p", "compound_reference", 5),
        ("default_single_ref_p", "single_reference", 10),
        ("default_tx_probs", "transform", 12),
        ("default_skip_probs", "skip", 3),
        ("default_switchable_interp_prob", "interpolation", 8),
    ]),
    "vp9_entropymv.c": ("c14f71b6e3f9c8c3bd2f20c11ade11dd82ea6214adf84409c484d16079608915", [
        ("default_nmv_context", "motion", 69),
    ]),
}

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("sources", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()
lines = [
    "// SPDX-License-Identifier: BSD-3-Clause",
    "// Copyright (c) 2010, The WebM Project authors. All rights reserved.",
    "// Numeric tables from libvpx 9b75f381cfc0482c7ccde92ca0fc83773706b0c5.",
    "// See third_party/libvpx/LICENSE and tools/import-vp9-default-probabilities.py.",
]
for filename, (checksum, tables) in SOURCES.items():
    source = (args.sources / filename).read_bytes()
    if hashlib.sha256(source).hexdigest() != checksum:
        raise SystemExit(f"unexpected libvpx source revision for {filename}")
    text = re.sub(r"/\*.*?\*/|//[^\n]*", "", source.decode(), flags=re.S)
    for source_name, dest_name, count in tables:
        body = re.search(r"\b" + source_name + r"\b[^;={}]*=\s*\{(.*?)\};", text, re.S)[1]
        values = [int(value) for value in re.findall(r"\b\d+\b", body)]
        if len(values) != count or not all(1 <= value <= 255 for value in values):
            raise SystemExit(f"unexpected probability dimensions for {source_name}")
        lines.extend(("", f"constexpr std::array<unsigned char, {count}> {dest_name}{{"))
        for offset in range(0, count, 16):
            lines.append("    " + ", ".join(str(value) for value in values[offset:offset + 16]) + ",")
        lines.append("};")
args.output.write_text("\n".join(lines) + "\n")
