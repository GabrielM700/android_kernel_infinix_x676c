#!/usr/bin/env python3
"""Make bring-up boot/vendor_boot images from the phone's stock ones.

usage: mkimage.py stock_boot.img stock_vendor_boot.img dist_dir out_dir
dist_dir is the output of build.sh plus a static "init" built from init.c.
"""
import gzip, struct, subprocess, sys, os

# rails without a Linux user may still feed firmware: never turn them off
CMDLINE = b"panic=20 clk_ignore_unused regulator_ignore_unused pd_ignore_unused"

stock_boot, stock_vboot, dist, out = sys.argv[1:5]
os.makedirs(out, exist_ok=True)


def pad(b, a=4096):
    return b + bytes(-len(b) % a)


def cpio(entries):
    res = b""
    for ino, (name, mode, data) in enumerate(entries + [("TRAILER!!!", 0, b"")], 1):
        fields = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
        hdr = b"070701" + b"".join(b"%08X" % f for f in fields)
        res += pad(hdr + name.encode() + b"\0", 4) + pad(data, 4)
    return res


def fat16_log(size=2 << 20):
    """FAT16 image with one preallocated LOG.TXT; returns image, data offset."""
    clus, total = 2048, 32768  # 16 MiB; FAT16 needs 4085+ clusters
    fat_secs, root = 32, 512
    boot = bytearray(512)
    struct.pack_into("<3s8sHBHBHHBHHHIIBBBI11s8s", boot, 0, b"\xeb\x3c\x90",
                     b"SEA618  ", 512, clus // 512, 1, 2, root, total, 0xF8,
                     fat_secs, 32, 64, 0, 0, 0x80, 0, 0x29, 0x5EA618,
                     b"SEA618LOG  ", b"FAT16   ")
    boot[510:512] = b"\x55\xaa"
    n = size // clus
    fat = [0xFFF8, 0xFFFF] + [i + 1 for i in range(2, n + 1)] + [0xFFFF]
    fat = struct.pack(f"<{len(fat)}H", *fat).ljust(fat_secs * 512, b"\0")
    ent = struct.pack("<11sB10sHHHI", b"LOG     TXT", 0x21, b"", 0, 0x5D9C, 2, size)
    label = struct.pack("<11sB10sHHHI", b"SEA618LOG  ", 8, b"", 0, 0x5D9C, 0, 0)
    head = bytes(boot) + fat * 2 + (label + ent).ljust(root * 32, b"\0")
    assert len(head) == 49664  # LOG_OFFSET in build.sh
    img = (head + b"\n" * size).ljust(total * 512, b"\0")
    return img, len(head)


def rd(p):
    with open(p, "rb") as f:
        return f.read()


mods = rd(f"{dist}/modules.load").decode().split()
entries = [("init", 0o100755, rd(f"{dist}/init")), ("sea", 0o40755, b""),
           ("sea/modules.load", 0o100644, rd(f"{dist}/modules.load"))]
entries += [("sea/log.img", 0o100600, fat16_log()[0])]
entries += [(f"sea/{m}", 0o100644, rd(f"{dist}/modules/{m}")) for m in mods]
ramdisk = subprocess.run(["lz4", "-l", "-12", "-q"], input=cpio(entries),
                         capture_output=True, check=True).stdout

boot = rd(stock_boot)
assert boot[:8] == b"ANDROID!" and struct.unpack_from("<I", boot, 40)[0] == 3
kernel = gzip.compress(rd(f"{dist}/Image"), 9, mtime=0)
hdr = bytearray(boot[:4096])
struct.pack_into("<II", hdr, 8, len(kernel), len(ramdisk))
hdr[44:44 + 1536] = CMDLINE.ljust(1536, b"\0")
new_boot = bytes(hdr) + pad(kernel) + pad(ramdisk)
assert len(new_boot) <= len(boot)
open(f"{out}/boot-sea618-test.img", "wb").write(new_boot)

vb = rd(stock_vboot)
assert vb[:8] == b"VNDRBOOT" and struct.unpack_from("<I", vb, 8)[0] == 3
page = struct.unpack_from("<I", vb, 12)[0]
rsize = struct.unpack_from("<I", vb, 24)[0]
hsize, dsize = struct.unpack_from("<II", vb, 2096)
head_len = -(-hsize // page) * page
rd_len = -(-rsize // page) * page
old = vb[head_len + rd_len:head_len + rd_len + dsize]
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
struct.pack_into("<I", head, 2100, len(dtb))
new_vb = bytes(head) + vb[head_len:head_len + rd_len] + pad(dtb, page)
assert len(new_vb) <= len(vb)
open(f"{out}/vendor_boot-sea618-test.img", "wb").write(new_vb)
print("ok", len(new_boot), len(new_vb))
