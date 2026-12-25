#!/usr/bin/env python3
"""pack-modules.py MODROOT KREL ROOTFS FWDIR MODULES.LIST...

Copies the kernel modules a board needs from a `make modules_install` tree (+ extra/: extras/build.sh) into the rootfs tree,
plus the firmware those modules name (modinfo "firmware:") into ROOTFS/lib/firmware.  modules.list: one module per line (a
leading `?` is allowed and ignored); nothing is loaded at boot: initd's /sbin/modalias loads a module when its device shows up
(modules.alias).  `firmware NAME...` lines: only these firmware files are shipped (without any: every file the shipped
modules name); '#' starts a comment.  Dependencies come along automatically.
Everything the board does not name stays out of the image (squashfs).  Needs the host's depmod (kmod).
"""
import os
import shutil
import subprocess
import sys

modroot, krel, rootfs, fwdir, *listfiles = sys.argv[1:]
norm = lambda n: os.path.basename(n).removesuffix(".ko").replace("-", "_")

mdir = os.path.join(modroot, "lib/modules", krel)
# kmod's depmod reads modules.builtin.modinfo, which kernels write only from 5.2: an empty one (4.4 has none) keeps
# it quiet; nothing here uses the built-in modules' modinfo
open(os.path.join(mdir, "modules.builtin.modinfo"), "a").close()
subprocess.run(["depmod", "-b", modroot, krel], check=True)
deps, path = {}, {}
for line in open(os.path.join(mdir, "modules.dep")):
    if ":" not in line:
        continue
    mod, rest = line.split(":", 1)
    path[norm(mod)] = mod
    deps[norm(mod)] = [norm(d) for d in rest.split()]

ship = []                                             # module names
fw_only = None                                        # "firmware NAME" lines: only these files (None: all modinfo names)
for listfile in listfiles:                            # the board's list, then those of the extras that are switched on
    for line in open(listfile):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        words = line.split()
        if words[0] == "firmware":
            fw_only = (fw_only or set()) | set(words[1:])
            continue
        ship.append(norm(words[0].lstrip("?")))
missing = [n for n in ship if n not in path]
if missing:
    sys.exit("pack-modules: not built (check the kernel config): " + ", ".join(missing))

def closure(name, seen):
    for d in deps[name]:
        if d not in seen:
            closure(d, seen)
    seen.add(name)
    return seen

need = set()
for name in ship:
    need |= closure(name, set())

dest = os.path.join(rootfs, "lib/modules", krel)
shutil.rmtree(os.path.join(rootfs, "lib/modules"), ignore_errors=True)
for m in sorted(need):
    d = os.path.join(dest, os.path.dirname(path[m]))
    os.makedirs(d, exist_ok=True)
    shutil.copy2(os.path.join(mdir, path[m]), d)
fw_missing = []
shutil.rmtree(os.path.join(rootfs, "lib/firmware"), ignore_errors=True)
for m in sorted(need):
    names = subprocess.run(["modinfo", "-F", "firmware", os.path.join(mdir, path[m])], check=True,
                           capture_output=True, text=True).stdout.split()
    for name in names:
        if fw_only is not None and name not in fw_only:   # a chip the board does not expect: no firmware for it
            continue
        src = os.path.join(fwdir, name)
        if not os.path.exists(src):                   # linux-firmware moves files between directories: look by base name
            hits = [os.path.join(r, name.split("/")[-1]) for r, _, fs in os.walk(fwdir) if name.split("/")[-1] in fs]
            src = hits[0] if hits else None
        if src is None:
            fw_missing.append("%s (%s)" % (name, m))
            continue
        os.makedirs(os.path.dirname(os.path.join(rootfs, "lib/firmware", name)), exist_ok=True)
        shutil.copy2(src, os.path.join(rootfs, "lib/firmware", name))
if fw_missing:
    sys.exit("pack-modules: firmware not fetched (add it to scripts/checksums.sha256): " + ", ".join(fw_missing))
for f in ("modules.order", "modules.builtin", "modules.builtin.modinfo"):
    shutil.copy2(os.path.join(mdir, f), dest)
subprocess.run(["depmod", "-b", rootfs, krel], check=True)
for f in os.listdir(dest):                            # busybox modprobe reads modules.dep and modules.alias (autoload)
    if f not in ("modules.dep", "modules.alias") and not os.path.isdir(os.path.join(dest, f)):   # kernel/, extra/ stay
        os.remove(os.path.join(dest, f))

total = sum(os.path.getsize(os.path.join(r, x)) for r, _, fs in os.walk(dest) for x in fs if x.endswith(".ko"))
fwtotal = sum(os.path.getsize(os.path.join(r, x)) for r, _, fs in os.walk(os.path.join(rootfs, "lib/firmware")) for x in fs)
print("modules: %d shipped (%d KiB), firmware %d KiB" % (len(need), total // 1024, fwtotal // 1024))
