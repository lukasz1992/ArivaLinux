# diskd - the disk daemon, and `disk`, its test client

`/sbin/diskd` (started by initd, or by hand) manages the SCSI disks of the box (`sd*`: USB sticks and disks; not the flash `mtdblock*`, not `ram`/`loop`): lists them, reports the file
system of each partition, mounts and unmounts, benchmarks a mounted file system, spins rotating disks down and up,
and announces devices as they appear and vanish. `/bin/disk` is a thin client of its control socket, like
`network` for networkd and `aliplay` for aliplayerd. The client knows no command: every check and every limit is in
the daemon, and other clients use the same socket.

Files: `proto.h` (the protocol, the authoritative description), `diskd.c` (socket, clients, events, discovery),
`probe.c` / `probe.h` (sysfs, superblocks, /proc), `job.c` / `job.h` (the worker thread), `util.c` / `util.h` (the
formatter, line and directory reading, the errno texts: what diskd uses instead of stdio), `disk.c` (the client),
`sock_test.sh` (host test), `Makefile`.

Installed by `scripts/20-userspace.sh`: `diskd` to `/sbin`, `disk` to `/bin`. The configuration file is
`/etc/diskd.conf` (rootfs skeleton). initd is not changed: autostart is added by hand (`/etc/initd.conf`:
`/sbin/diskd`).

## Socket and protocol

`/run/diskd.sock`, mode 0600 (created with umask 077), up to 4 clients. Text lines in both directions.

- request: `WORD [ARG...]\n`, at most 255 bytes plus the newline. A longer line gets `err line too long (max 255)` and
  the rest up to the newline is dropped. An empty line gets `err empty`.
- reply: zero or more `+ ...` lines, then exactly one final line `ok ...` or `err ...`. Replies are at most 639 bytes.
- `events` answers `ok stream events`; the connection then gets `event ...` lines until it is closed.
- requests are answered in order. A mutating command (`mount`, `unmount`, `readwrite`, `readonly`, `benchmark`,
  `sleep`, `wake`) runs in the worker thread: its client gets nothing more until the command's final line, and any other mutating command
  meanwhile gets `err busy`. `info`, `list`, `events` keep working.
- a client that does not read its replies (its socket buffer is full) is disconnected; events to a slow client
  likewise. Nothing blocks the daemon.

Commands (`DEV` is `sda1` or `/dev/sda1`; `MP` is an absolute path):

| command | reply | what it does |
| --- | --- | --- |
| `help` | `+` lines, `ok help` | |
| `list` | `+ dev=...` per device, `ok list N` | every partition, and every disk without partitions |
| `info [DEV]` | `+ dev=...`, `ok info N` | one device; a disk with partitions gives its partitions; no argument: all |
| `mount DEV [MP\|-] [OPT...]` | `ok mount dev=... mountpoint=... fs=... ro=0\|1` | read-only unless `rw`; see "Mounting" |
| `unmount DEV\|MP [force]` | `ok unmount dev=... mountpoint=...` | sync, umount2; `force` first stops the processes that use the mountpoint |
| `readwrite DEV\|MP [force]` | `ok readwrite dev=... mountpoint=... ro=0` | remount read-write in place (noatime, nodiratime, sync kept); allowed on a dirty file system; NTFS with an unfinished journal only with `force` |
| `readonly DEV\|MP` | `ok readonly dev=... mountpoint=... ro=1` | sync, then remount read-only; files open for writing: `err busy: ...`, nothing changes (no force) |
| `benchmark DEV\|MP` | `ok write_mibs=N read_mibs=N dev=...` | syncfs first; 16 MiB in 64 KiB writes through the page cache, fsync included in the time; the page cache is dropped (drop_caches) and the 16 MiB read back in 256 KiB reads; MiB/s (2^20 bytes per second, not megabits) as whole numbers, rounded down; needs a read-write mount |
| `sleep DEV` | `ok sleep dev=... disk=...` | SCSI START STOP UNIT, start=0, through SG_IO on the disk; rotating disks only |
| `wake DEV` | `ok wake dev=... disk=...` | START STOP UNIT, start=1 |
| `events` | `ok stream events` | event stream |

