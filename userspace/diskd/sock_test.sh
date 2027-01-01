#!/bin/bash
# Host test of diskd (diskd.c, probe.c, job.c, proto.h) and its control socket, with ASan/UBSan.  diskd runs as an
# ordinary user with -R ROOT: a fake /sys/class/block, /sys/block, /dev (superblock images written as plain
# files), /proc/mounts and /proc/filesystems.  In that test mode mount(2), umount2, SG_IO and netlink are never
# called: every check runs and then the test mode says what it would have done.  The benchmark runs on a plain
# directory in /dev/shm (no O_DIRECT there: test mode falls back to buffered I/O).
# Cases: list/info for ext2 clean, ext3 dirty (needs_recovery), FAT32, FAT16 dirty, exFAT, NTFS, ext4 without
# partitions, unknown content, an empty slot (size 0), partitions of a disk; the mount / unmount / sleep / wake
# decisions; the benchmark; events (add and remove of a device created in the fake sysfs); automount and the
# optional settings timeout, eh_timeout (a second daemon with automount=1); busy; protocol edge cases
# (empty, long, NUL, split, CRLF, 5 clients, a client that never reads); no sanitizer report in the logs.
# Usage: userspace/diskd/sock_test.sh   (works in /dev/shm/diskd-test, as a normal user)
set -uo pipefail
H="$(cd "$(dirname "$0")" && pwd)"
[ "$(id -u)" != 0 ] || { echo "run as a normal user (the test must not touch the host's disks)"; exit 2; }
W=/dev/shm/diskd-test; rm -rf "$W"; mkdir -p "$W"; cd "$W" || exit 2
SOCK=$W/diskd.sock
ROOT=$W/root

cd "$H" && make -s clean >/dev/null
make -s CC="cc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -DDISKD_TEST -DDISKD_SOCK=\\\"$SOCK\\\"" \
    2>&1 | tee "$W/build.log"
[ -s "$W/build.log" ] && { echo "FAIL: build warnings"; exit 1; }
mv diskd "$W/diskd-host"; make -s clean >/dev/null
cat > "$W/alisocket" <<'PY'
#!/usr/bin/env python3
import socket, sys
args = sys.argv[2:]
if args and ("\n" in "".join(args) or "\r" in "".join(args)):
    print("alisocket: newline in argument", file=sys.stderr); sys.exit(2)
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(30)
if not args or args == ["-"]:
    lines = (l if l.endswith(b"\n") else l + b"\n" for l in sys.stdin.buffer)
else:
    lines = [(" ".join(args) + "\n").encode()]
out = s.makefile("rb"); rc = 0
for line in lines:
    s.sendall(line)
    for r in out:
        sys.stdout.buffer.write(r); sys.stdout.buffer.flush()
        if r.startswith(b"err"): rc = 1
        if r.startswith((b"ok", b"err")) and not r.startswith(b"ok stream"):
            break
sys.exit(rc)
PY
chmod +x "$W/alisocket"
cd "$W" || exit 2

# ---- the fake tree -----------------------------------------------------------------------------------------------
python3 -I - "$ROOT" <<'PY'
import os, struct, sys
root = sys.argv[1]
def w(p, data):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "wb").write(data)
def txt(p, s):
    w(p, s.encode())
def blk(name, sectors, part=False, rot=None, removable=None, vendor=None, model=None):
    d = os.path.join(root, "sys/class/block", name)
    txt(os.path.join(d, "size"), "%d\n" % sectors)
    if part:
        txt(os.path.join(d, "partition"), "1\n")
disk_dir = lambda n: os.path.join(root, "sys/block", n)
def disk(n, rot, removable=0, vendor=None, model=None):
    txt(os.path.join(disk_dir(n), "queue/rotational"), "%d\n" % rot)
    txt(os.path.join(disk_dir(n), "removable"), "%d\n" % removable)
    if vendor:
        txt(os.path.join(disk_dir(n), "device/vendor"), vendor + "\n")
    if model:
        txt(os.path.join(disk_dir(n), "device/model"), model + "\n")
def img(name, b):
    w(os.path.join(root, "dev", name), bytes(b) + bytes(4096 - len(b)))

