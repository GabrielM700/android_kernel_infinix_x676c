#!/usr/bin/env python3
"""Make a boot image that starts the phone's Android on the test kernel.

usage: mkandroid.py stock_boot.img dist_dir out.img [--real-data [--daily]]

The stock ramdisk is kept, with its init renamed to /init.real and the wrapper
from android.c as /init. Use together with the vendor_boot from mkvendor.py,
which carries the kernel modules. With --real-data Android sees the phone's own
data, but changes to it only live in RAM. With --daily as well, most modules are
loaded by the vendor image from odm_dlkm, as with the images for daily use.
"""
import gzip, os, struct, subprocess, sys, tempfile

here = os.path.dirname(os.path.abspath(__file__))
stock, dist, outp = sys.argv[1:4]
real_data = "--real-data" in sys.argv[4:]
daily = "--daily" in sys.argv[4:]
assert real_data or not daily
# same command line as the images the bootloader is known to start
CMDLINE = b"panic=20 clk_ignore_unused regulator_ignore_unused pd_ignore_unused"
# Largest sizes seen to boot. Ours of 20.4 MB (with a 44.5 MB Image) and 22.1 MB
# (with a 36.1 MB one) never left the bootloader. That is no plain size limit: a
# 6.6 image with a bigger kernel, but a valid AVB footer, did start.
MAX_IMAGE = 37700000
MAX_BOOT = 17924096
IMG_SIZE = 48 << 20  # must match build.sh


def rd(p):
    with open(p, "rb") as f:
        return f.read()


def pad(b, a=4096):
    return b + bytes(-len(b) % a)


def cpio_read(d):
    p, res = 0, []
    while d[p:p + 6] == b"070701":
        f = [int(d[p + 6 + 8 * i:p + 14 + 8 * i], 16) for i in range(13)]
        name = d[p + 110:p + 110 + f[11] - 1].decode()
        q = (p + 110 + f[11] + 3) & ~3
        if name == "TRAILER!!!":
            break
        res.append((name, f[1], d[q:q + f[6]]))
        p = (q + f[6] + 3) & ~3
    return res


