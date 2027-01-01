/* tlsbench.c: what the TLS of userspace/fetch costs: the BearSSL functions it selects (http.c), one by one.
 * On the receiver: tlsbench   (milliseconds by the CPU clock).  cyc.py counts their instructions on the PC.
 *   mipsel-sdk-cc -O2 -I<bearssl>/inc -o tlsbench tlsbench.c <bearssl>/libbearssl.a */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "bearssl.h"

#define REC 16384
static unsigned char data[REC + 64], key[32], iv[12], aad[13], tag[16], pub[65], sig[256], hash[32];
static unsigned char mod[256], expo[3] = { 1, 0, 1 }, scalar[32];
static br_aes_big_ctr_keys aes;

void b_setup(void)
{
	unsigned i;

	for (i = 0; i < sizeof(mod); i++)
		mod[i] = 0xA7 ^ (i * 29), sig[i] = 0x35 ^ (i * 13);
	mod[0] |= 0x80, mod[255] |= 1, sig[0] = 0x11;
	for (i = 0; i < 32; i++)
		key[i] = i * 7 + 1, scalar[i] = i * 11 + 3, hash[i] = i;
	br_aes_big_ctr_init(&aes, key, 16);
	br_ec_p256_m31.mulgen(pub, scalar, 32, BR_EC_secp256r1);
}

void b_chapol(void)
{
	br_poly1305_ctmul32_run(key, iv, data, REC, aad, sizeof(aad), tag, br_chacha20_ct_run, 0);
}

void b_aesgcm(void)
{
	unsigned char y[16] = { 0 };

	br_ghash_ctmul32(y, key, data, REC);
	br_aes_big_ctr_run(&aes, iv, 2, data, REC);
}

void b_ghash32(void) { unsigned char y[16] = { 0 }; br_ghash_ctmul32(y, key, data, REC); }
void b_ghash(void) { unsigned char y[16] = { 0 }; br_ghash_ctmul(y, key, data, REC); }
void b_aesbig(void) { br_aes_big_ctr_run(&aes, iv, 2, data, REC); }
void b_aesct(void) { br_aes_ct_ctr_keys k; br_aes_ct_ctr_init(&k, key, 16); br_aes_ct_ctr_run(&k, iv, 2, data, REC); }

void b_sha256(void)
{
	br_sha256_context c;

	br_sha256_init(&c);
	br_sha256_update(&c, data, REC);
	br_sha256_out(&c, hash);
}

/* the client's half of ECDHE: its public point and the shared one */
void b_ecdhe(void)
{
	unsigned char p[65];

	memcpy(p, pub, sizeof(p));
	br_ec_p256_m31.mulgen(p, scalar, 32, BR_EC_secp256r1);
	br_ec_p256_m31.mul(p, sizeof(p), scalar, 32, BR_EC_secp256r1);
}

/* the signature of the key exchange is checked (the certificate is not); a wrong one costs the same */
void b_rsa2048(void)
{
	br_rsa_public_key pk = { mod, sizeof(mod), expo, sizeof(expo) };

	br_rsa_i31_pkcs1_vrfy(sig, sizeof(sig), NULL, 32, &pk, hash);
}

void b_ecdsa(void)
{
	br_ec_public_key pk = { BR_EC_secp256r1, pub, sizeof(pub) };

	br_ecdsa_i31_vrfy_raw(&br_ec_p256_m31, hash, 32, &pk, sig, 64);
}

int main(void)
{
	static const struct { const char *name; void (*f)(void); int rec; } t[] = {
		{ "chacha20-poly1305", b_chapol, 1 }, { "aes128-gcm", b_aesgcm, 1 }, { "sha256", b_sha256, 1 },
		{ "ecdhe p256", b_ecdhe, 0 }, { "rsa2048 verify", b_rsa2048, 0 }, { "ecdsa p256 verify", b_ecdsa, 0 },
	};
	unsigned i, n;

	b_setup();
	for (i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		clock_t c0 = clock(), c;
		double s;

		for (n = 0; n < 20 || clock() - c0 < CLOCKS_PER_SEC; n++)
			t[i].f();
		c = clock() - c0;
		s = (double)c / CLOCKS_PER_SEC / n;
		if (t[i].rec)
			printf("%-18s %6.2f MB/s\n", t[i].name, REC / s / 1e6);
		else
			printf("%-18s %6.1f ms\n", t[i].name, s * 1e3);
	}
	return 0;
}
