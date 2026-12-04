#!/usr/bin/env python3
"""Generate the real assets/map_offsets.h and assets/gfx_offsets.h for the
native/Android port.

This faithfully reproduces the EXTRACT-mode offset generation of the upstream
C++ tool `tools/src/asset_processor` (see its main.cpp / offsets.cpp), but in
Python so it can run without a C++/CMake toolchain.

How the upstream tool computes offsets (EXTRACT mode, USA variant):
  * It reads every *.json in the assets/ folder, sorted by name.
  * For each config it walks the asset list in order, tracking a per-config
    `currentOffset` (initially 0). An entry {"offsets": {"<VARIANT>": N}} sets
    currentOffset = N for that variant (only if the variant key is present).
  * An entry {"calculateOffsets": "<name>.inc", "start": S} opens an
    OffsetCalculator whose baseOffset = S + currentOffset. From then on every
    asset entry with a "path" (whose "variants" list, if any, contains the
    variant) emits `#define offset_<symbol> 0x<start - baseOffset>`, where:
        - start   = asset["start"] + currentOffset
            (or asset["starts"][variant] if "start" is absent)
        - symbol  = double-stem of the asset path filename
            (strips two extensions, e.g. foo.4bpp.lz -> foo)
  * Because both baseOffset and each asset start carry +currentOffset, the
    variant offset cancels out and each emitted offset is simply
    asset_start - block_start, taken straight from the config. The ROM itself
    never influences the offset values -- it only exists so the upstream tool
    can extract binary segments. Hence this script needs no ROM.

The emitted value is what the decompiled game expects (the game is built against
exactly these defines by the upstream toolchain).
"""
import json
import os
import sys
from pathlib import Path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS_DIR = os.path.join(ROOT, "assets")
VARIANT = "USA"

# Default output targets (native build + Android JNI tree).
DEFAULT_OUT = [
    os.path.join(ROOT, "build", "native", "assets"),
    os.path.join(ROOT, "android", "app", "src", "main", "cpp", "assets"),
]


def double_stem(path_str):
    """Reproduce std::filesystem::path::stem() called twice on the filename."""
    p = Path(path_str)
    return p.stem.stem if hasattr(p.stem, "stem") else Path(p.stem).stem


def load_configs():
    """Return sorted list of (filename, parsed json) for every .json in assets/."""
    out = []
    for name in sorted(os.listdir(ASSETS_DIR)):
        if not name.endswith(".json"):
            continue
        with open(os.path.join(ASSETS_DIR, name), "r", encoding="utf-8") as f:
            out.append((name, json.load(f)))
    return out


def generate(out_dirs):
    configs = load_configs()
    # header base name -> {symbol: offset}
    tables = {}

    for cfg_name, assets in configs:
        if not isinstance(assets, list):
            continue
        current_offset = 0
        calculator = None  # base offset of the active calculateOffsets block

        for asset in assets:
            if not isinstance(asset, dict):
                continue

            if "offsets" in asset and VARIANT in asset["offsets"]:
                current_offset = asset["offsets"][VARIANT]
                continue

            if "calculateOffsets" in asset:
                # Open a new offset table. baseOffset = start + currentOffset.
                base = asset["start"] + current_offset
                header = asset["calculateOffsets"].replace(".inc", ".h")
                if header.endswith(".h"):
                    header = header[:-2]
                tables.setdefault(header, {})
                calculator = (header, base)
                continue

            if "path" in asset:
                # Skip assets not used in this variant.
                if "variants" in asset and VARIANT not in asset["variants"]:
                    continue
                if calculator is None:
                    continue
                header, base = calculator
                if "start" in asset:
                    start = asset["start"] + current_offset
                else:
                    start = asset["starts"][VARIANT] + current_offset
                # Reproduce BaseAsset::getSymbol(): double-stem of the path
                # filename. DungeonMapAsset overrides this to use asset["name"].
                atype = asset.get("type")
                if atype == "dungeon_map":
                    symbol = asset["name"]
                else:
                    symbol = double_stem(asset["path"])
                offset = start - base
                tables[header].setdefault("offset_" + symbol, offset)

    # Write headers to every requested output directory.
    written = {}
    for d in out_dirs:
        os.makedirs(d, exist_ok=True)
        for header, sym_table in sorted(tables.items()):
            path = os.path.join(d, header + ".h")
            with open(path, "w", encoding="utf-8") as f:
                f.write("/* " + header +
                        " -- AUTO-GENERATED by port/gen_offsets_real.py. DO NOT EDIT.\n"
                        " * Real offsets computed from assets/*.json (USA variant),\n"
                        " * reproducing tools/src/asset_processor EXTRACT-mode output. */\n"
                        "#ifndef PORT_ASSETS_" + header.replace(".", "_").upper() + "_H\n"
                        "#define PORT_ASSETS_" + header.replace(".", "_").upper() + "_H\n\n")
                for sym in sorted(sym_table):
                    f.write("#define %s 0x%x\n" % (sym, sym_table[sym]))
                f.write("\n#endif // PORT_ASSETS_" +
                        header.replace(".", "_").upper() + "_H\n")
        written[d] = sum(len(t) for t in tables.values())

    return tables, written


def main():
    out_dirs = sys.argv[1:] or DEFAULT_OUT
    tables, written = generate(out_dirs)
    for header, sym_table in sorted(tables.items()):
        print("== %s: %d offsets" % (header, len(sym_table)))
    for d, n in written.items():
        print("wrote %d offsets -> %s" % (n, d))
    return 0


if __name__ == "__main__":
    sys.exit(main())
