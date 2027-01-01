#!/bin/sh
# Host test of aliupdate's rootfs handling: builds test/host_test.c (host cc, real aliupdate.c inside) and runs it on
# synthetic fixtures (gen_fixture.py: maincode chunks + mksquashfs images). Uses /tmp/aliupdate-host; touches no device.
#   sh userspace/aliupdate/test/run_host_test.sh
set -e
T=$(cd "$(dirname "$0")" && pwd)
W=/tmp/aliupdate-host
rm -rf "$W" && mkdir -p "$W/fx"
python3 -I "$T/gen_fixture.py" "$W/fx"
cc -Wall -Wextra -Werror -I"$T/../../networkd" -o "$W/host_test" "$T/host_test.c" "$T/../../networkd/out.c" "$T/../../aliplay/daemon/pfmt.c"
"$W/host_test" "$W/fx"
