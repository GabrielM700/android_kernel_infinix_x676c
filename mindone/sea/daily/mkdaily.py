#!/usr/bin/env python3
"""Make the images for daily use: boot, vendor_boot and odm_dlkm.

usage: mkdaily.py boot.img vendor_boot.img dist_dir out_dir

The kernel must be built without TEST=1. The first two are those the phone uses with kernel
6.6, also with another recovery. Both keep their ramdisk; only the modules in that of
vendor_boot are exchanged, and one line is added to the properties in that of boot. The first
modules, up to the display, load from there, as with kernel 6.6. The rest is in odm_dlkm, an
all but empty partition of the ROM: vendor_dlkm and system_dlkm keep the modules of 6.6, so
that its boot and vendor_boot are all it takes to go back. What loads the modules of odm_dlkm
is in ../vendor.
"""
import gzip, os, shutil, struct, subprocess, sys

here = os.path.dirname(os.path.abspath(__file__))
stock_boot, stock_vendor, dist, out = sys.argv[1:5]
# A crash restarts the phone at once, as with kernel 6.6: CONFIG_PANIC_TIMEOUT. So does a driver
# that hangs when the phone falls asleep or wakes up, which 6.18 does only when asked to.
# sched-walt.ko keeps its own numbers of a task behind the kernel's, which has to leave room.
CMDLINE = (b"clk_ignore_unused regulator_ignore_unused pd_ignore_unused "
           b"pm.dpm_watchdog_enabled=1 android_arch_task_struct_size=512 "
           # init's last words, when it dies, are otherwise the first to be dropped
           b"printk.devkmsg=on")
# Android switches the kernel's detector of hung tasks off unless told otherwise. With this, its
# llkd.rc has the kernel restart the phone if a task is stuck in the kernel for 12 minutes, the
# time Google uses: without it a phone whose storage hangs stays as it is until someone holds
# the power key, for the chip's watchdog is still being served.
PROPS = b"ro.khungtask.enable=true\n"
MAX_IMAGE = 37700000	# see testimg/mkandroid.py for these two
MAX_BOOT = 17924096
# in this order they have run on the phone
FIRST = ["modules.load", "modules.early", "modules.stage2", "modules.stage3", "modules.stage10", "modules.card"]
LATER = [f"modules.stage{n}" for n in (5, 6, 7, 14, 8, 9, 13, 12)]
# loaded by init.sea618.rc or init.sea618.sh, at their own time
BY_NAME = ["modules.sleep", "modules.stage15"]
BY_SCRIPT = {"wmt_chrdev_wifi.ko", "wlan_drv_gen4m_6781.ko", "bt_drv_connac1x.ko",
             "gps_drv_stp.ko", "fmradio_drv_mt6631_6635.ko"}
# Recovery gets the modules Android starts with in its ramdisk and nothing else. Type-C, the charge
# pump, thermal and the CPU clocks used to follow at once there, within the first seconds, as they
# do nowhere else; OrangeFox kept restarting. Without them it charges at what the charger IC does.
RECOVERY = []
# The boot loader leaves the sensor processor (scp) off for a recovery, its driver does not load
# then, and init gives up on the first module that fails. So: no scp, and nothing that only makes
# sense with it or comes after it, which is the ultrasound, and the sound card.
NOT_IN_RECOVERY = {"scp.ko", "sensorHub.ko", "snd-soc-mtk-scp-ultra.ko", "elliptic-ultrasound.ko",
                   "mtk-btcvsd.ko", "mt6781-mt6366.ko"}


known = {}
with open(f"{dist}/../Module.symvers") as f:
    builtin = {l.split("\t")[1] for l in f if l.split("\t")[2] == "vmlinux"}


def rd(p):
    with open(p, "rb") as f:
        return f.read()


def names(*lists):
    return list(dict.fromkeys(n for l in lists for n in rd(l).decode().split()))


def pad(b, a=4096):
    return b + bytes(-len(b) % a)


def lz4(args, data):
    return subprocess.run(["lz4", "-q", *args], input=data, capture_output=True, check=True).stdout


def find(name):
    for d in ("modules", "vendor"):
        if os.path.exists(f"{dist}/{d}/{name}"):
            return f"{dist}/{d}/{name}"
    sys.exit(f"{name} is not in {dist}")


def symbols(name):
    """what a module needs, and what it exports"""
    if name not in known:
        need, have = set(), set()
        for l in subprocess.run(["llvm-nm", find(name)], capture_output=True, text=True,
                                check=True).stdout.splitlines():
            w = l.split()
            if w[0] == "U":
                need.add(w[1])
            elif w[-1].startswith("__ksymtab_"):
                have.add(w[-1][10:])
        known[name] = need - builtin, have
    return known[name]


