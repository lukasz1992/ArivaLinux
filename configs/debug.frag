# Development kernel: verbose boot, panic on oops and reboot after 1 s (use with patches/optional/dev-watchdog-feeder.patch)
# ('nowait': the 4Kc 'wait' instruction does not always wake on the timer interrupt)
# kernelcore=20M and rdinit=/sbin/initd as in kernel.frag: this line replaces the production command line, and the
# debug kernel should have the same memory zones and init.
CONFIG_CMDLINE="console=ttyS0,115200e8 kernelcore=20M ignore_loglevel nowait oops=panic panic=1 dev_watchdog.timeout=3 rdinit=/sbin/initd"
CONFIG_PRINTK_TIME=y
CONFIG_KALLSYMS=y

# register interpreter and other diagnostic files
CONFIG_DEBUG_FS=y
