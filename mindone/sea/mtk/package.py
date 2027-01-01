#!/usr/bin/env python3
"""Collect the 6.18 modules under the names and partitions of the stock ROM.

usage: package.py kernel-output-dir stock-lists-dir out-dir

stock-lists-dir holds {vendor_dlkm,system_dlkm}.load, the modules.load files of the
ROM, and .all, the names of all its modules (init scripts insert some by name). Writes out-dir/{vendor_dlkm,system_dlkm}/lib/modules with modules.load (only
what a phone has run), modules.untested, modules.dep, modules.alias and
modules.softdep, and prints what is missing. A module is left out unless every
symbol it needs is exported by the kernel or by another module in the package.
"""
import glob, os, shutil, subprocess, sys

out, lists, dest = sys.argv[1:4]
key = lambda s: os.path.basename(s).removesuffix(".ko").replace("-", "_")
read = lambda f: [l.strip() for l in open(f) if l.strip()]

# first match wins: what the test image runs, then the kernel, then the full set
found = {}
for d in ("dist/vendor", "dist/modules"):
    for f in glob.glob(f"{out}/{d}/*.ko"):
        found.setdefault(key(f), f)
for f in glob.glob(f"{out}/mtk-full/**/*.ko", recursive=True):
    found.setdefault(key(f), f)
found.pop("sea_test_stubs", None)
kernel = {l.split("\t")[1] for l in open(f"{out}/Module.symvers") if l.split("\t")[2] == "vmlinux"}


def symbols(path):
    need, have = set(), set()
    for l in subprocess.run(["llvm-nm", path], capture_output=True, text=True).stdout.splitlines():
        w = l.split()
        if w[0] == "U":
            need.add(w[1])
        elif w[-1].startswith("__ksymtab_"):
            have.add(w[-1][10:])
    return need, have


# stock name -> the module that does its job here
REPLACED = {"aw8622_haptic": "sea_haptic", "nvmem_mtk_devinfo": "mtk_devinfo",
            "nvmem_mt635x_efuse": "mt635x_efuse", "ft3418_i2c": "sea_touch", "xiaomi_touch": None,
            "mt6358_battery": "sea_battery", "mtk_battery_manager": None,
            "tcpc_rt1711h": "tcpci_rt1711h",
            "mali_kbase_mt6781_r49": "mali_kbase", "mali_mgm_mt6781_r49": None,
            "mali_prot_alloc_mt6781_r49": None}
part, want, order, byname = {}, set(), {}, set()
for p in ("system_dlkm", "vendor_dlkm"):
    order[p] = [REPLACED.get(key(m), key(m)) for m in read(f"{lists}/{p}.load") + read(f"{lists}/{p}.all")]
    byname |= {key(m) for m in read(f"{lists}/{p}.all")} - {key(m) for m in read(f"{lists}/{p}.load")}
    order[p] = [m for m in dict.fromkeys(order[p]) if m]
    want |= set(order[p])
    for m in order[p]:
        part.setdefault(m, p)
sym = {m: symbols(f) for m, f in found.items()}
first = {}
for stage in ("modules.load", "modules.early", "modules.stage2", "modules.stage3", "modules.stage5", "modules.stage6",
	      "modules.stage7", "modules.stage8", "modules.stage9", "modules.stage10",
	      "modules.stage12", "modules.stage13", "modules.stage14", "modules.stage15",
	      "modules.card"):
    f = f"{out}/dist/{stage}"
    if os.path.exists(f):
        for m in read(f):
            first.setdefault(key(m), stage)
for f in glob.glob(f"{out}/dist/vendor/*.ko"):
    first.setdefault(key(f), "modules.vendor")
# loaded from the vendor ramdisk before these partitions exist
early = {m for m, s in first.items() if s in ("modules.load", "modules.stage2")}
provider = {}
for m in list(first) + sorted(found):
    if m in sym:
        for s in sym[m][1]:
            provider.setdefault(s, m)


def deps(m):
    return {provider[s] for s in sym[m][0] - kernel if s in provider} - {m}


def usable(m, seen=()):
    if m not in sym:
        return False
    if any(s not in kernel and s not in provider for s in sym[m][0] - {"__this_module"}):
        return False
    return all(d in early or d in seen or usable(d, (*seen, m)) for d in deps(m))


pick = {m for m in want if usable(m)}
queue = list(pick)
while queue:
    for d in deps(queue.pop()):
        if d not in pick and d not in early:
            pick.add(d)
            queue.append(d)
PHONE = ("modules.load", "modules.stage2", "modules.stage3", "modules.card", "modules.vendor")
NEW = {"mt6358_accdet"}  # in a stage that ran, but added after that run
shutil.rmtree(dest, ignore_errors=True)
for p in ("system_dlkm", "vendor_dlkm"):
    where = f"{dest}/{p}/lib/modules"
    os.makedirs(where)
    mine = [m for m in order[p] if m in pick and part[m] == p]
    if p == "vendor_dlkm":
        mine += sorted(pick - set(part))
    done, seen = [], set()

    def add(m):
        if m in seen or m in early:
            return
        seen.add(m)
        for d in sorted(deps(m)):
            add(d)
        if m in mine:
            done.append(m)

    for m in mine:
        add(m)
    name = {m: os.path.basename(found[m]) for m in pick}
    for m in mine:
        subprocess.run(["llvm-strip", "-S", "-o", f"{where}/{name[m]}", found[m]], check=True)
    ran = lambda m: first.get(m) in PHONE and m not in NEW
    write = lambda f, l: open(f"{where}/{f}", "w").write("".join(x + "\n" for x in l))
    write("modules.load", [name[m] for m in done if ran(m) and m not in byname])
    write("modules.untested", [name[m] for m in done if not ran(m)])

    def closure(m, got):
        for d in sorted(deps(m)):
            if d not in got and d not in early:
                got.append(d)
                closure(d, got)
        return got

    at = lambda m: ("/system" if part.get(m) == "system_dlkm" else "/vendor") + f"/lib/modules/{name[m]}"
    write("modules.dep", [f"{at(m)}:" + "".join(" " + at(d) for d in closure(m, [])) for m in mine])
    alias = []
    for m in mine:
        for a in subprocess.run(["modinfo", "-F", "alias", found[m]], capture_output=True,
                                text=True).stdout.split("\n"):
            if a:
                alias.append(f"alias {a} {m}")
    write("modules.alias", alias)
    write("modules.softdep", [])
    lost = [m for m in order[p] if m not in pick]
    print(p, len(mine), "modules,", len([m for m in done if ran(m)]), "ran on a phone; missing",
          len(lost), *lost)
