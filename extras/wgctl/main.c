/*
 * wgctl - WireGuard without wg, wg-quick and ip (for the ALi C3503D: ifconfig-style interfaces, no iproute2).
 * IPv4 only.  Keys: Curve25519 by BearSSL.  The module is loaded by the caller (initd.conf: start10=/sbin/modalias wireguard).
 *
 *   wgctl genkey | genpsk | pubkey < PRIVATE
 *   wgctl show [IF]
 *   wgctl set IF [private-key FILE] [listen-port N] [peer KEY [preshared-key FILE] [endpoint HOST:PORT]
 *                 [allowed-ips CIDR,...] [persistent-keepalive N] [remove]]...
 *   wgctl up IF | down IF        /etc/wireguard/IF.conf
 *   wgctl parse FILE             check a config file, change nothing
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <bearssl.h>
#include <dirent.h>
#include "wgctl.h"

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void die(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "wgctl: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

void warn(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "wgctl: warning: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* 32 bytes <-> 44 characters (standard alphabet, one '=') */
void key_encode(const uint8_t k[WG_KEY_LEN], char out[WG_KEY_B64 + 1])
{
	int i, o = 0;

	for (i = 0; i < WG_KEY_LEN; i += 3) {
		uint32_t v = (uint32_t)k[i] << 16;

		if (i + 1 < WG_KEY_LEN)
			v |= (uint32_t)k[i + 1] << 8;
		if (i + 2 < WG_KEY_LEN)
			v |= k[i + 2];
		out[o++] = b64[(v >> 18) & 63];
		out[o++] = b64[(v >> 12) & 63];
		out[o++] = i + 1 < WG_KEY_LEN ? b64[(v >> 6) & 63] : '=';
		out[o++] = i + 2 < WG_KEY_LEN ? b64[v & 63] : '=';
	}
	out[o] = 0;
}

static int b64val(int c)
{
	const char *p = strchr(b64, c);

	return (c && p) ? (int)(p - b64) : -1;
}

int key_decode(const char *s, uint8_t k[WG_KEY_LEN])
{
	uint8_t tmp[WG_KEY_LEN];
	int i, o = 0;

	if (strlen(s) != WG_KEY_B64 + 0 || s[WG_KEY_B64 - 1] != '=')
		return -1;
	for (i = 0; i < WG_KEY_B64; i += 4) {
		int v[4], j;

		for (j = 0; j < 4; j++) {
			v[j] = (j == 3 && i == WG_KEY_B64 - 4) ? 0 : b64val((unsigned char)s[i + j]);
			if (v[j] < 0)
				return -1;
		}
		if (i == WG_KEY_B64 - 4) {		/* last quad: "xxx=" = 2 bytes */
			tmp[o++] = (uint8_t)((v[0] << 2) | (v[1] >> 4));
			tmp[o++] = (uint8_t)(((v[1] & 15) << 4) | (v[2] >> 2));
			break;
		}
		tmp[o++] = (uint8_t)((v[0] << 2) | (v[1] >> 4));
		tmp[o++] = (uint8_t)(((v[1] & 15) << 4) | (v[2] >> 2));
		tmp[o++] = (uint8_t)(((v[2] & 3) << 6) | v[3]);
	}
	if (o != WG_KEY_LEN)
		return -1;
	memcpy(k, tmp, WG_KEY_LEN);
	return 0;
}

/* "A.B.C.D" or "A.B.C.D/P" (no /P: 32); the address keeps its host bits */
int cidr_parse(const char *s, uint32_t *addr, uint8_t *plen)
{
	char buf[32], *slash;
	struct in_addr a;
	unsigned long p = 32;

	if (strlen(s) >= sizeof(buf))
		return -1;
	strcpy(buf, s);
	slash = strchr(buf, '/');
	if (slash) {
		char *e;

		*slash++ = 0;
		p = strtoul(slash, &e, 10);
		if (*e || e == slash || p > 32)
			return -1;
	}
	if (inet_pton(AF_INET, buf, &a) != 1)
		return -1;
	*addr = a.s_addr;
	*plen = (uint8_t)p;
	return 0;
}

