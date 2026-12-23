#!/usr/bin/env python3
# Copyright (c) 2026 Magnominus
#
# SPDX-License-Identifier: GPL-2.0-or-later
#
# src/md/c2sets.inc from MAME's segac2.cpp: python3 tools/mkc2sets.py segac2.cpp > src/md/c2sets.inc
# Only facts are taken: each set's name, parent, ROM sizes, places and checksums, switches and kind of controls.
import re, sys

text = open(sys.argv[1]).read()
ports = {}
for name, body in re.findall(r"INPUT_PORTS_START\( *(\w+) *\)(.*?)INPUT_PORTS_END", text, re.S):
    ports[name] = body


def switches(name, port):
    body, value = ports[name], 0xff
    base = re.search(r"PORT_INCLUDE\( *(\w+) *\)", body)
    if base:
        value = switches(base.group(1), port)
    part = re.search(r'PORT_(?:MODIFY|START)\("%s"\)(.*?)(?=PORT_MODIFY|PORT_START|$)' % port, body, re.S)
    for mask, default in re.findall(r"PORT_DIPNAME\( *(0x\w+), *(0x\w+)", part.group(1) if part else ""):
        value = value & ~int(mask, 16) | int(default, 16)
    return value


roms = dict(re.findall(r"ROM_START\( *(\w+) *\)(.*?)ROM_END", text, re.S))
kinds = {"twinsqua": "DIAL", "soniccar": "CAR", "wwmarine": "WHEEL", "ooparts": "OOPARTS", "pclub": "CLUB", "pclubjv2": "CLUB",
         "sonicpop": "POPCORN", "anpanman": "POPCORN", "sonicfgt": "LEVER"}
print("// Made by tools/mkc2sets.py.")
for name, parent, machine, inputs, init, turn in re.findall(
        r"^GAME\( *\d+, *(\w+), *(\w+), *(\w+), *(\w+), *\w+, *init_(\w+), *(ROT\d+)", text, re.M):
    region, sizes, out, last = None, {}, [], None
    for op, args in re.findall(r"^\s*(ROM_\w+)\((.*?)\)\s*(?://.*|/\*.*)?$", roms[name], re.M):
        a = [x.strip().strip('"') for x in args.split(",")]
        if op == "ROM_REGION":
            region = a[1]
            sizes[region] = int(a[0], 16)
        elif region not in ("maincpu", "upd"):
            continue
        elif op in ("ROM_LOAD16_BYTE", "ROM_LOAD"):
            last = (re.search(r"CRC\((\w+)\)", args).group(1), int(a[1], 16), int(a[2], 16), region, op)
            out.append(last)
        elif op == "ROM_RELOAD":
            out.append((last[0], int(a[0], 16), int(a[1], 16), region, last[4]))
        elif op == "ROM_COPY":
            source, to, size = int(a[1], 16), int(a[2], 16), int(a[3], 16)
            out += [(c, o - source + to, s, r, l) for c, o, s, r, l in out if r == region and source <= o < source + size]
        else:
            sys.exit(name + ": " + op)
    assert all((r == "maincpu") == (l == "ROM_LOAD16_BYTE") for _, _, _, r, l in out) and len(out) <= 8, name
    flags = []
    if machine != "segac":
        flags.append("C2_SPEECH")
    if machine == "pclub":
        flags.append("C2_CAMERA")
    if machine == "tfrceacjpb":
        flags.append("C2_WAYS")
    if init == "tfrceacb":
        flags.append("C2_NO_BANKS")
    if init == "ichirjbl":
        flags.append("C2_CONSTANT")
    if turn == "ROT270":
        flags.append("C2_TURNED")
    chip = "noprot" if init in ("tfrceacb", "ichirjbl", "pclub") else init
    print('{"%s", %s, "%s", %s, C2_%s, 0x%02x, 0x%02x, 0x%x,\n {%s}},' % (
        name, '"%s"' % parent if parent != "0" else "NULL", chip, " | ".join(flags) or "0", kinds.get(inputs, "JOY"),
        switches(inputs, "DSW"), switches(inputs, "COINAGE"), sizes.get("upd", 0),
        ", ".join("{0x%s, 0x%x, 0x%x, %d}" % (c, o, s, r == "upd") for c, o, s, r, _ in out)))
