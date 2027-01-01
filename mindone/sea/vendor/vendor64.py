#!/usr/bin/env python3
"""Make the extracted vendor image of the sea (Redmi Note 12S, MT6781) 64-bit, but for the
hardware video service v3avpud and the few libraries it loads.

usage: vendor64.py [--check] vendor-tree      (as root; the tree keeps owners and labels)

--check changes nothing and only reports what is still 32-bit or does not fit together.
Names, services and SELinux labels stay as they are, so init.sea618.rc and the compiled
policy keep working. Every step can be repeated.

Why v3avpud stays: it shares memory with the kernel's video driver. The sea's driver and its
own 32-bit service keep the list of finished pictures at 0x1d8 there and call the encoders 13
and 14. The 64-bit library of the MT6789 (Infinix X6886, Android 16) has that list at 0x250
and calls them 1 and 2, so it cannot record with the sea's kernels. Once a fitting 64-bit
bin/v3avpud is in the tree, nothing of 32 bits is kept.
"""
import os, re, sys

here = os.path.dirname(os.path.abspath(__file__))
args = [a for a in sys.argv[1:] if a != "--check"]
check_only = "--check" in sys.argv
if len(args) != 1 or not os.path.isdir(f"{args[0]}/etc/init"):
    sys.exit(__doc__)
tree = args[0].rstrip("/")

# replaced or new: destination -> file of the tree whose owner, mode and label it takes
FILES = {
    "bin/volte_imcb": None, "bin/volte_imsm_93": None, "bin/volte_md_status": None,
    "bin/volte_rcs_ua": None, "bin/volte_stack": None, "bin/volte_ua": None,
    "bin/wfca": None, "bin/fuelgauged": None,
    "lib64/libverno.so": None, "lib64/libipsec_ims_shr.so": None,
    "lib64/libvolte_core_shr.so": "lib64/libverno.so",
    "lib64/libvolte_xdmc_shr.so": "lib64/libverno.so",
    "lib64/vendor.mediatek.hardware.rcs-V1-ndk.so": "lib64/libverno.so",
    "lib64/vendor.mediatek.hardware.rcs@2.0.so": "lib64/libverno.so",
    "etc/seccomp_policy/android.hardware.media.c2@1.2-extended-seccomp-policy": None,
}
# 32-bit only, and nothing on this phone needs them
REMOVE = [
    "bin/iperf", "bin/rttv",
    "bin/hw/android.hardware.cas@1.2-service",
    "etc/init/android.hardware.cas@1.2-service.rc",
    "etc/vintf/manifest/android.hardware.cas@1.2-service.xml",
    "bin/hw/android.hardware.media.omx@1.0-service",
    "etc/init/android.hardware.media.omx@1.0-service.rc",
    "bin/hw/android.hardware.media.c2-mediatek",
    "bin/hw/android.hardware.media.c2@1.2-mediatek",
]
# 32-bit on purpose: they run on other processors or in the secure system, not on Android
FOREIGN = ("firmware/", "thh/", "app/mcRegistry/", "mitee/")


def p(rel):
    return f"{tree}/{rel}"


def attrs(path):
    st = os.lstat(path)
    return st, {k: os.getxattr(path, k, follow_symlinks=False)
                for k in os.listxattr(path, follow_symlinks=False)}


def put(rel, data, like):
    st, x = attrs(p(like))
    tmp = p(rel) + ".new64"
    with open(tmp, "wb") as f:
        f.write(data)
    os.chown(tmp, st.st_uid, st.st_gid)
    os.chmod(tmp, st.st_mode & 0o7777)
    for k, v in x.items():
        os.setxattr(tmp, k, v)
    os.utime(tmp, (st.st_mtime, st.st_mtime))
    os.replace(tmp, p(rel))


def read(rel):
    with open(p(rel), "rb") as f:
        return f.read()


def is32(rel):
    return read(rel)[:5] == b"\x7fELF\x01"


def keep32():
    """v3avpud and every 32-bit library of the vendor it is linked with or opens by name"""
    index = {}
    for d in ("lib/mt6781", "lib"):     # the linker looks in lib; links there point to lib/mt6781
        for n in os.listdir(p(d)) if os.path.isdir(p(d)) else []:
            if n.endswith(".so"):
                index[n] = f"{d}/{n}"
    todo, kept = ["bin/v3avpud"], set()
    if not os.path.exists(p(todo[0])) or not is32(todo[0]):
        return kept
    while todo:
        rel = todo.pop()
        if rel in kept:
            continue
        kept.add(rel)
        if os.path.islink(p(rel)):
            todo += [f"lib/mt6781/{n}" for n in [os.path.basename(os.readlink(p(rel)))]
                     if os.path.exists(p(f"lib/mt6781/{n}"))]
        if not os.path.exists(p(rel)):
            continue        # a link that only works on the phone
        for n in set(re.findall(rb"[\w.+@-]+\.so", read(rel))):
            n = n.decode()
            todo += [index[n]] if n in index else []
            other = f"lib/mt6781/{n}"
            todo += [other] if n in index and os.path.exists(p(other)) else []
    return kept


