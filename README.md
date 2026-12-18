# ALiLinux SDK: Linux for the Ferguson Ariva 54

Linux for the **Ferguson Ariva 54** DVB-S2 receiver (SoC ALi **C3503D**: MIPS32 4Kc, single core, no MMU, 64 MiB RAM):
Linux 4.4.302-cip115 in a no-MMU configuration with a static-PIE musl userland (busybox and a few small daemons).  The SDK
builds the whole image, `maincode.abs`, which replaces the receiver's firmware chunk.  Boards live in `boards/`; today there
is one, `boards/ferguson-ariva54`.

## Build

Needs a Linux host with `make tar xz bzip2 git curl openssl python3 readelf`, a C compiler, `depmod` (kmod) on the PATH and
enough free disk.  Sources are downloaded and checked by SHA-256 (`scripts/checksums.sha256`).

```sh
git clone https://github.com/lukasz1992/ArivaLinux.git && cd ArivaLinux
git checkout github-release
WPA3=1 scripts/run-all.sh        # fetch -> toolchain -> userspace -> kernel -> maincode.abs -> dist/
```

`WPA3=1` builds `networkd` with WPA3-SAE and OWE (without it: Open and WPA2-PSK).  The first run builds the musl cross
toolchain too (`MUSL_TC` points at an existing `mipsel-linux-musl-` toolchain to skip that).  The result is
**`dist/ferguson-ariva54/maincode.abs`** (plus `vmlinux*`, `System.map`, `kernel.config`, `BUILD-INFO`, `SHA256SUMS`).
Stages can be run one by one (`scripts/00-fetch.sh` ... `95-dist.sh`).  No flash dump or vendor firmware is needed: the
chunk header comes from `boards/ferguson-ariva54/board.conf`.

## Flashing

- **From the original firmware:** put `maincode.abs` on a USB stick and flash it as `maincode` with the OEM software update.
- **From Linux (this image):** copy the file to the receiver (for example `busybox nc -l -p 9999 > /tmp/f` on the box and
  `nc BOX 9999 < maincode.abs` on the host), check it with `aliupdate -n /tmp/f` (writes nothing), then run `aliupdate /tmp/f`
  **in the foreground** of a session that stays open (about 3 minutes).  Reboot only after `N of N blocks written, verified`.

Only the maincode chunk is written.  A box that does not boot has to be recovered over its UART (115200 baud, 8E1).
No warranty: flashing a receiver can make it unusable.

## What runs

- **Wi-Fi / network:** `networkd` uses the Wi-Fi settings made with the OEM software (it reads them from the receiver's
  settings partition), or Ethernet when a cable is plugged in; DHCP unless the settings say static.
- **Login:** `telnetd` listens on port 23 (and the UART console), user **root, no password**.  Set `ROOT_PASSWORD` in
  `sdk.conf` to build an image with one.  Use it on a trusted network only.

## Daemons and their commands

`initd` (PID 1) starts the daemons listed in `/etc/initd.conf` and restarts any that dies.  Each of the others listens on a
UNIX socket in `/run` (root only) and speaks one text line per request; a request gets zero or more `+ ...` data lines and
one final `ok ...` or `err ...` line.  `help` lists the commands.  Numbers: decimal or `0x` hex.  The full protocol
(fields, events, errors) is the header comment of each `userspace/<daemon>/proto.h` (`userspace/aliplay/daemon/proto.h`).

**networkd** (`/run/networkd.sock`): Ethernet or Wi-Fi (Open, WPA2-PSK, WPA3-SAE, OWE) with its own DHCP client.