/* a key file: base64 on its first line */
int read_key_file(const char *path, uint8_t k[WG_KEY_LEN])
{
	FILE *f = fopen(path, "r");
	char line[128];
	size_t n;
	int r;

	if (!f)
		die("%s: %s", path, strerror(errno));
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	n = strcspn(line, " \t\r\n");
	line[n] = 0;
	r = key_decode(line, k);
	memset(line, 0, sizeof(line));
	return r;
}

static void random_bytes(uint8_t *buf, size_t n)
{
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	size_t got = 0;

	if (fd < 0)
		die("/dev/urandom: %s", strerror(errno));
	while (got < n) {
		ssize_t r = read(fd, buf + got, n - got);

		if (r <= 0)
			die("/dev/urandom: short read");
		got += (size_t)r;
	}
	close(fd);
}

/* public key = private scalar times the Curve25519 base point (BearSSL clamps the scalar) */
static void public_key(const uint8_t priv[WG_KEY_LEN], uint8_t pub[WG_KEY_LEN])
{
	uint8_t pt[WG_KEY_LEN] = { 9 };

	if (!br_ec_c25519_i31.mul(pt, WG_KEY_LEN, priv, WG_KEY_LEN, BR_EC_curve25519))
		die("curve25519 failed");
	memcpy(pub, pt, WG_KEY_LEN);
	memset(pt, 0, sizeof(pt));
}

static int usage(void)
{
	fprintf(stderr,
		"usage: wgctl genkey | genpsk | pubkey < PRIVATE\n"
		"       wgctl show [IF]\n"
		"       wgctl set IF [private-key FILE] [listen-port N] [peer KEY [preshared-key FILE]\n"
		"                     [endpoint HOST:PORT] [allowed-ips CIDR,...] [persistent-keepalive N] [remove]]...\n"
		"       wgctl up IF | down IF      (/etc/wireguard/IF.conf)\n"
		"       wgctl parse FILE           (check a config, change nothing)\n");
	return 2;
}

int main(int argc, char **argv)
{
	const char *cmd = argc > 1 ? argv[1] : "";
	char out[WG_KEY_B64 + 1], line[128];
	uint8_t k[WG_KEY_LEN], pub[WG_KEY_LEN];
	int r;

	if (!strcmp(cmd, "genkey") && argc == 2) {
		random_bytes(k, sizeof(k));
		k[0] &= 248;				/* clamp, as wg genkey */
		k[31] &= 127;
		k[31] |= 64;
		key_encode(k, out);
		puts(out);
		return 0;
	}
	if (!strcmp(cmd, "genpsk") && argc == 2) {
		random_bytes(k, sizeof(k));
		key_encode(k, out);
		puts(out);
		return 0;
	}
	if (!strcmp(cmd, "pubkey") && argc == 2) {
		size_t n;

		if (!fgets(line, sizeof(line), stdin))
			die("pubkey: no private key on stdin");
		n = strcspn(line, " \t\r\n");
		line[n] = 0;
		if (key_decode(line, k))
			die("pubkey: not a base64 key");
		public_key(k, pub);
		key_encode(pub, out);
		puts(out);
		return 0;
	}
	if (!strcmp(cmd, "show") && argc == 3) {
		r = wg_show(argv[2]);
		if (r)
			die("show %s: %s", argv[2], r == -ENODEV ? "no such interface" : strerror(-r));
		return 0;
	}
	if (!strcmp(cmd, "show") && argc == 2) {		/* all: every interface the module answers for */
		DIR *dir = opendir("/sys/class/net");
		struct dirent *de;

		if (!dir)
			die("/sys/class/net: %s", strerror(errno));
		while ((de = readdir(dir)))
			if (de->d_name[0] != '.')
				wg_show(de->d_name);	/* not a wireguard device: an error, skipped */
		closedir(dir);
		return 0;
	}
	if (!strcmp(cmd, "set") && argc >= 3)
		return conf_set(argc, argv);
	if (!strcmp(cmd, "up") && argc == 3)
		return conf_up(argv[2]);
	if (!strcmp(cmd, "down") && argc == 3)
		return conf_down(argv[2]);
	if (!strcmp(cmd, "parse") && argc == 3)
		return conf_parse_print(argv[2]);
	return usage();
}
