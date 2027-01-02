#!/usr/bin/env python3
"""Let apps ask the camera of the sea for electronic video stabilization.

usage: patch_eis.py libmtkcam_metastore.so new.so

The vendor's camera service does as told when an app sets Android's
control.videoStabilizationMode: the sensor side measures the motion of the picture (LMV) and
the picture is cropped and moved against it. But the list of modes that it shows to apps has
only OFF, for all cameras, because Xiaomi's own camera app asks in another way. So no other
app offers it. This adds ON to that list, unless persist.vendor.camera.eis.enable is 0; the
vendor's build.prop has it at 1.

There is no room between the instructions, but right behind is the code that logs a failed
update of that entry, which cannot fail. The new instructions go there.
"""
import struct, subprocess, sys

SYM = "constructCustStaticMetadata_COMMON_FEATURE_COMMON"
PROP = b"persist.vendor.camera.eis.enable\0"


def run(*a):
    return subprocess.run(a, check=True, capture_output=True, text=True).stdout


if len(sys.argv) != 3:
    sys.exit(__doc__)
src, dst = sys.argv[1:]
data = bytearray(open(src, "rb").read())
asm = {}
for line in run("llvm-objdump", "-d", "--no-show-raw-insn", f"--disassemble-symbols={SYM}", src).splitlines():
    adr, _, rest = line.partition(":")
    if line.startswith(" ") and rest:
        asm[int(adr, 16)] = " ".join(rest.split("//")[0].split())
plt = {}
for line in run("llvm-objdump", "-d", "-j", ".plt", "--no-show-raw-insn", src).splitlines():
    if line.endswith("@plt>:"):
        plt[line.split("<")[1][:-len("@plt>:")]] = int(line.split()[0], 16)
push = plt["_ZN5NSCam9IMetadata6IEntry9push_backERKhNS_9Type2TypeIhEE"]
prop = plt["property_get_int32"]

# the entry, tag 0x1001a, with its only value
at = [a for a in sorted(asm) if asm[a].startswith("mov w1, #0x1a") and
      any(asm[a + d].startswith("movk w1, #0x1,") for d in (4, 8, 12))]
if len(at) != 1:
    sys.exit("the list of modes was not found once")
a = at[0]
while not asm[a].startswith("strb wzr, [sp, #0x20]"):
    a += 4
want = ["strb wzr, [sp, #0x20]", f"bl {push:#x}", "sub x0, x29, #0x50", "bl ", "mov w1, w0",
        "sub x2, x29, #0x50", "mov x0, x19", "bl ", "cbz w0, "]
for i, w in enumerate(want):
    if not asm[a + i * 4].startswith(w):
        sys.exit(f"{a + i * 4:#x}: {asm[a + i * 4]}, expected {w}")
back = a + 3 * 4                # where the new instructions return to
hook = a + 2 * 4                # "sub x0, x29, #0x50", done over there
fail = a + 8 * 4                # cbz w0, good
good = int(asm[fail].split()[2], 16)
cave = fail + 4
# nobody may jump into the room that gets used
for b, t in asm.items():
    f = t.split()
    if f[0] in ("b", "bl") or f[0].startswith(("b.", "cb", "tb")):
        to = next((int(x, 16) for x in f if x.startswith("0x")), 0)
        if cave <= to < good and not cave <= b < good:
            sys.exit(f"{b:#x} jumps to {to:#x}")


def b(pc, to, link=False):
    return (0x94000000 if link else 0x14000000) | ((to - pc) >> 2 & 0x3ffffff)


code = []
pc = lambda: cave + 4 * len(code)
code.append(None)                                       # adr x0, name
code.append(0x52800021)                                 # mov w1, #1
code.append(b(pc(), prop, True))                        # bl property_get_int32
code.append(0x34000000 | (6 << 5))                      # cbz w0, +6
code.append(0x52800028)                                 # mov w8, #1
code.append(0x390083e8)                                 # strb w8, [sp, #0x20]
code.append(0xd10143a0)                                 # sub x0, x29, #0x50
code.append(0x910083e1)                                 # add x1, sp, #0x20
code.append(b(pc(), push, True))                        # bl push_back
code.append(0xd10143a0)                                 # sub x0, x29, #0x50
code.append(b(pc(), back))                              # b back
off = pc() - cave
code[0] = 0x10000000 | (off >> 2 << 5)
blob = b"".join(struct.pack("<I", c) for c in code) + PROP + b"\0" * (-len(PROP) % 4)
if cave + len(blob) > good:
    sys.exit("no room")
# addresses and offsets in the file are the same in this library
for line in run("llvm-readelf", "-lW", src).splitlines():
    f = line.split()
    if f[:1] == ["LOAD"] and int(f[2], 16) <= a < int(f[2], 16) + int(f[5], 16):
        if f[1] != f[2] and int(f[1], 16) != int(f[2], 16):
            sys.exit("addresses differ from offsets")
data[cave:cave + len(blob)] = blob
struct.pack_into("<I", data, hook, b(hook, cave))
struct.pack_into("<I", data, fail, b(fail, good))
open(dst, "wb").write(data)
print(f"{hook:#x} -> {cave:#x}, {len(blob)} bytes, back at {back:#x}")