def index(files, load, mount, present=()):
    """modules.load, .dep, .alias and .softdep; @present are there before these.

    By symbol and not by what modinfo says: some have a stand-in here (sea-*-stubs).
    """
    provider = {}
    for n in list(present) + load + files:
        for x in symbols(n)[1]:
            provider.setdefault(x, n)
    need, done = {}, []
    for n in files:
        lost = [x for x in symbols(n)[0] if x not in provider]
        assert not lost, f"{n} needs {lost}"
        need[n] = sorted({provider[x] for x in symbols(n)[0]} - set(present) - {n})

    def closure(n, seen):
        for x in need[n]:
            if x not in seen:
                seen.append(x)
                closure(x, seen)
        return seen

    for n in load:
        late = [x for x in closure(n, []) if x not in done]
        assert not late, f"{n} would come before {late}"
        done.append(n)
    dep = "".join(f"{mount}/{n}:" + "".join(f" {mount}/{x}" for x in closure(n, [])) + "\n"
                  for n in files)
    return {"modules.load": "".join(n + "\n" for n in load), "modules.dep": dep,
            "modules.alias": "", "modules.softdep": ""}


def newc(name, mode, data):
    f = [0, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0]
    return (pad(b"070701" + b"".join(b"%08X" % x for x in f) + name.encode() + b"\0", 4) +
            pad(data, 4))