def ext(state=1, compat=0, incompat=0, uuid=b"", label=b""):
    b = bytearray(4096)
    b[0x438:0x43A] = struct.pack("<H", 0xEF53)
    b[0x43A:0x43C] = struct.pack("<H", state)
    b[0x45C:0x460] = struct.pack("<I", compat)
    b[0x460:0x464] = struct.pack("<I", incompat)
    b[0x468:0x468 + len(uuid)] = uuid
    b[0x478:0x478 + len(label)] = label
    return b

def fat(kind, dirty=0, serial=0, label=b""):
    b = bytearray(512)
    b[0x0B:0x0D] = struct.pack("<H", 512)
    b[0x0D] = 8                          # sectors per cluster
    b[0x0E:0x10] = struct.pack("<H", 32)
    b[0x10] = 2                          # FATs
    if kind == 32:
        b[0x24:0x28] = struct.pack("<I", 1000)
        b[0x41] = dirty
        b[0x43:0x47] = struct.pack("<I", serial)
        b[0x47:0x52] = label.ljust(11)
        b[0x52:0x5A] = b"FAT32   "
    else:
        b[0x16:0x18] = struct.pack("<H", 32)
        b[0x25] = dirty
        b[0x27:0x2B] = struct.pack("<I", serial)
        b[0x2B:0x36] = label.ljust(11)
        b[0x36:0x3E] = b"FAT16   "
    b[510:512] = b"\x55\xaa"
    return b

# disk sda: partitioned, rotating, a USB stick (removable)
disk("sda", 1, removable=1, vendor="SanDisk", model="Ultra Flair")
blk("sda", 2000000)
for n, s in [("sda1", 100000), ("sda2", 200000), ("sda3", 300000), ("sda4", 400000), ("sda5", 500000)]:
    blk(n, s, part=True)
img("sda1", ext(state=1, uuid=bytes(range(16)), label=b"home"))                    # ext2 clean
img("sda2", ext(state=1, compat=0x4, incompat=0x4, label=b"journal"))              # ext3, needs_recovery: dirty
img("sda3", fat(32, dirty=0, serial=0x1234ABCD, label=b"MY DISK"))                 # FAT32 clean
b = bytearray(512); b[3:11] = b"EXFAT   "; b[0x64:0x68] = struct.pack("<I", 0xDEADBEEF); b[510:512] = b"\x55\xaa"
img("sda4", b)                                                                      # exFAT, clean
b = bytearray(512); b[3:11] = b"NTFS    "; b[0x48:0x50] = struct.pack("<Q", 0x0123456789ABCDEF); b[510:512] = b"\x55\xaa"
img("sda5", b)                                                                      # NTFS
# disk sdc: no partitions, flash (a superfloppy ext4 with extents)
disk("sdc", 0, removable=1)
blk("sdc", 4000000)
img("sdc", ext(state=1, incompat=0x40, uuid=bytes(range(16, 32)), label=b"usb"))
# disk sde: partitioned, one partition with garbage (unknown)
disk("sde", 1)
blk("sde", 800000)
blk("sde1", 700000, part=True)
img("sde1", b"garbage!" * 100)
# disk sdd: size 0 (an empty card reader slot): not listed
disk("sdd", 1)
blk("sdd", 0)
# disk sdf: no partitions, FAT16 with the dirty bit set; rotating (the sleep test)
disk("sdf", 1, removable=1, vendor="Kingston", model="DataTraveler")
blk("sdf", 1000000)
img("sdf", fat(16, dirty=1, serial=0x0BADF00D, label=b"OLD"))
# ram0 is skipped by name
blk("ram0", 4096)
# /proc: sda1 mounted rw, sda3 read-only; no exFAT and no NTFS in the kernel
w(os.path.join(root, "proc/mounts"), b"/dev/sda1 /mnt/home ext2 rw,relatime 0 0\n/dev/sda3 /mnt/ro vfat ro,relatime 0 0\n")
w(os.path.join(root, "proc/filesystems"), b"nodev\tsysfs\n\text2\n\text3\n\text4\n\tvfat\n")
PY
[ $? = 0 ] || { echo "FAIL: fixture"; exit 1; }
MP1=$W/mp1; MP2=$W/mp2; BENCH=$W/bench; mkdir -p "$MP1" "$BENCH"

