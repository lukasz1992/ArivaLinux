# kernel/

The SDK's kernel is the pristine CIP tree (`linux-cip-$CIP_VER`, `sdk.conf`) plus two kinds of change:

| path | what | how it gets into the tree |
|---|---|---|
| `kernel/files/` | every file the SDK **adds** to the kernel (SoC platform code, drivers, headers, the defconfig, `scripts/adjust_autoksyms.sh`), as a mirror of the kernel tree | copied 1:1 (`cp -a kernel/files/. <tree>`) |
| `kernel/patches/` | changes to files that **exist in CIP** (Kconfig/Makefile entries, the no-MMU port, kbuild backports, small tunables) | `git apply`, in numeric order |
| `boards/<board>/files/` | the board's added files (board file, remote keymap) | copied after `kernel/files/` |
| `boards/<board>/patches/` | the board's changes to CIP files and to files of `kernel/files/` (its Kconfig entry and Makefile line) | `git apply` after `kernel/patches/` |
| `patches/optional/` | development patches, not in the image | `EXTRA_PATCHES=...` |

`scripts/30-kernel.sh` does it in this order: unpack CIP, copy `kernel/files/`, copy `boards/$BOARD/files/`, apply
`kernel/patches/0*.patch`, apply `boards/$BOARD/patches/0*.patch`, then `EXTRA_PATCHES`.

## Rules

- **files/ only adds.**  No path in `kernel/files/` or `boards/<board>/files/` exists in CIP, and the board never
  overrides a file of `kernel/files/` (it patches it).  A change to an SDK file is made in the file itself, never as a patch.
- **patches/ only modifies.**  No patch creates, deletes or renames a file or changes a mode (new files go to `files/`).
  Common patches touch only CIP files.  Board patches touch CIP files or files of `kernel/files/`; nothing common depends on a board.
- **Small and by topic.**  One subsystem or one feature per patch; a new driver's patch is just its Kconfig/Makefile entries.
  No binaries (busybox is built, firmware comes from linux-firmware).
- **Numbering.**  `NNNN-topic.patch`, four digits from 0001, in the order they are applied, no gaps; a later patch may depend on an
  earlier one touching the same CIP file (e.g. `arch/mips/Kconfig`), so the order matters.  New patches are appended; when a patch is
  dropped or two are merged the series is renumbered (`tools/export-kernel-patches.sh` does it).  Board patches are numbered separately.
- Patches are `git format-patch --zero-commit -U2 --minimal -N --no-signature` output (abbrev 8); the header's last line
  `Old series:` names the patch(es) of the earlier layout (`backups/old-kernel-patches/`) it came from.

## Adding a driver

1. Put the source and its headers into `kernel/files/` at their kernel paths, e.g. `kernel/files/drivers/media/foo.c`,
   `kernel/files/include/linux/platform_data/foo.h` (a board-only driver: `boards/<board>/files/`).
2. Add the `config FOO` entry and the `obj-$(CONFIG_FOO) += foo.o` line to the existing `Kconfig`/`Makefile` as a small
   patch: in a tree from `tools/kernel-tree.sh`, commit the two hunks and export (below), or by hand
   `git diff -U2 --minimal` in an unpacked tree, with a format-patch header.  If the Kconfig/Makefile is itself in
   `kernel/files/` (e.g. `arch/mips/ali-c3503d/`), edit it there instead.
3. Enable it in `kernel/files/arch/mips/configs/ali_c3503d_defconfig`, `configs/kernel.frag` or `boards/<board>/kernel.frag`.
4. `scripts/verify-kernel-tree.sh`, then `scripts/30-kernel.sh`.

## Working on the series in git

```sh
tools/kernel-tree.sh /dev/shm/kt            # CIP as `pristine`, then: "SDK files: kernel/files" (tag sdk-files),
                                            # one commit per kernel/patches/*, "SDK files: boards/B/files"
                                            # (tag sdk-board-files), one commit per board patch
# ... edit; a changed or new SDK file: amend it into its "SDK files" commit (git commit --fixup + rebase -i --autosquash);
#     a change to a CIP file: a commit of its own or a fixup into the patch of that topic ...
tools/export-kernel-patches.sh /dev/shm/kt  # writes kernel/files, kernel/patches, boards/B/files, boards/B/patches back
scripts/verify-kernel-tree.sh               # rules above + every patch applies cleanly onto CIP + files
```

`export-kernel-patches.sh` refuses a patch commit that adds/deletes/renames a file and a common commit that changes a file
of `kernel/files/`, so the rules hold after every export.  Simple edits of an SDK file need no git tree at all: edit it in
`kernel/files/`.

## Checking

`scripts/verify-kernel-tree.sh` (seconds, no compiler): unpacks CIP, checks the rules above, copies the files and applies
every patch (`git apply`: exact context, no fuzz).  Options: `-k DIR` keeps the resulting tree; `-c REF [-b BREF]`
compares it (`diff -r` and file modes/types) with a reference: a kernel tree, or an older series applied onto CIP, e.g.

```sh
scripts/verify-kernel-tree.sh -c backups/old-kernel-patches/patches-kernel -b backups/old-kernel-patches/boards-ferguson-ariva54-patches
```

(the layout of 2026-12-13 was checked like this: identical to the earlier 24 + 2 patch series, bit for bit).

## Contents