| command | what |
|---|---|
| `status` | interface, state (`off down scanning connecting dhcp up`), SSID, BSSID, channel, security, rssi, address |
| `scan` | access points in range, with security and whether the network is saved |
| `list` | saved networks (up to 3, read from the receiver's settings) |
| `connect [N\|SSID]` | connect to saved network N or SSID (no argument: any) |
| `join SSID PASSPHRASE` | a WPA2/WPA3 network for this run only (RAM, nothing stored, the passphrase is never printed) |
| `reconnect`, `disconnect` | start over; drop the link and stay off |
| `dhcp`, `static IP MASK GW DNS [DNS2]` | address mode |
| `iface auto\|eth0\|wlan0` | interface choice |
| `events [on\|off]` | `event link\|state\|wifi\|ip ...` lines |

**diskd** (`/run/diskd.sock`): USB/SATA disks (ext2/3/4, vfat, exFAT, NTFS where the driver is present), automount read-only.

| command | what |
|---|---|
| `list`, `info [DEV]` | devices: fs, label, uuid, size, rotating or flash, state, mount point |
| `mount DEV [MP\|-] [ro\|rw]`, `unmount DEV\|MP [force]` | mount (read-only unless `rw`), unmount |
| `readwrite DEV\|MP`, `readonly DEV\|MP` | remount |
| `benchmark DEV\|MP` | 16 MiB direct write and read, MB/s |
| `sleep DEV`, `wake DEV` | spin a rotating disk down or up |
| `events` | `event add\|remove\|mount\|remount\|unmount ...` |

**pvrd** (`/run/pvrd.sock`): records transport-stream PIDs from the tuner to a file (one recording at a time).

| command | what |
|---|---|
| `record FILE PID[,PID...] [cache=KB] [limit=N[s\|K\|M\|G]] [pmt=PID]` | start; PAT, PMTs and PCR PIDs are added, so the file plays in `aliplayerd` |
| `stop` | end the recording (cache written, file synced): `bytes= sec= drops=` |
| `status` | state, bytes written and cached, drops, bit rate, disk speed, memory |
| `add_pid PID`, `del_pid PID` | change the PIDs of the running recording |
| `events [on\|off]` | `record_started`, `record_stopped`, `cache`, `disk_slow`, `mem_low`, `error` |

**aliplayerd** (`/run/aliplayerd.sock`; client `aliplay`): plays a file or the tuner's stream: MPEG-2 and H.264 video in
hardware, audio decoded in software (MPEG audio Layer II/III, AC-3, E-AC-3, AAC, PCM) or passed through to HDMI.
Containers: TS (188/192/204 byte packets), MP4/MOV, MPEG-PS, MP3, WAV; the format is found by content.

| command | what |
|---|---|
| `open PATH [vpid=P] [apid=P] [audio=pcm\|raw]` | choose a file; P is `0` (none), `auto` or a PID; `raw`: AC-3 and DTS undecoded to HDMI |
| `live N [vpid=P] [apid=P] [audio=pcm\|raw]` | choose the stream of tuner N (`/dev/dvb/adapterN`); `open` and `live` replace what is selected or playing |
| `play`, `pause`, `stop` | start or resume (the reply carries the PIDs found), hold the picture, end the source |
| `seek SECONDS\|+SECONDS\|-SECONDS` | go to a time in the file or step from here (fractions allowed) |
| `status`, `info` | state, position and duration, PIDs, file; video, audio and kernel buffer info |
| `mute [on\|off]`, `volume [N\|+[N]\|-[N]]` | the sound card's switch and level |

## Layout

| path | contents |
|---|---|
| `sdk.conf` | configuration: directories, versions, compiler flags, `BOARD`, `ROOT_PASSWORD` |
| `scripts/` | stage scripts (`00-fetch` ... `95-dist`), `lib.sh`, `pack-modules.py` |
| `toolchain/` | recipe for the musl toolchain (musl-cross-make: GCC 16.2, binutils 2.47, musl 1.2.6) |
| `kernel/files/`, `kernel/patches/` | what the SDK adds to the kernel (SoC platform, drivers, headers, defconfig) and the patches of CIP files: no-MMU port, platform and drivers in the build, size and tunables (see `kernel/README.md`) |
| `boards/<board>/` | `board.conf`, `modules.list`, `files/`, `patches/`, `rootfs/` overlay |
| `configs/` | kernel and busybox configuration fragments; `debug.frag` turns on debug output and KALLSYMS |
| `rootfs/skeleton/` | files common to all images (`initd.conf`, `S05modules`) |
| `userspace/` | `initd`, `networkd`, `diskd`, `pvrd`, `aliplayerd` (+ client `aliplay`), `modalias`; diagnostic tools (`alifb`, `m2vplay`, `vpotest`, `alisocket`), built but not in the image |
| `tools/` | `mkabs.py` (maincode chunk packer), `kernel-tree.sh` and `export-kernel-patches.sh` (work on the kernel patches as git commits) |
| `patches/optional/` | development patches, not in the image (`EXTRA_PATCHES=`) |

## Kernel modules

The WiFi core and the ALi drivers are built in; the USB WiFi dongle drivers (`rt2800usb`, `mt7601u`) are modules.  Only the
modules named in `boards/<board>/modules.list` (and their dependencies) and their firmware (from linux-firmware, checked by
SHA-256) are put into the initramfs: `name` is loaded at boot, `?name` only shipped and loaded by `/bin/modalias` when a
matching USB device appears.  The kernel exports only the symbols those modules use (`CONFIG_TRIM_UNUSED_KSYMS`);
a module built outside the SDK needs its symbols in `configs/ksyms-keep.txt`.

## Adding a board

1. `boards/<name>/files/arch/mips/ali-c3503d/board-<name>.c` defining `struct ali_board` (RAM size, flash partitions,
   devices, remote keymap), a small patch in `boards/<name>/patches/` for its Kconfig/Makefile entries (see `ferguson-ariva54`).
2. `boards/<name>/board.conf` (`BOARD_DEFCONFIG`, `BOARD_HOSTNAME`, `MAINCODE_*`), `modules.list`, optionally `rootfs/` and `kernel.frag`.
3. `BOARD=<name> scripts/run-all.sh`.

A driver the SoC does not have goes into `kernel/files/` with a small Kconfig/Makefile patch in `kernel/patches/`.
`scripts/verify-kernel-tree.sh` checks that the patches apply cleanly onto CIP + files.