# ---- the daemon --------------------------------------------------------------------------------------------------
rm -f "$SOCK"
# stdin open and silent, as under initd (a console or a pipe): a "&" alone would give /dev/null, whose EOF hid a bug
rm -f "$W/stdin.fifo"; mkfifo "$W/stdin.fifo"; exec 9<>"$W/stdin.fifo"
./diskd-host -R "$ROOT" -S "$SOCK" > daemon.log 2>&1 <&9 &
D=$!
for i in $(seq 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
N="timeout 60 ./alisocket $SOCK"
fails=0
check() {	# name, expected rc, grep pattern for the output ("" = none), command...
    local name=$1 want=$2 pat=$3 out rc; shift 3
    out=$("$@" 2>&1); rc=$?
    if [ "$rc" = "$want" ] && { [ -z "$pat" ] || grep -qE -- "$pat" <<<"$out"; }; then echo "ok   $name"
    else echo "FAIL $name (rc=$rc, want $want, pattern '$pat')"; sed 's/^/     | /' <<<"$out"; fails=$((fails + 1)); fi
}
raw() { python3 -I -c "$1" "$SOCK"; }	# a raw client: the script gets the socket path as argv[1]

check "socket mode 0600"              0 '^srw-------' ls -l "$SOCK"
check "help"                          0 '^ok help$' $N help
check "help"                          0 '^ok help$' $N help
check "list: 8 devices"               0 '^ok list 8$' $N list
check "  no ram0, no empty sdd"       1 '' bash -c "$N list | grep -E 'ram0|sdd'"
check "info sda: 5 partitions"        0 '^ok info 5$' $N info sda
check "info sda1: ext2 clean, mounted" 0 '^\+ dev=sda1 disk=sda size_bytes=51200000 fs=ext2 label=home uuid=00010203-0405-0607-0809-0a0b0c0d0e0f type=rotating state=clean mounted=yes mountpoint=/mnt/home ro=0 vendor=SanDisk model=Ultra_Flair$' $N info sda1
check "info sda2: ext3 dirty"         0 '^\+ dev=sda2 .* fs=ext3 .* state=dirty mounted=no mountpoint=- ro=0' $N info /dev/sda2
check "info sda3: FAT32 label, serial, ro" 0 '^\+ dev=sda3 .* fs=vfat label=MY_DISK uuid=1234-ABCD .* state=clean mounted=yes mountpoint=/mnt/ro ro=1' $N info sda3
check "info sda4: exFAT"              0 '^\+ dev=sda4 .* fs=exfat .* uuid=DEAD-BEEF .* state=clean' $N info sda4
check "info sda5: NTFS, state unknown" 0 '^\+ dev=sda5 .* fs=ntfs .* uuid=0123456789ABCDEF .* state=unknown' $N info sda5
check "info sdc: superfloppy, flash"  0 '^\+ dev=sdc disk=sdc .* fs=ext4 label=usb .* type=flash state=clean' $N info sdc
check "info sde: partitions (sde1 unknown)" 0 '^\+ dev=sde1 .* fs=unknown .* state=unknown ' $N info sde
check "info sdf: FAT16 dirty, vendor"  0 '^\+ dev=sdf disk=sdf .* fs=vfat .* state=dirty .* vendor=Kingston model=DataTraveler$' $N info sdf
check "info unknown device"           1 '^err no such device: nope$' $N info nope
check "info sdd: empty slot is not a device" 1 '^err no such device: sdd$' $N info sdd
check "info bad name"                 1 '^err no such device' $N info '../etc'
check "unknown command"               1 '^err unknown command: frobnicate$' $N frobnicate
check "help lines are data"           0 '^\+ mount DEV' $N help
check "too many arguments"            1 '^err too many arguments$' $N info $(for i in $(seq 20); do printf 'x '; done)
# mount: every refusal and every decision (test mode: the syscall is not called)
check "mount: no argument"            1 '^err usage: mount' $N mount
check "mount sda2 (dirty ext3, rw): allowed, state_before=dirty" 1 "^err test mode: mount\\(2\\) not called \\(would mount sda2 at $MP1 fs=ext3 ro=0 state_before=dirty\\)$" $N mount sda2 $MP1 rw
check "mount sda2 ro (dirty, read-only): allowed" 1 "^err test mode: mount\\(2\\) not called \\(would mount sda2 at $MP1 fs=ext3 ro=1 state_before=dirty\\)$" $N mount sda2 $MP1 ro
check "mount: force needs rw"               1 '^err mount: force needs rw$' $N mount sda2 $MP1 force
check "mount sda2 default: read-only"  1 "would mount sda2 at $MP1 fs=ext3 ro=1 state_before=dirty" $N mount sda2 $MP1
check "mount sda4 (exFAT): not supported" 1 '^err fs not supported: exfat$' $N mount sda4 $MP1
check "mount sda5 (NTFS): not supported"  1 '^err fs not supported: ntfs$' $N mount sda5 $MP1
check "mount sda1: already mounted"   1 '^err already mounted at /mnt/home$' $N mount sda1 $MP1
check "mount sda (partitioned disk)"  1 '^err sda has partitions' $N mount sda
check "mount sde1: unknown file system" 1 '^err unknown file system$' $N mount sde1 $MP1
check "mount sdc: bad mountpoint (..)" 1 '^err bad mountpoint' $N mount sdc "$W/mp1/../x"
check "mount sdc relative: unknown option" 1 '^err mount: unknown option relpath$' $N mount sdc relpath
check "mount sdc ext4 clean: read-only by default" 1 "^err test mode: mount\\(2\\) not called \\(would mount sdc at $MP2 fs=ext4 ro=1\\)$" $N mount sdc $MP2
check "mount sdc rw: read-write"      1 "would mount sdc at $MP2 fs=ext4 ro=0\)$" $N mount sdc $MP2 rw
check "mount sdc, default mountpoint (label)" 1 '^err test mode: .*would mount sdc at /mnt/usb fs=ext4 ro=1' $N mount sdc - ro
check "mount: option rw,ro,rw"        1 'would mount sdc at .* ro=0' $N mount sdc $MP2 rw,ro,rw
check "mount: nodiratime is no option" 1 '^err mount: unknown option nodiratime$' $N mount sdc $MP2 nodiratime
check "mount: bogus option"           1 '^err mount: unknown option bogus$' $N mount sdc $MP2 bogus
check "mount: dirty FAT16 (sdf) mounted read-only" 1 'would mount sdf at .* fs=vfat ro=1 state_before=dirty' $N mount sdf $MP1
check "unmount sda1 (mounted): test mode" 1 '^err test mode: umount2 not called \(would unmount /mnt/home\)$' $N unmount sda1
check "unmount /mnt/ro by mountpoint"  1 '^err test mode: umount2 not called \(would unmount /mnt/ro\)$' $N unmount /mnt/ro force
check "unmount sda2: not mounted"     1 '^err not mounted: sda2$' $N unmount sda2
check "unmount: bogus option"         1 '^err unmount: unknown option bogus$' $N unmount sda1 bogus
check "sleep sdc (flash): refused"    1 '^err not rotational \(sdc is flash\)$' $N sleep sdc
check "wake sdc (flash): refused"     1 '^err not rotational' $N wake sdc
check "sleep sda1 (rotating, via disk sda): test mode" 1 '^err test mode: SG_IO not called \(would sleep sda\)$' $N sleep sda1
check "wake sdf: test mode"           1 '^err test mode: SG_IO not called \(would wake sdf\)$' $N wake sdf
check "sleep: no argument"            1 '^err usage: sleep DEV$' $N sleep
# benchmark
check "benchmark a directory: whole MB/s, no bytes/cache field" 0 '^ok write_mibs=[0-9]+ read_mibs=[0-9]+ dev=-$' $N benchmark $BENCH
check "  the scratch file is removed"    0 '' bash -c "! ls -a '$BENCH' | grep -q diskd-bench"
check "benchmark: not a mountpoint"   1 '^err not a mountpoint' $N benchmark $W/nonexistent
check "benchmark sda3: read-only mount refused" 1 '^err mounted read-only \(use readwrite sda3\)$' $N benchmark sda3
check "readwrite sda3 (ro mount): test mode"  1 '^err test mode: mount\(2\) not called \(would remount /mnt/ro rw\)$' $N readwrite sda3
check "readwrite sda3 force: test mode"      1 '^err test mode: mount\(2\) not called \(would remount /mnt/ro rw\)$' $N readwrite sda3 force
check "readwrite: unknown word"             1 '^err usage: readwrite DEV' $N readwrite sda3 now
check "readonly sda1 (rw mount): test mode"   1 '^err test mode: mount\(2\) not called \(would remount /mnt/home ro\)$' $N readonly sda1
check "readonly /mnt/home by mountpoint"      1 'would remount /mnt/home ro' $N readonly /mnt/home
check "readwrite sda2: not mounted"           1 '^err not mounted: sda2$' $N readwrite sda2
check "readwrite: no argument"                1 '^err usage: readwrite DEV' $N readwrite
check "readonly: two arguments"               1 '^err usage: readonly' $N readonly sda1 sda1
check "benchmark sda1: open fails, clean error" 1 '^err open /mnt/home/.diskd-bench: ' $N benchmark sda1
check "benchmark sdc: not mounted"    1 '^err not mounted: sdc' $N benchmark sdc
# events: a device appears in the fake sysfs and disappears again
$N events > events.out 2>&1 & E=$!
sleep 0.5
mkdir -p "$ROOT/sys/class/block/sdg" "$ROOT/sys/block/sdg/queue"
printf '2000\n' > "$ROOT/sys/class/block/sdg/size"
printf '0\n' > "$ROOT/sys/block/sdg/queue/rotational"
printf '1\n' > "$ROOT/sys/block/sdg/removable"
head -c 4096 /dev/zero > "$ROOT/dev/sdg"
sleep 3
rm -rf "$ROOT/sys/class/block/sdg" "$ROOT/sys/block/sdg" "$ROOT/dev/sdg"
sleep 3
kill $E; wait $E 2>/dev/null
check "events: ok stream events"      0 '^ok stream events$' cat events.out
check "events: add sdg (after settle)" 0 '^event add dev=sdg disk=sdg size_bytes=1024000 fs=unknown ' cat events.out
check "events: remove sdg"            0 '^event remove dev=sdg$' cat events.out
# busy: client A's benchmark runs in the worker; client B's request, sent at once, finds the worker busy
mkdir -p "$W/bench2"
check "busy while a benchmark runs"   0 'A: b.ok write_mibs' raw 'import socket,sys; a=socket.socket(socket.AF_UNIX); a.connect(sys.argv[1]); b=socket.socket(socket.AF_UNIX); b.connect(sys.argv[1])
a.sendall(b"benchmark '"$W/bench2"'\n"); b.sendall(b"mount sda1 /tmp/x\n")
b.settimeout(30); a.settimeout(30); rb=b.recv(999); ra=a.recv(999)
print("B: %r  A: %r" % (rb, ra[:20]), end="")
assert rb == b"err busy\n", rb
assert ra.startswith(b"ok write_mibs"), ra'
# protocol edge cases
check "empty line"                    0 '^err empty$' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"\n  \nhelp\n"); s.settimeout(3); b=b""
while b.count(b"\n")<3: b+=s.recv(999)
print(b.decode(),end="")'
check "too long line: one err, then ok" 0 '^1 err line too long' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"a"*5000+b"\nhelp\n"); s.settimeout(3); b=b""
while b"ok help" not in b: b+=s.recv(999)
l=b.decode().splitlines(); print(sum(x.startswith("err") for x in l), l[0]); assert l[-1].startswith("ok help")'
check "line of 255 bytes is accepted" 0 '^err unknown command: a{20}' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"a"*255+b"\n"); s.settimeout(3); print(s.recv(999).decode(),end="")'
check "NUL byte"                      0 '^err bad line' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"ver\0sion\n"); s.settimeout(3); print(s.recv(999).decode(),end="")'
check "split + pipelined + CRLF"      0 '^ok diskd' raw 'import socket,sys,time; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"ver"); time.sleep(0.2); s.sendall(b"sion\r\nlist\nquit\n"); s.settimeout(5); b=b""
while True:
    c=s.recv(999)
    if not c: break
    b+=c