def add_props(cpio, text):
    """the same archive with @text at the end of the properties that init reads from it"""
    pos = 0
    while True:
        assert cpio[pos:pos + 6] == b"070701", "no properties in the ramdisk"
        size, nlen = (int(cpio[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in (6, 11))
        data = pos + 110 + nlen
        data += -data % 4
        end = data + size
        if cpio[pos + 110:pos + 110 + nlen - 1] == b"system/etc/ramdisk/build.prop":
            old = cpio[data:end].rstrip(b"\n") + b"\n"
            return (cpio[:pos] + newc("system/etc/ramdisk/build.prop", 0o100644, old + text) +
                    cpio[end + -end % 4:])
        pos = end + -end % 4


def swap_modules(cpio, new, pictures):
    res, pos = b"", 0
    while True:
        assert cpio[pos:pos + 6] == b"070701", pos
        size, nlen = (int(cpio[pos + 6 + 8 * i:pos + 14 + 8 * i], 16) for i in (6, 11))
        name = cpio[pos + 110:pos + 110 + nlen - 1]
        data = pos + 110 + nlen
        data += -data % 4
        end = data + size
        end += -end % 4
        if name == b"TRAILER!!!":
            # another archive may follow; its files would replace those of the first
            more = pos + len(cpio[pos:]) - len(cpio[end:].lstrip(b"\0"))
            if cpio[more:more + 6] != b"070701":
                return res + new + cpio[pos:end]
            pos = more
            continue
        if not name.startswith(b"lib/modules/") and (pictures or not name.startswith(b"res/images/")):
            res += cpio[pos:end]
        pos = end


first = names(*(f"{dist}/{l}" for l in FIRST))
# The memory for swap as well. Loaded later, its device comes while ueventd still goes through
# all the others, and /dev/block/zram0 is not there yet when init wants to swap to it.
swap = [n for n in names(f"{here}/modules.gki") if n not in first]
fox = [n for n in first if n not in NOT_IN_RECOVERY]
first += swap
rescue = [n for n in names(*(f"{dist}/{l}" for l in RECOVERY)) if n not in first]
wifi = names(f"{here}/../mtk/modules.vendor")
late = [n for n in wifi + names(*(f"{dist}/{l}" for l in LATER), f"{here}/modules.net")
        if n not in first]
late = list(dict.fromkeys(late))
byname = names(*(f"{dist}/{l}" for l in BY_NAME), f"{here}/modules.sched")
os.makedirs(out, exist_ok=True)

# boot
img = rd(stock_boot)
assert img[:8] == b"ANDROID!" and struct.unpack_from("<I", img, 40)[0] == 3
ksize, rsize = struct.unpack_from("<II", img, 8)
off = 4096 + -(-ksize // 4096) * 4096
image = rd(f"{dist}/Image")
assert len(image) <= MAX_IMAGE, "Image too large for the boot loader"
assert b"SEA_BRINGUP" not in image and b"sea: blocked SCSI" not in image, "a test kernel"
# The vendor's service sea_tune looks for this before it raises any clock: only the kernel with
# KernelSU gets it, where the one who overclocks can also undo it.
if b"kernelsu.allow_shell" in image:
    CMDLINE += b" sea.oc=1"
kernel = gzip.compress(image, 9, mtime=0)
if len(image) > 36500000:	# some 3 % less, for a minute of work
    kernel = subprocess.run(["7z", "a", "-tgzip", "-mx=9", "-mfb=258", "-mpass=15", "-so", "x.gz", "-si"],
                            input=image, capture_output=True, check=True).stdout
    assert gzip.decompress(kernel) == image
head = bytearray(img[:4096])
struct.pack_into("<I", head, 8, len(kernel))
head[44:44 + 1536] = CMDLINE.ljust(1536, b"\0")
ramdisk = img[off:off + rsize]
ramdisk = lz4(["-l", "-12"], add_props(lz4(["-d", "-c"], ramdisk), PROPS))
struct.pack_into("<I", head, 12, len(ramdisk))
new = bytes(head) + pad(kernel) + pad(ramdisk)
assert len(new) <= MAX_BOOT, "boot image too large for the boot loader"
with open(f"{out}/boot.img", "wb") as f:
    f.write(new)

# vendor_boot
vb = rd(stock_vendor)
assert vb[:8] == b"VNDRBOOT" and struct.unpack_from("<I", vb, 8)[0] == 3
page, = struct.unpack_from("<I", vb, 12)
rsize, = struct.unpack_from("<I", vb, 24)
hsize, dsize = struct.unpack_from("<II", vb, 2096)
head_len = -(-hsize // page) * page
dtb_at = head_len + -(-rsize // page) * page
lists = index(first + rescue, first, "/lib/modules")
lists["modules.load.recovery"] = index(first + rescue, fox + rescue, "/lib/modules")["modules.load"]
mods = b"".join(newc(f"lib/modules/{n}", 0o100644, rd(find(n))) for n in first + rescue)
mods += b"".join(newc(f"lib/modules/{n}", 0o100644, t.encode()) for n, t in lists.items())
old = lz4(["-d", "-c"], vb[head_len:head_len + rsize])
# a recovery that does not come up leaves its log, and lets go of the phone
if b"system/bin/recovery\0" in old:
    mods += newc("system/etc/init/sea618.rc", 0o100644, rd(f"{here}/recovery.rc"))
    mods += newc("system/bin/sea618.sh", 0o100755, rd(f"{here}/recovery.sh"))
for pictures in (True, False):
    ramdisk = lz4(["-l", "-12"], swap_modules(old, mods, pictures))
    if len(ramdisk) <= rsize:
        break
assert len(ramdisk) <= rsize
dtb, table = rd(f"{dist}/sea.dtb"), vb[dtb_at:dtb_at + dsize]
if table[:4] == bytes.fromhex("d7b7ab1e"):	# dt_table wrapper, keep it
    count, off = struct.unpack_from(">II", table, 16)
    _, at = struct.unpack_from(">II", table, off)
    assert count == 1
    table = bytearray(table[:at])
    struct.pack_into(">I", table, 4, at + len(dtb))
    struct.pack_into(">I", table, off, len(dtb))
    dtb = bytes(table) + dtb
head = bytearray(vb[:head_len])
struct.pack_into("<I", head, 24, len(ramdisk))
struct.pack_into("<I", head, 2100, len(dtb))
new = bytes(head) + pad(ramdisk, page) + pad(dtb, page)
# What follows the stock contents, for verified boot, has to stay on the partition. An image
# without any, like that of a custom recovery, starts if the whole partition is written.
assert len(new) <= dtb_at + -(-dsize // page) * page
if b"AVBf" not in vb[-64:]:
    new = new.ljust(len(vb), b"\0")
with open(f"{out}/vendor_boot.img", "wb") as f:
    f.write(new)

# odm_dlkm
tree = f"{out}/odm_dlkm"
shutil.rmtree(tree, ignore_errors=True)
os.makedirs(f"{tree}/lib/modules")
os.makedirs(f"{tree}/etc")
for n in late + byname:
    shutil.copyfile(find(n), f"{tree}/lib/modules/{n}")
for n, t in index(late + byname, [n for n in late if n not in BY_SCRIPT],
                  "/odm_dlkm/lib/modules", first).items():
    with open(f"{tree}/lib/modules/{n}", "w") as f:
        f.write(t)
shutil.copyfile(f"{here}/odm_dlkm.prop", f"{tree}/etc/build.prop")
for d, _, files in os.walk(tree):
    for p in [d] + [f"{d}/{f}" for f in files]:
        os.chmod(p, 0o755 if os.path.isdir(p) else 0o644)
        os.chown(p, 0, 0)
        conf = os.path.relpath(p, tree).split("/")[0] == "etc"
        os.setxattr(p, "security.selinux",
                    f"u:object_r:vendor_{'configs_' if conf else ''}file:s0\0".encode())
if os.path.exists(f"{out}/odm_dlkm.img"):
    os.unlink(f"{out}/odm_dlkm.img")
subprocess.run(["mkfs.erofs", "-zlz4hc,12", "-T1230768000", "-Uc5f7a3de-6180-4781-9e6a-5ea618000001",
                f"{out}/odm_dlkm.img", tree], check=True, stdout=subprocess.DEVNULL)
print(f"boot {os.path.getsize(out + '/boot.img')}, vendor_boot {len(new)} with {len(first)}+"
      f"{len(rescue)} modules{'' if pictures else ', no recovery pictures'}, odm_dlkm "
      f"{os.path.getsize(out + '/odm_dlkm.img')} with {len(late)}+{len(byname)}")
