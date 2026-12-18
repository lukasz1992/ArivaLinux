# patches/

The kernel layer (new files in `kernel/files/`, patches of CIP files in `kernel/patches/`, the board's in
`boards/<board>/files/` and `boards/<board>/patches/`) is described in `kernel/README.md`.  The series used before
2026-12-13 (`patches/kernel/0001-0024` + board `0001-0002`, whole new files inside patches) is kept in
`backups/old-kernel-patches/`; the new layout builds the same tree bit for bit.

`patches/optional/` holds patches that are not part of the image; they apply on top of the full tree (after the board
patches): `dev-watchdog-feeder.patch` (a kernel timer feeds the watchdog, so a hang resets the box; timeout in
`/sys/module/dev_watchdog/parameters/timeout`, default 5 s; development only), `mac80211-station-only-no-legacy-ciphers.patch`
and `stack-hwm.patch`.  Pass them with `EXTRA_PATCHES=...` to `scripts/30-kernel.sh`; `EXTRA_FRAG=configs/debug.frag`
adds the matching development kernel configuration (verbose boot, panic on oops).
