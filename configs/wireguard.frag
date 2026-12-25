# WIREGUARD=on (sdk.conf): kernel prerequisites of the out-of-tree WireGuard module (extras/wireguard).
# UDP tunnel sockets (selects NET_IP_TUNNEL, DST_CACHE); NET_UDP_TUNNEL has a prompt through kernel patch 0004.
CONFIG_NET_UDP_TUNNEL=y
