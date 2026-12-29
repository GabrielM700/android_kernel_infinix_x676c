#!/usr/bin/env python3
"""Write modules.{load,dep,alias,softdep} for Android's modprobe.

usage: modindex.py module_dir load_order [mount point]

Modules that init scripts insert themselves, in their own order, are only
listed in modules.dep.
"""
import os, subprocess, sys

where, order = sys.argv[1:3]
mount = sys.argv[3] if len(sys.argv) > 3 else "/vendor/lib/modules"
BY_SCRIPT = ("wmt_chrdev_wifi", "wlan_drv_gen4m_6781", "bt_drv_connac1x", "gps_drv_stp",
             "fmradio_drv_mt6631_6635")

files = {f[:-3].replace("-", "_"): f for f in os.listdir(where) if f.endswith(".ko")}


def deps(name):
    out = subprocess.run(["modinfo", "-F", "depends", f"{where}/{files[name]}"],
                         capture_output=True, text=True, check=True).stdout
    return [d.replace("-", "_") for d in out.strip().split(",") if d.replace("-", "_") in files]


def closure(name, seen):
    for d in deps(name):
        if d not in seen:
            seen.append(d)
            closure(d, seen)
    return seen


with open(f"{where}/modules.dep", "w") as f:
    for name in files:
        f.write(f"{mount}/{files[name]}:" + "".join(
            f" {mount}/{files[d]}" for d in closure(name, [])) + "\n")
with open(order) as f, open(f"{where}/modules.load", "w") as out:
    for line in f:
        name = line.strip()[:-3].replace("-", "_")
        if name in files and name not in BY_SCRIPT:
            out.write(files[name] + "\n")
for empty in ("alias", "softdep"):
    open(f"{where}/modules.{empty}", "w").close()