`kernel/files/`: `arch/mips/ali-c3503d/` (SoC platform: setup, INTC, devices, GPIO, WDT, RTC, I2C SCB, OTP, debugfs,
DVB devices, initramfs list, Kconfig/Makefile/Platform), `arch/mips/configs/ali_c3503d_defconfig`,
`arch/mips/include/asm/{mach-ali/,pgtable_no.h,uaccess_no.h}`, `arch/mips/mm/ioremap-nommu.c`, drivers
(`auxdisplay/fd650.c`, `media/ali-{ve,vpo,sgdma}.c`, `media/dvb-core/ali-dmx.c`, `media/dvb-frontends/ali_{s3505,m3031}.c`,
`media/rc/ali-ir.c`, `mtd/devices/ali-sflash.c`, `video/fbdev/ali-{gma,hdmi}.c` (the 2D engine `ge.c` is in the platform directory), `sound/mips/ali-snd.c`), headers
(`include/linux/platform_data/`, `include/uapi/linux/ali-{ve,vpo,ge}.h`), `scripts/adjust_autoksyms.sh`.

Common patches (`kernel/patches/`):

| patch | contents |
|---|---|
| 0001 | no-MMU port (the C3503D has no TLB): CIP TLB-uniquify backport (tlb-r4k.c); MIPS_NOMMU skeleton (Kconfig, cpu-probe); gating of TLB/page-table/vdso code (the nommu headers are in files/); nommu entry (userland in kernel mode), FDPIC binfmt on MIPS, /dev/mem KSEG1; modules built without -mlong-calls; CPU_NO_FPU (FPU emulator and context left out); FDPIC default user stack 32 KiB without PT_GNU_STACK; nommu mappings of 128 KiB and more from the high-block zone; TLS pointer word (auxv AT_MIPS_NOMMU_TP) |
| 0002 | the platform and its drivers in the build: the platform in arch/mips Kconfig/Kbuild (selects CPU_NO_FPU), setup hook, fb.h; Kconfig/Makefile of the IR, SPI NOR, GMA/HDMI and sound drivers, the FD650K/TM1650 front panel, the S3505/M3031 frontend, the video engine (VE/VPO/SGDMA) and DMX0; smaller dvr ring; crypto: no forced default RNG for IV generators; MTD_RO_CHAR option for read-only /dev/mtdNro |
| 0003 | size and tunables: CONFIG_TRIM_UNUSED_KSYMS backport; LD_DEAD_CODE_DATA_ELIMINATION backport; at most 4 ptys, request queue depth 1 |

(Earlier the series was 18 patches, one per item; the tree they give is identical to this one, bit for bit.)

Board patches (`boards/ferguson-ariva54/patches/`, files in `boards/ferguson-ariva54/files/`):

| patch | contents |
|---|---|
| 0001 | the Ariva 54 board: registers the RCU540 keymap (rc keymaps Makefile, rc-map.h); ALI_BOARD_ARIVA54, the OSD size choice and the board-ariva54.o line in `arch/mips/ali-c3503d/` |

## Power-off (ali-pmu, `arch/mips/ali-c3503d/pmu.c`)

The SoC cannot cut its own supply: the vendor firmware copies a 13 500-byte program into the PMU window (0xB8050000),
sets the CPU-to-MCU request bits and waits until the 8051 MCU switches the standby supply off.  `pmu.c` does the same
(sequence in `pmu-seq.h`, the program in `pmu-mcu.h`, sha256 784e6d97...).  `pm_power_off` is set only on an A54 (chip word
0x3503D000).  The kernel's `kernel_power_off()` runs `device_shutdown()` first; the power-off itself runs with interrupts
disabled and does not return.  Userspace must `sync` and unmount before it asks for the power-off.

| how | what |
|---|---|
| `reboot(LINUX_REBOOT_CMD_POWER_OFF)`, `halt -p` | `pm_power_off` |
| `echo 1 > /sys/devices/platform/ali-pmu/arm` then `echo 1 > .../poweroff` | sysfs power-off; the write without a prior `arm` fails with EPERM, `arm` is used up by it |
| `cat .../wake_reason` | `pmu_resume type=N` when the MCU signature 'P','M','U' is at 0xB8000590..592, else `cold_boot` (read only) |
| `cat .../mailbox` | the 16 mailbox bytes at 0xB805D200 (read only) |

busybox: `CONFIG_HALT` and `CONFIG_POWEROFF` are off in `configs/busybox.frag`, so there is no `poweroff` command yet.  To
get one, set both to `y` there (not done: busybox stays as it is).  Until then, use the sysfs path above.

Test plan on the board (each step only after the previous one is clean; keep the UART attached):

1. Read `wake_reason` and `mailbox`; boot log shows `PMU at ... power-off through the MCU`.  No writes.
2. `sync`, then `echo 1 > .../arm` and `echo 1 > .../poweroff` with the UART attached and the power cable within reach.
   If the box does not go off, the MCU did not cut the supply: the power-off loop gives up after about 5 s and the
   kernel reboots through the watchdog (without the watchdog driver it stays in the loop with interrupts disabled;
   then pull the mains plug, step 3).
3. Recovery in any case: pull the mains plug.  The next boot reads `wake_reason`: `pmu_resume` after a power-key
   exit, `cold_boot` after a plug pull (the MCU writes the signature only on its power-key exit).