Options of `mount`: `ro` (the default), `rw`, `force` (with `rw`), `noatime`, `nodiratime`, `sync`. They are separate words
or comma separated.
`-` in place of the mountpoint means the default one. Any other word is an error (`err mount: unknown option X`).

`force` is only for NTFS whose journal (`$LogFile`) is unfinished, e.g. a disk pulled out of Windows.  A read-write mount
empties the journal and the driver does not replay it, so without `force` such a volume is not mounted or remounted
read-write (`err ntfs journal not clean: ...`; automount=2 mounts it read-only).  With `force` the changes in the journal
are lost.  An automatic upgrade from such a volume does not delete the image.  A dirty file system needs no `force`.

### Device lines

`list`, `info` and `event add` use one line per device, all keys on it:

```
+ dev=sda1 disk=sda size_bytes=51200000 fs=ext2 label=home uuid=00010203-0405-0607-0809-0a0b0c0d0e0f type=rotating state=clean mounted=yes mountpoint=/mnt/home ro=0 vendor=SanDisk model=Ultra_Flair
```

- `fs`: `ext2`, `ext3`, `ext4`, `vfat` (FAT12/16/32), `exfat`, `ntfs`, `unknown`.
- `type`: `rotating` or `flash` from `/sys/block/<disk>/queue/rotational`; `unknown` otherwise.
- `state`: `clean`, `dirty` or `unknown` (see "Dirty file systems").
- `label`, `uuid`: from the superblock; blanks become `_`; empty when absent. The uuid is `8-4-4-4-12` hex for ext,
  `XXXX-XXXX` for FAT and exFAT, 16 hex digits for NTFS.
- `vendor`, `model`: from `/sys/block/<disk>/device/`. No `removable`: every disk diskd sees is external (USB).

### Events

```
event add dev=sda1 disk=sda size_bytes=... fs=... label=... ...   device line; the node /dev/sda1 exists
event remove dev=sda1                                              device gone
event mount dev=sda1 mountpoint=/mnt/home fs=ext2 ro=0             a mount by diskd finished (also automount)
event remount dev=sda1 mountpoint=/mnt/home ro=0                    a readwrite or readonly by diskd finished
event unmount dev=sda1 mountpoint=/mnt/home                        an unmount by diskd finished, or a removal
```

## Examples

```
$ disk list
+ dev=sda1 disk=sda size_bytes=51200000 fs=ext2 label=home ... mounted=no mountpoint=- ro=0 ...
ok list 1
$ disk info sda
+ dev=sda1 ...
+ dev=sda2 ...
ok info 2
$ disk mount sda2
ok mount dev=sda2 mountpoint=/mnt/journal fs=ext3 ro=1 state_before=dirty
$ disk readwrite sda2
ok readwrite dev=sda2 mountpoint=/mnt/journal ro=0
$ disk mount sda1 /mnt/data rw noatime
ok mount dev=sda1 mountpoint=/mnt/data fs=ext2 ro=0
$ disk unmount sda1 force
ok unmount dev=sda1 mountpoint=/mnt/data
$ disk benchmark sda1
ok write_mibs=23 read_mibs=31 dev=sda1
$ disk sleep sda1
ok sleep dev=sda1 disk=sda
$ disk sleep sdc
err not rotational (sdc is flash)
$ echo "events" | disk -
ok stream events
event add dev=sdb1 ...
```

(The numbers are illustrative.) `disk` exits 0 when all replies are `ok`, 1 on an `err` reply, 2 on usage, 3 when
diskd is not running or the connection is lost, 4 when no reply came in 20 s.

## Mounting

- Read-only by default: `mount` makes a read-only mount unless `rw` is given. `readwrite` and `readonly` change
  it later (`MS_REMOUNT`, in place).