print(b.decode(),end=""); assert b.endswith(b"ok bye\n")'
check "a job's client waits; a pipelined request after it is answered in order" 0 '^ok write_mibs' raw 'import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.sendall(b"benchmark '"$BENCH"'\nversion\n"); s.settimeout(30); b=b""
while b.count(b"\n")<2: b+=s.recv(999)
l=b.decode().splitlines(); assert l[0].startswith("ok write_mibs") and l[1]=="ok diskd protocol 1", l
print(b.decode(),end="")'
check "5 clients: the 5th refused, then a slot frees" 0 '^refused ok, after close: ok help' raw 'import socket,sys,time
c=[socket.socket(socket.AF_UNIX) for i in range(4)]
for x in c: x.connect(sys.argv[1])
time.sleep(0.3); f=socket.socket(socket.AF_UNIX); f.connect(sys.argv[1]); f.settimeout(3); r=f.recv(999)
assert r==b"err too many clients\n", r
c[0].close(); time.sleep(0.3); g=socket.socket(socket.AF_UNIX); g.connect(sys.argv[1]); g.sendall(b"help\n"); g.settimeout(3); b=b""
while b"ok help" not in b: b+=g.recv(999)
print("refused ok, after close: ok help",end="")'
check "a client that never reads is dropped, others served" 0 '^dropped after [0-9]+ requests; other client: ok help' raw 'import socket,sys,time
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.setblocking(False); n=0; t=time.time()
while time.time()-t<40:
    try: s.send(b"info sda1\n"*50); n+=50
    except BlockingIOError: time.sleep(0.01)
    except (BrokenPipeError, ConnectionResetError): break
    if n%2000==0:
        o=socket.socket(socket.AF_UNIX); o.connect(sys.argv[1]); o.sendall(b"help\n"); o.settimeout(3); b=b""
        while b"ok help" not in b: b+=o.recv(999)
        o.close()
