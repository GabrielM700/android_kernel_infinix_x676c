#!/usr/bin/env python3
"""Make the vendor_boot image that goes with mkandroid.py's boot image.

usage: mkvendor.py stock_vendor_boot.img dist_dir out.img

The device tree is replaced by sea.dtb and the 6.6 modules, which this kernel
cannot load, are left out of the ramdisk. That keeps the combined ramdisk far
below its old size although the test boot image carries more drivers.
"""
import struct, subprocess, sys

stock, dist, outp = sys.argv[1:4]


def rd(p):
    with open(p, "rb") as f:
        return f.read()


def pad(b, a):
    return b + bytes(-len(b) % a)


def lz4(args, data):
    return subprocess.run(["lz4", "-q", *args], input=data,
                          capture_output=True, check=True).stdout


def drop_modules(cpio):
    out, pos, dropped = b"", 0, 0
    while True:
        assert cpio[pos:pos + 6] == b"070701", pos
        size, nlen = (int(cpio[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in (6, 11))
        name = cpio[pos + 110:pos + 110 + nlen - 1]
        data = pos + 110 + nlen
        data += -data % 4
        end = data + size
        end += -end % 4
        if name.startswith(b"lib/modules/") and name.endswith(b".ko"):
            dropped += 1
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

cpio, dropped = drop_modules(lz4(["-d", "-c"], vb[head_len:head_len + rsize]))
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
assert len(new) <= len(vb)
open(outp, "wb").write(new)
print(f"ok {len(new)} ramdisk {len(ramdisk)} ({dropped} old modules left out)")
