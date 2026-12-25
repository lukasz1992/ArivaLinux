# WireGuard for the C3503D (extras, not in the image)

Out-of-tree WireGuard module (wireguard-linux-compat 1.0.20220627, tagged release) for the SDK kernel
(4.4.302-cip116, MIPS32r1, no MMU, IPv4 only). The control tool is `extras/wgctl`; initd starts it (initd.conf).

## Build

    extras/wireguard/build.sh                       # KDIR defaults to $BUILD_DIR/linux (30-kernel.sh tree)
    KDIR=/path/to/built/kernel extras/wireguard/build.sh

Needs a built kernel tree (`.config`, `include/generated`, `Module.symvers`) configured with:

- `CONFIG_NET_UDP_TUNNEL=y` (build the kernel with `WIREGUARD=on`: `configs/wireguard.frag`), which selects `CONFIG_NET_IP_TUNNEL` and `CONFIG_DST_CACHE` (the module imports them).
- Note: in this 4.4 tree `NET_UDP_TUNNEL` has no prompt; a config line alone is dropped by
  `olddefconfig`; kernel patch 0004 gives it a prompt.

Outputs:

- `out/lib/modules/<krel>/extra/wireguard.ko` (stripped with `--strip-debug`)
- `ksyms.txt`: the kernel symbols the module imports (152 for this build); `scripts/30-kernel.sh` adds it to the kept exports
  (`CONFIG_TRIM_UNUSED_KSYMS`) when `WIREGUARD=on`.

The build refuses to finish if the module imports any IPv6 symbol. Patches for this kernel go in `patches/*.patch`
(applied with `patch -p1` to the unpacked source); none are needed at present.

## Install into the overlay (not the image)

On the box, the overlay upper directory is `/overlay/upper`, which the root merges over the squashfs (docs/rootfs-layout.md).
Copy these files there:

| file | overlay path | mode |
|---|---|---|
| `out/lib/modules/<krel>/extra/wireguard.ko` | `/overlay/upper/lib/modules/<krel>/extra/wireguard.ko` | 644 |
| `extras/wgctl/wgctl` (static) | `/overlay/upper/bin/wgctl` | 755 |
| your `wg0.conf` | `/overlay/upper/etc/wireguard/wg0.conf` | 600 |

Then `wgctl genkey` / `wgctl pubkey` make the keys, and three lines in `/etc/initd.conf` bring the interface up at
boot and down at shutdown (they are in the default file, commented out):

    start10=/sbin/modalias wireguard     # extra/wireguard.ko: modalias finds a module missing from modules.dep there
    start11=/bin/wgctl up wg0            # /etc/wireguard/wg0.conf
    stop10=/bin/wgctl down wg0

The `<krel>` directory must match the running kernel (`uname -r`); `depmod` is not needed.