else: raise SystemExit("never dropped")
o=socket.socket(socket.AF_UNIX); o.connect(sys.argv[1]); o.sendall(b"help\n"); o.settimeout(3); b=b""
while b"ok help" not in b: b+=o.recv(999)
print("dropped after %d requests; other client: ok help" % n, end="")'
check "daemon alive"                  0 '' kill -0 $D

# automount: a second daemon with automount=1 mounts the clean file systems (in test mode: decisions in the log)
# with the optional settings: timeout/eh_timeout on the new disks that have device/ (SCSI)
mkdir -p "$ROOT/etc"
printf 'automount=1\ntimeout=10\neh_timeout=5\ntimeout=0\ndirty_bytes=2M\n' > "$ROOT/etc/diskd.conf"
for d in sda sdc sde sdf; do mkdir -p "$ROOT/sys/block/$d/device"; for f in timeout eh_timeout; do echo 30 > "$ROOT/sys/block/$d/device/$f"; done; done
kill $D; wait $D 2>/dev/null
rm -f "$SOCK"
./diskd-host -R "$ROOT" -S "$SOCK" > daemon2.log 2>&1 &
D2=$!
for i in $(seq 50); do [ -S "$SOCK" ] && break; sleep 0.1; done
sleep 3
check "automount: clean ext4 sdc tried"       0 'diskd: job 1 sdc: err test mode: mount\(2\) not called \(would mount sdc at /mnt/usb' cat daemon2.log
check "automount: exFAT tried, refused"        0 'diskd: job 1 sda4: err fs not supported: exfat' cat daemon2.log
check "automount: dirty sda2 mounted read-only" 0 'job 1 sda2: err test mode: .*would mount sda2 at /mnt/journal fs=ext3 ro=1 state_before=dirty' cat daemon2.log
check "automount: mounted sda1 not tried"      0 '' bash -c "! grep -q 'job 1 sda1' daemon2.log"
check "conf: values read"                      0 'timeout=10 eh_timeout=5$' cat daemon2.log
check "conf: bad values refused"               0 'bad line: timeout=0' cat daemon2.log
check "conf: unknown key refused"              0 'bad line: dirty_bytes=2M' cat daemon2.log
check "conf: sde1's disk timeout"              0 '^10$' cat "$ROOT/sys/block/sde/device/timeout"
check "conf: sdc eh_timeout"                   0 '^5$' cat "$ROOT/sys/block/sdc/device/eh_timeout"
check "conf: no device/ dir: not created"      0 '' bash -c "! [ -e '$ROOT/sys/block/sdd/device/timeout' ]"
check "automount: daemon alive"                0 '' kill -0 $D2
kill $D2; wait $D2 2>/dev/null
echo "--- daemon log"; cat daemon.log daemon2.log
check "no sanitizer report in the logs"       0 '' bash -c "! grep -E 'runtime error|AddressSanitizer|LeakSanitizer|ERROR:' daemon.log daemon2.log"
[ $fails = 0 ] && echo "ALL PASSED" || { echo "$fails FAILED"; exit 1; }