def cpio_write(entries):
    res = b""
    for ino, (name, mode, data) in enumerate(entries + [("TRAILER!!!", 0, b"")], 1):
        f = [ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
        res += pad(b"070701" + b"".join(b"%08X" % x for x in f) +
                   name.encode() + b"\0", 4) + pad(data, 4)
    return res


def ext4_pack(size, label):
    """Empty ext4 as <u32 block><4 KiB> records for the non-zero blocks."""
    with tempfile.NamedTemporaryFile() as t:
        os.truncate(t.name, size)
        subprocess.run(["mke2fs", "-q", "-t", "ext4", "-b", "4096", "-F", "-L", label,
                        "-O", "^has_journal,verity,stable_inodes", "-m", "0",
                        "-E", "lazy_itable_init=0", t.name], check=True)
        subprocess.run(["e2fsck", "-fn", t.name], check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        d, res = rd(t.name), []
    zero = bytes(4096)
    for i in range(0, len(d), 4096):
        if d[i:i + 4096] != zero:
            res.append(struct.pack("<I", i // 4096) + d[i:i + 4096])
    return b"".join(res)


def fat16_header(size):
    clus, total, root = 2048, IMG_SIZE // 512, 512
    n = size // clus
    fat_secs = -(-(total // 4 + 2) * 2 // 512)
    boot = bytearray(512)
    struct.pack_into("<3s8sHBHBHHBHHHIIBBBI11s8s", boot, 0, b"\xeb\x3c\x90",
                     b"SEA618  ", 512, clus // 512, 1, 2, root,
                     total if total < 65536 else 0, 0xF8, fat_secs, 32, 64, 0,
                     total if total >= 65536 else 0, 0x80, 0, 0x29, 0x5EA618,
                     b"SEA618LOG  ", b"FAT16   ")
    boot[510:] = b"\x55\xaa"
    fat = [0xFFF8, 0xFFFF] + list(range(3, n + 2)) + [0xFFFF]
    fat = struct.pack(f"<{len(fat)}H", *fat).ljust(fat_secs * 512, b"\0")
    ent = struct.pack("<11sB10sHHHI", b"LOG     TXT", 0x21, b"", 0, 0x5D9C, 2, size)
    label = struct.pack("<11sB10sHHHI", b"SEA618LOG  ", 8, b"", 0, 0x5D9C, 0, 0)
    return bytes(boot) + fat * 2 + (label + ent).ljust(root * 32, b"\0")


if __name__ == "__main__":
    img = rd(stock)
    assert img[:8] == b"ANDROID!" and struct.unpack_from("<I", img, 40)[0] == 3
    ksize, rsize = struct.unpack_from("<II", img, 8)
    off = 4096 + -(-ksize // 4096) * 4096
    old = subprocess.run(["lz4", "-dcq"], input=img[off:off + rsize],
                         capture_output=True).stdout
    entries = cpio_read(old)
    names = [e[0] for e in entries]
    assert "init" in names
    entries = [("init.real" if n == "init" else n, m, d) for n, m, d in entries]

    fstab = rd(f"{here}/fstab.sea")
    entries += [
        ("init", 0o100755, rd(f"{dist}/android_init")),
        # override files coming from the vendor ramdisk: the 6.6 modules there
        # cannot be loaded, and its fstab would touch the real /metadata
        ("lib", 0o40755, b""), ("lib/modules", 0o40755, b""),
        ("lib/modules/modules.load", 0o100644, b""),
        ("lib/modules/modules.load.recovery", 0o100644, b""),
        ("first_stage_ramdisk", 0o40755, b""),
        ("first_stage_ramdisk/fstab.mt6781", 0o100644, fstab),
        ("first_stage_ramdisk/fstab.emmc", 0o100644, fstab),
        ("sea", 0o40755, b""), ("sea/fstab.sea", 0o100644, fstab),
        ("sea/fat.hdr", 0o100600, fat16_header(16 << 20)),
        ("sea/data.pk", 0o100600, ext4_pack(3 << 30, "data")),
        ("sea/metadata.pk", 0o100600, ext4_pack(32 << 20, "metadata")),
        ("sea/modules.load", 0o100644, rd(f"{dist}/modules.load"))]
    if real_data:
        keep = [l for l in fstab.splitlines(True) if not l.startswith(b"/dev/block/")]
        entries += [("sea/fstab.data", 0o100644,
                     b"".join(keep) + rd(f"{here}/fstab.data"))]
    if daily:
        entries += [("sea/daily", 0o100644, b"")]
    for stage in ["modules.early"] + [f"modules.stage{n}" for n in range(2, 16)] + \
                 ["modules.card", "modules.sleep"]:
        if os.path.exists(f"{dist}/{stage}"):
            entries += [(f"sea/{stage}", 0o100644, rd(f"{dist}/{stage}"))]
    ramdisk = subprocess.run(["lz4", "-l", "-12", "-q"], input=cpio_write(entries),
                             capture_output=True, check=True).stdout
    image = rd(f"{dist}/Image")
    assert len(image) <= MAX_IMAGE, "Image too large for the bootloader"
    kernel = gzip.compress(image, 9, mtime=0)
    hdr = bytearray(img[:4096])
    struct.pack_into("<II", hdr, 8, len(kernel), len(ramdisk))
    hdr[44:44 + 1536] = CMDLINE.ljust(1536, b"\0")
    new = bytes(hdr) + pad(kernel) + pad(ramdisk)
    assert len(new) <= MAX_BOOT, "boot image too large for the bootloader"
    with open(outp, "wb") as f:
        f.write(new)
    print("ok", len(new), "ramdisk", len(ramdisk))