def convert():
    for rel, like in FILES.items():
        like = like or rel
        if not os.path.exists(p(like)):
            sys.exit(f"{like} is not in this vendor; nothing more was changed")
    for rel, like in FILES.items():
        with open(f"{here}/files/{rel}", "rb") as f:
            put(rel, f.read(), like or rel)
    # the codec service exists in 64 bits already, only the script starts the other one
    rc = "etc/init/android.hardware.media.c2-mediatek.rc"
    new = "/vendor/bin/hw/android.hardware.media.c2-mediatek-64b"
    if not os.path.exists(p(new[len("/vendor/"):])):
        sys.exit(f"{new} is missing")
    put(rc, re.sub(rb"/vendor/bin/hw/android\.hardware\.media\.c2-mediatek(?!-64b)", new.encode(),
                   read(rc)), rc)
    for rel in REMOVE:
        if os.path.lexists(p(rel)):
            os.unlink(p(rel))
    # /vendor/lib/modules is where kernel 6.6 finds Wi-Fi, Bluetooth, GPS and FM
    kept = keep32()
    for root, dirs, files in os.walk(p("lib"), topdown=False):
        rel = os.path.relpath(root, tree)
        if rel.startswith("lib/modules"):
            continue
        for n in files + [d for d in dirs if os.path.islink(os.path.join(root, d))]:
            if f"{rel}/{n}" not in kept and f"{rel}/{n}" != "lib/modules":
                os.unlink(os.path.join(root, n))
        if rel != "lib" and not os.listdir(root):
            os.rmdir(root)
    for rel in ("build.prop", "default.prop", "odm/etc/build.prop"):
        if not os.path.isfile(p(rel)):
            continue
        old = s = read(rel).decode()
        s = re.sub(r"(?m)^(ro\.(?:vendor|odm)\.product\.cpu\.abilist)=.*$", r"\1=arm64-v8a", s)
        s = re.sub(r"(?m)^(ro\.(?:vendor|odm)\.product\.cpu\.abilist32)=.*$", r"\1=", s)
        s = re.sub(r"(?m)^(ro\.(?:vendor|odm)\.product\.cpu\.abilist64)=.*$", r"\1=arm64-v8a", s)
        s = re.sub(r"(?m)^(ro\.zygote)=.*$", r"\1=zygote64", s)
        if s != old:
            put(rel, s.encode(), rel)


def elf(path):
    """bits, needed libraries and soname; None when it is no ELF file for Android"""
    from elftools.elf.elffile import ELFFile
    with open(path, "rb") as f:
        if f.read(4) != b"\x7fELF":
            return None
        e = ELFFile(f)
        d = e.get_section_by_name(".dynamic")
        need = [t.needed for t in d.iter_tags() if t.entry.d_tag == "DT_NEEDED"] if d else []
        return e.elfclass, need


def check():
    """counts, and the list of what is wrong"""
    bad, kept = [], keep32()
    elfs, names = {}, set()
    for root, dirs, files in os.walk(tree):
        for n in files:
            full = os.path.join(root, n)
            rel = os.path.relpath(full, tree)
            if "/lib64/" in "/" + rel:
                names.add(n)
            if os.path.islink(full) or rel.startswith(FOREIGN) or n.endswith(".ko"):
                continue
            try:
                r = elf(full)
            except Exception as x:
                bad.append(f"cannot read {rel}: {x}")
                continue
            if r:
                elfs[rel] = r
    for rel, (bits, need) in sorted(elfs.items()):
        if bits == 32 and rel not in kept:
            bad.append(f"32-bit: {rel}")
    # libraries from outside the vendor: whatever the image's untouched 64-bit files use
    given = set()
    for rel, (bits, need) in elfs.items():
        if bits == 64 and rel not in FILES and "c2-mediatek" not in rel:
            given |= {n for n in need if n not in names}
    for rel, (bits, need) in sorted(elfs.items()):
        miss = [n for n in need if n not in names and n not in given] if bits == 64 else []
        if miss:
            bad.append(f"{rel} needs {', '.join(miss)}, which nothing else here uses")
    services = {}
    for root, dirs, files in os.walk(p("etc/init")):
        for n in files:
            text = open(os.path.join(root, n), errors="replace").read()
            for name, exe in re.findall(r"(?m)^\s*service\s+(\S+)\s+(/(?:system/)?vendor/\S+)", text):
                if name in services and services[name] != n:
                    bad.append(f"service {name} twice: {services[name]} and {n}")
                services[name] = n
                rel = exe.split("vendor/", 1)[1]
                if not os.path.lexists(p(rel)):
                    bad.append(f"{n}: service {name} starts {exe}, which is not there")
    if os.path.isfile(p("etc/selinux/vendor_file_contexts")):
        rules = []
        for line in open(p("etc/selinux/vendor_file_contexts")):
            f = line.split()
            if len(f) >= 2 and not line.startswith("#"):
                rules.append((re.compile(f[0] + r"\Z"), f[-1]))
        for rel in [*FILES, "bin/hw/android.hardware.media.c2-mediatek-64b"]:
            if not os.path.exists(p(rel)):
                continue
            want = next((l for r, l in reversed(rules) if r.match("/vendor/" + rel)), None)
            have = attrs(p(rel))[1].get("security.selinux", b"").rstrip(b"\0").decode()
            if rel.startswith("bin/") and not want:
                bad.append(f"no SELinux label for /vendor/{rel}")
            elif want and have and want != have:
                bad.append(f"/vendor/{rel} is labelled {have}, the policy says {want}")
    if os.path.isdir(p("lib")) and not os.path.lexists(p("lib/modules")):
        bad.append("lib/modules is missing: kernel 6.6 loads Wi-Fi and Bluetooth from there")
    bits = [b for b, _ in elfs.values()]
    return (f"{bits.count(64)} files of 64 bits, {bits.count(32)} of 32 bits "
            f"({len(kept)} kept for v3avpud), {len(services)} services"), bad


summary, before = check()
print("now:   " + summary)
bad = before
if not check_only:
    convert()
    summary, after = check()
    print("after: " + summary)
    old = [b for b in after if b in before and not b.startswith("32-bit")]
    if old:
        print(f"{len(old)} remarks that were there before, unchanged")
    bad = [b for b in after if b not in old]
print("\n".join(bad) if bad else "nothing wrong found")
sys.exit(1 if bad else 0)
