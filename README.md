# ALiLinux SDK: Linux for the Ferguson Ariva 54

Linux for the **Ferguson Ariva 54** DVB-S2 receiver (SoC ALi **C3503D**, MIPS32, no MMU, 64 MiB RAM), built from source.

## In short

| | |
|---|---|
| **What** | a complete firmware image (`maincode.abs`) built from source: kernel, drivers, userland, flashable image |
| **Kernel** | CIP 4.4.302 without MMU (the C3503D has no TLB), 16 patches (15 common, 1 board) + SDK files (`kernel/`) |
| **Hardware** | DVB-S/S2 tuner and demux (DVB API), hardware MPEG-2 and H.264 video, HDMI, audio, OSD (1920x1080, 8 bpp palette, page flip, 2D engine), SPI flash, USB host (mass storage, Wi-Fi dongles), IR remote, front panel, RTC, watchdog, power off |
| **Daemons** | `initd` (PID 1), `networkd` (Wi-Fi: Open, WPA2, WPA3-SAE, OWE; Ethernet code, but no Ethernet driver in the default image), `diskd`, `pvrd` (recording), `aliplayerd` (playback: TS, MP4, MPEG-PS, MP3, WAV; seek in seconds), `application` (`/bin/application`, the television application on the screen, worked with the remote control; see below).  All are started by `initd` |
| **Control** | text commands on UNIX sockets (tables below) |
| **Access** | telnet and UART, root, no password |
| **Build** | `scripts/run-all.sh`, result in `dist/ferguson-ariva54/maincode.abs` |

## Ready-made firmware

