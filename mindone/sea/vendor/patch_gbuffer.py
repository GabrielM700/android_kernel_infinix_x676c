#!/usr/bin/env python3
"""Make the vendor's libraries reserve enough memory for the GraphicBuffer of this ROM.

usage: patch_gbuffer.py <lib64 of the vendor> <where the changed libraries go>

MediaTek's and Xiaomi's libraries come from Android 13, where an android::GraphicBuffer has 256
bytes: they ask for that much and then call its constructor in libui.so. The libui.so of this
vendor is from a newer Android, its object has 3376 bytes (there is a DependencyMonitor inside
now) and the constructor fills them all. So every such buffer wipes 3 kB of somebody else's
memory. The camera makes them when electronic stabilization (Vidhance) starts: the sensor's
settings turn into zeros (SET_IMGO Invalid Para), no picture arrives, and the service dies.

The size comes from the code that was built together with that libui.so, libcodec2_vndk.so. All
else in the object that the old libraries touch is where it was. Changes one number per place.
"""
import os, re, struct, subprocess, sys

OLD, CTOR, NEW = 0x100, re.compile(r"_ZN7android13GraphicBufferC[12]E"), "_Znwm"


def run(*a):
    return subprocess.run(a, check=True, capture_output=True, text=True).stdout


def places(path):
    """(file offset of the instruction with the size, size) for every new GraphicBuffer(...)"""
    data = open(path, "rb").read()
    got = {}
    for m in re.finditer(r"^\s*([0-9a-f]+)\s+[0-9a-f]+\s+R_AARCH64_JUMP_SLOT\s+[0-9a-f]+\s+(\S+)",
                         run("llvm-readelf", "-rW", path), re.M):
        got[int(m[1], 16)] = m[2]
    sect = {m[1]: [int(x, 16) for x in m.groups()[1:]] for m in re.finditer(
        r"\] (\S+)\s+\S+\s+([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+)", run("llvm-readelf", "-SW", path))}

    def words(name):
        va, off, size = sect[name]
        return va, off, struct.unpack_from(f"<{size // 4}I", data, off)

    va, _, w = words(".plt")
    plt = {}
    for i in range(len(w) - 1):         # adrp x16; ldr x17, [x16, #n]
        if w[i] & 0x9F00001F == 0x90000010 and w[i + 1] & 0xFFC003FF == 0xF9400211:
            page = (w[i] >> 5 & 0x7FFFF) << 2 | w[i] >> 29 & 3
            page -= (page >> 20) << 21
            pc = va + i * 4
            name = got.get((pc & ~0xFFF) + (page << 12) + (w[i + 1] >> 10 & 0xFFF) * 8)
            plt[pc] = name
            if i and w[i - 1] == 0xD503245F:    # bti c
                plt[pc - 4] = name
    va, off, w = words(".text")

    def called(i):
        if w[i] >> 26 != 0x25:
            return None
        d = w[i] & 0x3FFFFFF
        return plt.get(va + (i + d - ((d >> 25) << 26)) * 4, "?")

    found, seen = [], 0
    for i in range(len(w)):
        if not CTOR.match(called(i) or ""):
            continue
        seen += 1
        new = next((k for k in range(i - 1, max(i - 90, 0), -1) if called(k) == NEW), None)
        if new is None:
            continue                    # not on the heap, or made by somebody else
        for k in range(new - 1, max(new - 20, 0), -1):
            if w[k] & 0xFFE0001F == 0x52800000:         # mov w0, #size
                found.append((off + k * 4, w[k] >> 5 & 0xFFFF))
                break
            # nothing else may put a value in x0, or jump
            if w[k] & 0x1F == 0 and w[k] & 0x1C000000 in (0x10000000, 0x14000000) or w[k] >> 26 == 0x25:
                sys.exit(f"{path}: size not found before {va + new * 4:#x}")
    return found, seen


if len(sys.argv) != 3:
    sys.exit(__doc__)
src, dst = sys.argv[1:]
sizes = {s for _, s in places(f"{src}/libcodec2_vndk.so")[0]}
if len(sizes) != 1 or max(sizes) <= OLD:
    sys.exit(f"libcodec2_vndk.so reserves {[hex(s) for s in sizes]}: nothing to do here")
size = sizes.pop()
os.makedirs(dst, exist_ok=True)
for name in sorted(os.listdir(src)):
    path = f"{src}/{name}"
    if os.path.islink(path) or not name.endswith(".so") or name == "libui.so":
        continue
    data = bytearray(open(path, "rb").read())
    if b"_ZN7android13GraphicBufferC" not in data:
        continue
    found, seen = places(path)
    todo = {at for at, s in found if s == OLD}
    for at in todo:
        struct.pack_into("<I", data, at, 0x52800000 | size << 5)
    print(f"{name}: {seen} constructor calls, {len(todo)} places from {OLD:#x} to {size:#x}"
          f"{'' if seen == len(found) else ', THE OTHERS HAVE TO BE LOOKED AT'}")
    if todo:
        open(f"{dst}/{name}", "wb").write(data)
