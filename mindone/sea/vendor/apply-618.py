#!/usr/bin/env python3
"""Add what kernel 6.18 needs to an extracted AOSP vendor image of the sea.

usage: apply-618.py vendor-tree      (as root; the tree keeps owners and SELinux labels)

Nothing here changes what kernel 6.6 does with the image. precompiled_sepolicy has to be
built again afterwards, from the policies of the ROM and this vendor_sepolicy.cil.
"""
import os, sys

here = os.path.dirname(os.path.abspath(__file__))
tree = sys.argv[1]


def read(name):
    with open(f"{here}/{name}") as f:
        return f.read()


def write(path, text, like, label=None):
    """replace or create @path, with owner, mode, time and label of @like"""
    path, like = f"{tree}/{path}", f"{tree}/{like}"
    st = os.stat(like)
    attr = {k: os.getxattr(like, k) for k in os.listxattr(like)}
    if label:
        attr["security.selinux"] = label.encode()
    if os.path.lexists(path):
        os.unlink(path)
    with open(path, "w") as f:
        f.write(text)
    os.chown(path, st.st_uid, st.st_gid)
    os.chmod(path, st.st_mode & 0o7777)
    for k, v in attr.items():
        os.setxattr(path, k, v)
    os.utime(path, (st.st_mtime, st.st_mtime))


def edit(path, old, new):
    with open(f"{tree}/{path}") as f:
        text = f.read()
    if new in text:
        return
    assert text.count(old) == 1, (path, old)
    write(path, text.replace(old, new), path)


def append(path, name):
    """put @name at the end, in place of an earlier version of it"""
    with open(f"{tree}/{path}") as f:
        text = f.read()
    start = text.find("\n" + read(name).lstrip("\n").split("\n")[0] + "\n")
    if start >= 0:
        text = text[:start]
    write(path, text.rstrip("\n") + "\n" + read(name), path)


write("bin/init.sea618.sh", read("init.sea618.sh"), "bin/init.insmod.sh")
write("etc/init/init.sea618.rc", read("init.sea618.rc"), "etc/init/init.wlan_drv.rc")
# the modules it knows are those of 6.6
edit("bin/init.insmod.sh", "if [ $# -eq 1 ]; then",
     "case \"$(uname -r)\" in 6.18.*) exit 0 ;; esac\t# see init.sea618.sh\n\n"
     "if [ $# -eq 1 ]; then")
# declared but never registered, and all that plays sound waits for it
path = "etc/vintf/manifest/manifest_media_c2_default.xml"
with open(f"{tree}/{path}") as f:
    text = f.read()
write(path, text.replace("    <fqname>IComponentStore/dolby</fqname>\n", ""), path)
# a stick on the USB port, whose name differs between the kernels
line = "/devices/platform/mt_usb* auto vfat defaults voldmanaged=usbotg:auto\n"
edit("etc/fstab.mt6781", line,
     line + "/devices/platform/11200000.usb0* auto auto defaults voldmanaged=usbotg:auto\n")
append("etc/selinux/vendor_sepolicy.cil", "sepolicy-618.cil")
append("etc/selinux/vendor_file_contexts", "file_contexts-618")
append("etc/selinux/vendor_property_contexts", "property_contexts-618")