If you don't want to build from source, a ready-to-flash **`maincode.abs`** for the Ferguson Ariva 54 is attached to the
[GitHub Releases](https://github.com/lukasz1992/ArivaLinux/releases) of this repository (current release: **3.0**;
earlier builds are under the `1.0` and `2.0` tags).  Download the `.abs` file and follow [Flashing](#flashing) below.
The release archives also contain `vmlinux`, `System.map`, `kernel.config`, `BUILD-INFO` and `SHA256SUMS` so you can
verify the download.

## Screenshots

The television application on the Ariva 54 (1080p50, Polish):

| Main menu | Channel list with satellite logos |
|---|---|
| ![Main menu](screenshots/01-main-menu.jpg) | ![Channel list](screenshots/02-channel-list.jpg) |

| Programme guide | TVP VOD |
|---|---|
| ![EPG](screenshots/03-epg.jpg) | ![TVP VOD](screenshots/04-tvp-vod.jpg) |

## Build

Needs a Linux host with `make tar xz bzip2 git curl openssl python3 readelf patch mksquashfs`, a C compiler, `depmod` (kmod) on the PATH and
enough free disk.  Sources are downloaded and checked by SHA-256 (`scripts/checksums.sha256`).

```sh
git clone https://github.com/lukasz1992/ArivaLinux.git && cd ArivaLinux
git checkout github-release
scripts/run-all.sh        # fetch -> toolchain -> userspace -> kernel -> maincode.abs -> dist/
```

`networkd` always has WPA3-SAE and OWE besides Open and WPA2-PSK (there is no build switch).  The first run builds the musl cross
toolchain too (`MUSL_TC` points at an existing `mipsel-linux-musl-` toolchain to skip that).  The result is
**`dist/ferguson-ariva54/maincode.abs`** (plus `vmlinux*`, `System.map`, `kernel.config`, `BUILD-INFO`, `SHA256SUMS`).
The work trees go to `BUILD_DIR`, by default in `/dev/shm`; the toolchain needs 12 GB there, so on most hosts point it to a
disk: `BUILD_DIR=$PWD/build scripts/run-all.sh`.  Stages can be run one by one (`scripts/00-fetch.sh` ... `95-dist.sh`).  No flash dump or vendor firmware is needed: the
chunk header comes from `boards/ferguson-ariva54/board.conf`.

## Flashing

- **From the original firmware:** put `maincode.abs` on a USB stick and flash it as `maincode` with the OEM software update.
- **From Linux (this image):** copy the file to the receiver (for example `busybox nc -l -p 9999 > /tmp/f` on the box and
  `nc BOX 9999 < maincode.abs` on the host), check it with `aliupdate -c /tmp/f` (writes nothing), then run `aliupdate -p /tmp/f`
  **in the foreground** of a session that stays open (about 3 minutes).  After `N of N blocks written, verified` the box
  always restarts by itself (its root file system has changed under it).
  `-p` keeps the settings (Wi-Fi, passwords: `rootfs_data`); without it they are erased and the box starts as new.
  `-d` deletes the file after a good write.

Only the maincode chunk is written.  A box that does not boot has to be recovered over its UART (115200 baud, 8E1).
No warranty: flashing a receiver can make it unusable.

## What runs

- **Wi-Fi / network:** `networkd` uses the Wi-Fi settings made with the OEM software (it reads them from the receiver's
  settings partition), or Ethernet when a cable is plugged in; DHCP unless the settings say static.
- **Login:** `telnetd` listens on port 23 (and the UART console), user **root, no password**.  Set `ROOT_PASSWORD` in
  `sdk.conf` to build an image with one.  Use it on a trusted network only.

## Known bugs

- Output mode 1080p60, live preview in the menu: the picture scaled down to 960x540 loses synchronisation and flickers
  (artefacts, mostly in its right part). Seen with a 1920x1088 interlaced H.264 channel. The same picture on the full
  screen is right, and so is the preview at 1080p50. The likely cause: at 1:2 the video layer must read a whole source
  line in every output line, and a line at 60 Hz is 17 % shorter than at 50 Hz. A smaller source area (the `crop`
  attribute of `/sys/devices/platform/ali-vpo`) makes it better. Workaround: 1080p50 or "Auto".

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

**aliplayerd** (`/run/aliplayerd.sock`): plays a file or the tuner's stream: MPEG-2 and H.264 video in
hardware, audio decoded in software (MPEG audio Layer II/III, AC-3, E-AC-3, AAC, PCM) or passed through to HDMI.
Containers: TS (188/192/204 byte packets), MP4/MOV, MPEG-PS, MP3, WAV; the format is found by content.

| command | what |
|---|---|
| `open PATH [vpid=P] [apid=P] [audio=pcm\|raw]` | choose a file; P is `0` (none), `auto` or a PID; `raw`: AC-3 and DTS undecoded to HDMI |
| `live N [vpid=P] [apid=P] [audio=pcm\|raw] [reserve=MS]` | choose the stream of tuner N (`/dev/dvb/adapterN`); `reserve`: ms to collect first, for a stream that comes over the network; `open` and `live` replace what is selected or playing |
| `play`, `pause`, `stop` | start or resume (the reply carries the PIDs found), hold the picture, end the source |
| `seek SECONDS\|+SECONDS\|-SECONDS` | go to a time in the file or step from here (fractions allowed) |
| `status`, `info` | state, position and duration, PIDs, file; video, audio and kernel buffer info |
| `mute [on\|off]`, `volume [N\|+[N]\|-[N]]` | the sound card's switch and level |

**application** (no socket: it is worked with the remote control and drives the daemons above):

| menu | what |
|---|---|
| Television, Radio | channel list, favourites, programme guide, subtitles and teletext, timeshift; satellite and internet radio |
| Multimedia | recordings, files on the disks, timers |
| Installation | channel scan, dish (DiSEqC 1.0), tuner and signal, channel editor, advanced (virtual tuner: a SAT>IP server's streams over HTTP) |
| Settings | picture and sound, network, language (Polish, English), time, appearance (channel logos), recording, system (PIN, telnet, information) |
| Services | TVP VOD, ARTE, Rakuten TV |

HTTPS connections do not check the server's certificate.

## Layout

`sdk.conf` (configuration) | `scripts/` (stages `00-fetch` ... `95-dist`) | `toolchain/` (musl-cross-make recipe) | `kernel/` (`files/` added to the
kernel, `patches/` of CIP files, see `kernel/README.md`) | `boards/<board>/` (`board.conf`, `modules.list`, files, patches, rootfs overlay) |
`configs/` (kernel and busybox fragments) | `rootfs/skeleton/` | `userspace/` (the daemons above, `application`, `modalias`) | `screenshots/` |
`tools/` (`mkabs.py` packs the chunk; `kernel-tree.sh`, `export-kernel-patches.sh` edit the kernel patches as git commits) |
`patches/optional/` (development patches, not in the image).

## Kernel modules

The WiFi core and the ALi drivers are built in; the USB WiFi dongle drivers are modules: `rt2800usb` in the default image, `rtl8xxxu` and `mt7601u` as options (`RTL8XXXU=on`, `MT7601U=on`).  Only the
modules named in `boards/<board>/modules.list` (and their dependencies) and their firmware (from linux-firmware, checked by
SHA-256) are put into the root file system (squashfs, see below): each is loaded by `/sbin/modalias` when a
matching USB device appears.  The kernel exports only the symbols those modules use (`CONFIG_TRIM_UNUSED_KSYMS`);
a module built outside the SDK needs its symbols in `configs/ksyms-keep.txt`.

## Adding a board

1. `boards/<name>/files/arch/mips/ali-c3503d/board-<name>.c` defining `struct ali_board` (RAM size, flash partitions,
   devices, remote keymap), a small patch in `boards/<name>/patches/` for its Kconfig/Makefile entries (see `ferguson-ariva54`).
2. `boards/<name>/board.conf` (`BOARD_DEFCONFIG`, `BOARD_HOSTNAME`, `MAINCODE_*`), `modules.list`, optionally `rootfs/` and `kernel.frag`.
3. `BOARD=<name> scripts/run-all.sh`.

A driver the SoC does not have goes into `kernel/files/` with a small Kconfig/Makefile patch in `kernel/patches/`.
`scripts/verify-kernel-tree.sh` checks that the patches apply cleanly onto CIP + files.

## Root file system, options and extras

- **Root:** a squashfs (zlib) behind the kernel in the maincode partition, mounted by the kernel as `/` (there is no
  initramfs); `initd` puts a jffs2 overlay on it, on `rootfs_data` (the tail of the partition).  `aliupdate`
  writes the squashfs job together with the chunk; without `-p` that empties `rootfs_data`,
  with it the settings are kept (moved when the new squashfs is longer).  Files in the squashfs cost no RAM.
- **Memory:** `kernelcore=24M` (ZONE_MOVABLE for large no-MMU exec mappings), 512 KiB page blocks (`CONFIG_PAGEBLOCK_ORDER=7`, patch 0010: many more
  free blocks for exec on no-MMU), `posix_fadvise(DONTNEED)` after format probes and benchmarks.
- **Options** (`sdk.conf`, `extras/` is optional; only NTFS and exFAT are ON by default, the rest is off;
  switch per build with `NTFS=off`, `EXFAT=off`, `RTL8XXXU=on`, `MT7601U=on`, `WIREGUARD=on`, e.g. `RTL8XXXU=on scripts/run-all.sh`): NTFS (read/write, built into the kernel from `extras/ntfs`, Linux 7.3.10 sources +
  4.4 compat patch), exFAT (read/write, the same way from `extras/exfat`), `rtl8xxxu` (Realtek USB Wi-Fi dongles, module, `extras/rtl8xxxu`: the driver of Linux 7.3.10,
  `patches/` what 4.4 needs; firmware for the RTL8192EU only, other chips: add theirs to its `modules.list`), `mt7601u` (MediaTek MT7601U, module).  WireGuard (its kernel prerequisites: `WIREGUARD=on`),
  `wgctl` and `satipd` are built outside the image and installed into the overlay (`extras/`).
- **Toolchain** (`toolchain/patches/`): static PIE for musl and GCC.  No MIPS16 anywhere (it faults on this CPU: the
  compiler wrapper refuses `-mips16`, the image build fails on a binary with the MIPS16 flag); the userland uses LTO, `-Os`
  and no `.eh_frame` (`SDK_STRIP`).
- **diskd** also does autoupgrade (`ALiLinux.abs` in the root of a stick; with `FORCE.000` next to it the settings are erased), `automount=0|1|2`, `version` and `quit`.