- The file system comes from the superblock (first 4 KiB of the device, never written). The mount type is the
  detected one (`ext2`/`ext3` use the `ext4` driver when the kernel lacks them). A type the kernel does not list in
  `/proc/filesystems` gets `err fs not supported: ntfs` (or `exfat`, `ext4`...); `info` still shows it.
- Default mountpoint: `/mnt/LABEL` when the label is a plain name (letters, digits, `-`, `_`) and the path is free,
  else `/mnt/NAME`. A free path is an absent one or an empty directory that is not a mountpoint. The directory is
  made (`mkdir 0755`) and removed again on unmount.
- An explicit mountpoint must be absolute, without `.` or `..` parts; the directory is made when absent.
- A partitioned disk is not mounted as a whole: `err sda has partitions: mount one of them`.
- `err already mounted at ...` for a device that is mounted.
- `readwrite` remounts with the flags the mount has (noatime, nodiratime, sync are read from /proc/mounts). `readonly`
  calls `sync()` first; a remount to read-only with files open for writing fails with `err busy` and changes nothing.

## Dirty file systems: the decision

- ext: dirty when the `VALID` bit of `s_state` is clear, or when `needs_recovery` is set (an unreplayed journal).
- FAT: dirty when bit 0 of the Windows NT `BS_Reserved1` byte is set (0x41 for FAT32, 0x25 for FAT12/16). This is
  the convention Windows uses; Linux's own FAT driver marks dirty in the FAT table instead, so a FAT volume last
  written by Linux may show `clean` even when it was not unmounted cleanly.
- exFAT: dirty when `VolumeFlags` bit 1 is set. NTFS: the flag is in `$Volume` and is not read: `unknown`.

A dirty file system is mounted like any other, and the reply says so with `state_before=dirty`. There is no refusal
and no `force`: the mount is read-only unless `rw` is given (`readwrite` later works too). Automount mounts a dirty
file system read-only as well. The state is shown by `info`/`list` (`state=dirty`) in any case. Caution: a read-write
mount of a dirty ext3/ext4 makes the kernel replay its journal, which writes to the disk; a read-only mount of a
file system that needs recovery may be refused by the kernel (`err mount: ...`).

## Discovery

- A netlink socket (`NETLINK_KOBJECT_UEVENT`, group 1) watches the kernel's uevents. A block uevent schedules a
  rescan 100 ms later; a rescan also runs every 5 s as a safety net.
- Without the uevent socket (and always with `-R`), `/sys/class/block` is rescanned every second.
- A rescan lists the partitions, and the disks that have none (a superfloppy). Sizes of 0 (an empty card reader
  slot) and the `ram`, `loop` and `zram` devices are skipped.
- A new device is announced after it has been seen for 1 s and its node `/dev/NAME` exists (wait at most 10 s).
  A device that vanishes or changes size gets `event remove`; a mount made by diskd is detached first (lazily,
  `MNT_DETACH`) and its directory removed, with `event unmount`.
- A new device with a known file system is mounted first (automount: read-only by default, `automount=2`
  read-write) and then announced: `event mount` (if it worked), then `event add`. At start, the present devices are
  handled the same way (nobody hears it).
- Autoupgrade (default on): a newly mounted device with `ALiLinux.abs` in its root gets `event upgrade ... file=`,
  then `/bin/aliupdate -p -d` writes it, keeping the settings (it checks the whole file before writing), deletes the file
  (a read-only mount is remounted read-write for that and back) and restarts the box (`event upgrade ... ok=1 reboot=1`).
  The flash held all of it already: the file is deleted, no restart (`ok=1 reboot=0`). Failed: `event upgrade ... ok=0`,
  the file stays, no restart. With `automount=0` the device is mounted read-only only to
  look for the file and unmounted again (no `event mount` for it).
  With `FORCE.000` (any content, may be empty) next to `ALiLinux.abs` the upgrade erases the settings (`aliupdate -d`,
  no `-p`), the Wi-Fi ones too. The image is checked first, then `FORCE.000` is deleted, then the flash is written; if
  `FORCE.000` cannot be deleted (write-protected stick), nothing is written. `FORCE.000` without `ALiLinux.abs` does nothing.
