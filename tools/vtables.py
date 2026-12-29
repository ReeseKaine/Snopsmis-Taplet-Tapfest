#!/usr/bin/env python3
"""vtables.py LIB.so ClassName...  -- print the vtable(s) of a C++ class in a stripped ARM64 .so
(typeinfo name string -> typeinfo object -> vtable, through the RELATIVE relocations)."""
import sys, subprocess, re
lib = sys.argv[1]
data = open(lib, 'rb').read()
rel = {}
for line in subprocess.run(['readelf', '-rW', lib], capture_output=True, text=True).stdout.splitlines():
    p = line.split()
    if len(p) >= 4 and p[2] == 'R_AARCH64_RELATIVE':
        rel[int(p[0], 16)] = int(p[3], 16)
by_val = {}
for off, val in rel.items():
    by_val.setdefault(val, []).append(off)
for cls in sys.argv[2:]:
    mangled = (str(len(cls)) + cls).encode() + b'\0'
    pos = 0
    while True:
        s = data.find(mangled, pos)
        if s < 0: break
        pos = s + 1
        if data[s - 1] != 0 and not chr(data[s - 1]).isdigit(): pass
        for ti_name_slot in by_val.get(s, []):
            ti = ti_name_slot - 8
            for vt_slot in by_val.get(ti, []):
                vt = vt_slot + 8
                fns = []
                i = 0
                while vt + 8 * i in rel and i < 64:
                    fns.append(rel[vt + 8 * i]); i += 1
                print(f"{cls}: typeinfo {ti:#x} vtable {vt:#x}")
                print('   ' + ' '.join(f"{i * 8:#x}:{f:#x}" for i, f in enumerate(fns)))
