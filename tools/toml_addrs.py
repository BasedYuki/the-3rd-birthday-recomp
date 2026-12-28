"""The per-release game addresses of versions/*.toml, for the runtime and for codegen.

    python tools/toml_addrs.py --table versions build/<game>/game_addrs.h
        One C table with every release's [addresses] and [hooks]. ADDR_<NAME> / HOOK_<NAME> read
        the row of the release that is running (g_game, chosen in driver.c by the fingerprint of
        image.bin: [eboot] image_size / image_fnv), so one executable runs them all. A name that
        a release doesn't have is 0 there. PATCH_<NAME> = index in [patches], the same for all.
    python tools/toml_addrs.py --hooks versions/ULUS10567.toml
        The list codegen takes, for one release: hook addresses and the instruction patches as
        p<index>@<address>=<word>.
"""

import glob
import os
import sys
import tomllib

DEFAULT = "ULUS10567"      # first row: used for a program that is none of the known ones


def load(path):
    with open(path, "rb") as f:
        return tomllib.load(f)


def hooks(path):
    data = load(path)
    items = ["0x%08x" % v for v in data.get("hooks", {}).values()]
    for i, words in enumerate(data.get("patches", {}).values()):
        for aw in words:
            addr, word = (int(x, 16) for x in aw.split("="))
            items.append("p%d@0x%08x=0x%08x" % (i, addr, word))
    print(",".join(items))


def table(versions, out):
    games = [load(p) for p in sorted(glob.glob(os.path.join(versions, "*.toml")))]
    games.sort(key=lambda g: g["disc"]["disc_id"] != DEFAULT)
    if not games or games[0]["disc"]["disc_id"] != DEFAULT:
        sys.exit(f"toml_addrs: no {DEFAULT}.toml in {versions}")
    patches = list(games[0].get("patches", {}))
    for g in games:                        # the flags in game.dll are found by index
        if list(g.get("patches", {})) != patches:
            sys.exit(f"toml_addrs: [patches] of {g['disc']['disc_id']} differ from {DEFAULT}'s (names or order)")
    fields = [(sec, pre, n) for sec, pre in (("addresses", "ADDR"), ("hooks", "HOOK"))
              for n in dict.fromkeys(n for g in games for n in g.get(sec, {}))]
    lines = ["/* Generated from versions/*.toml by tools/toml_addrs.py -- do not edit. */",
             "#pragma once", "#include <stdint.h>", "typedef struct {",
             "    const char *disc_id, *name;", "    uint32_t image_size; uint64_t image_fnv;   /* image.bin: bytes, FNV-1a 64 */"]
    lines += [f"    uint32_t {pre.lower()}_{n};" for _, pre, n in fields]
    lines += ["} GameAddrs;", "extern const GameAddrs k_games[], *g_game;   /* driver.c; g_game: the one running */",
              f"#define GAME_COUNT {len(games)}"]
    lines += [f"#define {pre}_{n.upper()} (g_game->{pre.lower()}_{n})" for _, pre, n in fields]
    lines += [f"#define PATCH_{n.upper()} {i}" for i, n in enumerate(patches)]
    lines += [f"#define PATCH_COUNT {len(patches)}", "#ifdef GAME_ADDRS_TABLE", "const GameAddrs k_games[] = {"]
    for g in games:
        d, e = g["disc"], g["eboot"]
        lines += [f'    {{ .disc_id = "{d["disc_id"]}", .name = "{d["disc_id"]} ({d["region"]}, version {d["disc_version"]})",',
                  f'      .image_size = {e["image_size"]}u, .image_fnv = 0x{e["image_fnv"]}ull,']
        lines += [f"      .{pre.lower()}_{n} = 0x{g[sec][n]:08X}u," for sec, pre, n in fields if n in g.get(sec, {})]
        lines.append("    },")
    lines += ["};", "const GameAddrs *g_game = &k_games[0];", "#endif"]
    with open(out, "w") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if "--hooks" in sys.argv:
        hooks(args[0])
    elif "--table" in sys.argv:
        table(args[0], args[1])
    else:
        sys.exit(__doc__)