- `/dev` is managed by devtmpfs (`CONFIG_DEVTMPFS=y`), so the nodes are there when sysfs shows the device; diskd
  does not `mknod` them. It waits for them as described above.

## Configuration: /etc/diskd.conf

```
automount=1        # 0: none (only announced), 1: read-only at /mnt/LABEL (or /mnt/NAME), 2: read-write
autoupgrade=1      # 1: ALiLinux.abs in the root of a new device -> aliupdate -p -d (restarts); 0: off
#timeout=10        # s, /sys/block/DISK/device/timeout of each new disk (kernel: 30)
#eh_timeout=5      # s, .../device/eh_timeout: each command of the error handling (kernel: 10)
```

The last two are commented out by default: the kernel's values stay. `timeout` is how long one read/write command
of a USB disk may take before the SCSI error handling starts (abort, device reset, USB port reset); `eh_timeout` is
the limit for each command of that error handling. With the kernel's values a stick that hangs blocks its I/O for
about a minute or more before it is reset or taken offline; with 10/5 roughly half of that. A disk without
`device/timeout` (not SCSI) is skipped silently. The write-back limits (`vm.dirty_bytes`,
`vm.dirty_background_bytes`) are in `/etc/sysctl.conf`, applied by initd at boot.

Read at start. A missing file is written with these defaults and the schema as comments (`conf_default` in
diskd.c). Anything else in the file is reported on stderr (`/var/log/messages` under initd).

## Options of the daemon

`diskd [-R ROOT] [-S SOCKET]`. `-R ROOT` runs it on a test tree: `/sys`, `/dev`, `/proc` and `/etc` are read under
ROOT, and the device-changing system calls (`mount`, `umount2`, `SG_IO`) and netlink are never called: the checks
run and the reply says what would have been done (`err test mode: ...`). `benchmark` on a directory is allowed in
that mode.

## Testing

`make test` (`sock_test.sh`): builds the daemon and the client for the host with AddressSanitizer and UBSan, creates
a fake tree (superblocks of ext2 clean, ext3 dirty, FAT32, FAT16 dirty, exFAT, NTFS, unknown; a superfloppy;
an empty slot), and runs the checks: every command and its refusals, the events (a device appears and disappears in
the fake sysfs), busy, the protocol edge cases (empty, long, NUL, split, pipelined, CRLF, 5 clients, a client that
never reads), automount decisions, the optional settings (timeout, eh_timeout), and a check that the sanitizers stayed silent.

Not tested here: mount, unmount, readwrite and readonly on a real device (the remount itself, the event remount, the
busy refusal of readonly); the benchmark on a real disk; SG_IO and the spin-down of a disk;
netlink with real uevents (only the socket opening, as a normal user, was run on the host); the flash/rotating
classification of a USB disk; the MIPS build was not run (no emulator on the host; it was only built).

## Limits

- Probing a device (`list`, `info`, the rescan) reads 4 KiB from it in the main loop; a hung device stalls the
  daemon until the read returns. A sleeping disk is woken by its first read.
- `force` on `unmount` kills the processes whose working directory or open files are under the mountpoint
  (SIGTERM, then SIGKILL after 1 s). It does not ask.
- One job at a time; a benchmark of 16 MiB on a slow stick takes several seconds.
- Replies and events are limited to 639 bytes per line; the mountpoint is at most 127 bytes.
- A benchmark: syncfs, 256 writes of 64 KiB through the page cache, fsync (in the time); drop_caches, 64 reads of 256 KiB.
  Buffers: 64 KiB (write) and 256 KiB (read, mmap), one at a time.
- The `ext2`/`ext3`/`ext4` drivers are not in the board's kernel defconfig (`ali_c3503d_defconfig` has no
  `CONFIG_EXT*`): on this board `mount` of ext gives `err fs not supported: ext4` until the kernel has them.
  `info` still reports the file system. vfat (`CONFIG_VFAT_FS`) and SCSI (`CONFIG_BLK_DEV_SD`, SG_IO) are built in.
