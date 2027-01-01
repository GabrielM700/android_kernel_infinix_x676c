#!/usr/bin/env python3
"""Make the vendor_boot image that goes with mkandroid.py's boot image.

usage: mkvendor.py stock_vendor_boot.img dist_dir out.img

The device tree is replaced by sea.dtb. In the ramdisk, the 6.6 modules, which
this kernel cannot load, make room for the new ones (/sea/*.ko). The boot image
must not carry them: without an AVB footer, ones above 18 MB did not start.
"""
import os, struct, subprocess, sys

stock, dist, outp = sys.argv[1:4]


def rd(p):
    with open(p, "rb") as f:
        return f.read()


def pad(b, a):
    return b + bytes(-len(b) % a)


def lz4(args, data):
    return subprocess.run(["lz4", "-q", *args], input=data,
                          capture_output=True, check=True).stdout


def newc(name, mode, data):
    f = [0, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
    return (pad(b"070701" + b"".join(b"%08X" % x for x in f) + name.encode() + b"\0", 4) +
            pad(data, 4))


def swap_modules(cpio, new):
    out, pos, dropped = b"", 0, 0
    while True:
        assert cpio[pos:pos + 6] == b"070701", pos
        size, nlen = (int(cpio[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in (6, 11))
        name = cpio[pos + 110:pos + 110 + nlen - 1]
        data = pos + 110 + nlen
        data += -data % 4
        end = data + size
        end += -end % 4
        if name == b"TRAILER!!!":
            out += new
        if name.startswith(b"lib/modules/") and name.endswith(b".ko"):
            dropped += 1
        elif name.startswith(b"res/images/"):
            pass  # recovery pictures; recovery does not run on this kernel
        else:
            out += cpio[pos:end]
        pos = end
        if name == b"TRAILER!!!":
            return out, dropped


vb = rd(stock)
assert vb[:8] == b"VNDRBOOT" and struct.unpack_from("<I", vb, 8)[0] == 3
page = struct.unpack_from("<I", vb, 12)[0]
rsize = struct.unpack_from("<I", vb, 24)[0]
hsize, dsize = struct.unpack_from("<II", vb, 2096)
head_len = -(-hsize // page) * page
dtb_at = head_len + -(-rsize // page) * page

names = rd(f"{dist}/modules.load").decode().split()
for stage in ["modules.early"] + [f"modules.stage{n}" for n in range(2, 16)] + \
             ["modules.card", "modules.sleep"]:
    if os.path.exists(f"{dist}/{stage}"):
        names += rd(f"{dist}/{stage}").decode().split()
new = newc("sea", 0o40755, b"") + b"".join(
    newc(f"sea/{m}", 0o100644, rd(f"{dist}/modules/{m}")) for m in names)
if os.path.exists(f"{dist}/notify.so"):  # stock libnotifyaudiohal.so, see README
    new += newc("sea/notify.so", 0o100644, rd(f"{dist}/notify.so"))
if os.path.isdir(f"{dist}/vendor"):
    files = sorted(os.listdir(f"{dist}/vendor"))
    new += newc("sea/vendor", 0o40755, b"")
    new += newc("sea/vendor.list", 0o100644, "".join(f + "\n" for f in files).encode())
    new += b"".join(newc(f"sea/vendor/{f}", 0o100644, rd(f"{dist}/vendor/{f}"))
                    for f in files)
cpio, dropped = swap_modules(lz4(["-d", "-c"], vb[head_len:head_len + rsize]), new)
assert dropped > 50, "unexpected vendor ramdisk"
ramdisk = lz4(["-l", "-12"], cpio)

old = vb[dtb_at:dtb_at + dsize]
dtb = rd(f"{dist}/sea.dtb")
if old[:4] == bytes.fromhex("d7b7ab1e"):  # dt_table wrapper, keep it
    count, off = struct.unpack_from(">II", old, 16)
    assert count == 1
    _, dt_off = struct.unpack_from(">II", old, off)
    table = bytearray(old[:dt_off])
    struct.pack_into(">I", table, 4, dt_off + len(dtb))
    struct.pack_into(">I", table, off, len(dtb))
    dtb = bytes(table) + dtb
head = bytearray(vb[:head_len])
struct.pack_into("<I", head, 24, len(ramdisk))
struct.pack_into("<I", head, 2100, len(dtb))
new = bytes(head) + pad(ramdisk, page) + pad(dtb, page)
# The AVB data that follows the stock contents stays on the partition. The boot
# loader does not start an image that overwrote it (sixth run).
assert len(new) <= dtb_at + -(-dsize // page) * page
assert len(ramdisk) <= rsize
open(outp, "wb").write(new)
print(f"ok {len(new)} ramdisk {len(ramdisk)} ({dropped} old modules out, {len(names)} new in)")
