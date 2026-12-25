/* proto.h: diskd's control socket and its line protocol (shared by diskd and the disk client).
 *
 * A UNIX stream socket (DISKD_SOCK, mode 0600: root only), up to 4 clients.  Text lines, '\n' terminated, in both
 * directions.  Requests are at most DISKD_LINE_MAX - 1 bytes plus the newline; a longer one gets "err line too long"
 * and the rest up to '\n' is dropped.  An empty line: "err empty".  Replies may be longer (DISKD_LINE_OUT).
 *   request:  WORD [ARG...]\n
 *   reply:    zero or more data lines "+ ...", then exactly one final line "ok ..." or "err ...".
 *   stream:   the final line "ok stream ..." (events): the connection stays open and gets "event ..." lines.
 *   event:    "event ..." lines, asynchronous, only to clients that sent "events" (up to 4 clients).  An event can
 *             come between the lines of a reply.
 * Requests are answered in order: a mutating command (mount, unmount, benchmark, sleep, wake) runs in a worker
 * thread, and its client gets no further reply until the final line of that command has been sent.  Another
 * mutating command meanwhile (from any client) gets "err busy".  info, list, events and the rest always work.
 * A client that does not read its replies (socket buffer full) is disconnected: it never stalls the daemon.
 *
 * Requests (DEV is a name such as sda1, or /dev/sda1; MP is an absolute path, "-" = default):
 *   help                       + lines with the command list, ok help
 *   list                       + dev=... (one per device: partitions, and disks without partitions)   ok list COUNT
 *   info [DEV]                 as list, for one device (a partitioned disk: its partitions)           ok info COUNT
 *   mount DEV [MP|-] [ro|rw]   mount; read-only unless "rw" (words, or comma separated); noatime and nodiratime
 *                              always.  no MP: /mnt/LABEL or /mnt/NAME (made when missing).  A dirty file
 *                              system is mounted too: the reply says state_before=dirty (see the README).
 *                              ok mount dev=... mountpoint=... fs=... ro=0|1 [state_before=dirty]
 *   unmount DEV|MP [force]     sync, umount2.  force: first stops the processes that use the mountpoint (SIGTERM,
 *                              then SIGKILL after 1 s).  A directory made by mount is removed.   ok unmount dev=...
 *   readwrite DEV|MP           remount read-write (MS_REMOUNT; noatime, nodiratime and sync are kept).  Allowed on a
 *                              dirty file system.  EBUSY is not expected here.   ok readwrite dev=... mountpoint=... ro=0
 *   readonly DEV|MP            sync, then remount read-only.  Files open for writing: "err busy: ..." and nothing
 *                              changes (no force).                          ok readonly dev=... mountpoint=... ro=1
 *   benchmark DEV|MP           syncfs, then 16 MiB written in 64 KiB blocks (page cache, fsync timed) and read back
 *                              in 256 KiB reads after drop_caches, on a read-write mounted file system.
 *                              "err mounted read-only" on a read-only mount (use readwrite).
 *                              ok write_mibs=N read_mibs=N dev=...      (MiB/s: 2^20 bytes per second, whole, rounded down)
 *   sleep DEV                  spin the disk down: SCSI START STOP UNIT (start=0) through SG_IO.  Rotating only:
 *                              "err not rotational" for flash.                          ok sleep dev=... disk=...
 *   wake DEV                   START STOP UNIT (start=1).                               ok wake dev=... disk=...
 *   events                     "ok stream events", then the event lines
 *
 * Device lines (list, info, event add), one token per key, all on one line:
 *   dev=sda1 disk=sda size_bytes=N fs=ext2|ext3|ext4|vfat|exfat|ntfs|unknown label=... uuid=...
 *   type=rotating|flash|unknown state=clean|dirty|unknown mounted=yes|no mountpoint=...|- ro=0|1
 *   vendor=... model=...
 * Events:
 *   event add dev=...                 (the device line above) a device is ready for use (its node exists)
 *   event remove dev=...              the device is gone
 *   event mount dev=... mountpoint=... fs=... ro=0|1       a mount made by diskd finished (also automount)
 *   event remount dev=... mountpoint=... ro=0|1            a readwrite or readonly made by diskd finished
 *   event unmount dev=... mountpoint=...                   an unmount made by diskd (or by a removal) finished
 *   event upgrade dev=... mountpoint=... file=ALiLinux.abs  autoupgrade: the file was found, aliupdate runs
 *   event upgrade dev=... mountpoint=... ok=1 reboot=1     written, the file deleted: the box restarts now
 *   event upgrade dev=... mountpoint=... ok=1 reboot=0     the flash held it already: the file is deleted, no restart
 *   event upgrade dev=... mountpoint=... ok=0              failed (see the log): the file stays, no reboot
 * Automount (ROOT/etc/diskd.conf: automount=0|1|2, default 1 = read-only, 2 = read-write): a new device is mounted
 * first, and its "event add" follows the mount (the mount event comes before it).  Only sd* devices.
 */
#ifndef DISKD_PROTO_H
#define DISKD_PROTO_H

#ifndef DISKD_SOCK
#define DISKD_SOCK	"/run/diskd.sock"	/* override with -D on the build line (host tests) */
#endif
#define DISKD_LINE_MAX	256			/* longest request line, with the newline */
#define DISKD_VERSION	"1"			/* protocol version ("version" reply) */
#define DISKD_LINE_OUT	640			/* longest reply or event line, with the newline */

#endif
