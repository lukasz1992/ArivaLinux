/*
 * test_ext.c - host tests of the OWE and SAE code: ec.c (P-256, modular arithmetic, HKDF), owe.c,
 * wpa3.c, and the AKM mask / MIC of wpa.c.  Build: make test-ext HOSTBEARSSL=<bearssl with inc/ and src/>
 *
 * SAE: the IEEE Std 802.11-2020 Annex J.10 vectors (hunting-and-pecking commit, KCK, PMK, PMKID and the
 * H2E PT -> PWE; as in hostap's src/common/common_module_tests.c), plus both-sides and wrong-password runs.
 * OWE: no published vector; the PMK is checked against hostap's formula (owe_process_assoc_resp) computed
 * in Python (hmac/hashlib) from the ECDH x below.  HKDF: RFC 5869 A.1; 2G: the NIST value.  The other
 * modular-arithmetic values come from an independent Python model.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "ec.h"
#include "owe.h"
#include "wpa.h"
#include "wpa3.h"

static int fails, tests;

static void check(const char *name, int ok)
{
	tests++;
	if (!ok)
		fails++;
	printf("%s %s\n", ok ? "ok  " : "FAIL", name);
}

static size_t unhex(const char *h, uint8_t *o)
{
	size_t i, n = strlen(h) / 2;

	for (i = 0; i < n; i++) {
		unsigned v;

		sscanf(h + 2 * i, "%2x", &v);
		o[i] = (uint8_t)v;
	}
	return n;
}

static int eqhex(const uint8_t *a, const char *hex)
{
	uint8_t b[256];
	size_t n = unhex(hex, b);

	return n && memcmp(a, b, n) == 0;
}

/* deterministic "random" bytes for the SAE commit: the rand, then the mask */
static const uint8_t *feed_p;
static int feed(uint8_t *b, size_t n)
{
	memcpy(b, feed_p, n);
	feed_p += n;
	return 0;
}

/* ---- expected values ---- */
#define GX	"6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296"
#define GY	"4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5"
#define PRK_HEX	"077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5"
#define OKM_HEX	"3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"
#define X2G	"7cf27b188d034f7e8a52380304b51ac3c08969e277f21b35a60b48fc47669978"
#define AA	"123456789abcdef0fedcba9876543210a5a5a5a55a5a5a5a0f0f0f0f1e1e1e1e"
#define BB	"0fedcba987654321123456789abcdef0c3c3c3c33c3c3c3c7777777788888888"
#define MULP	"a087fee49b477b265335da0481a982eae8cf5898a70f8c683a402bdb0fb141bd"
#define ADDP	"22222222222222121111111111111101696969689696969686868686a6a6a6a6"
#define SUBP	"02468acf13579bcfeca8641fdb97531fe1e1e1e21e1e1e1d9797979795959596"
#define MULN	"b609f0eb8e0c061b16bc4cbacb84d2269855771f83d22f98a5a36b1ed4c55550"
#define SUBN	"02468acf13579bcfeca8641fdb97531fe1e1e1e21e1e1e1d9797979795959596"
#define RES	"dffe5fc1171281590e079858320d93f0f7f1603685a5e48d60762626905e095d"
#define NONRES	"0000000000000000000000000000000000000000000000000000000000000003"
#define C_HEX	"c0ffee0000000000000000000000000000000000000000000000000000000001"
#define S_HEX	"0a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20212223242526272829"
#define CPUB	"0419962c1db43584d71435d1b44224dd62a00c0359c0a53875179e71ad38eaf6d8e2dc1be2ece6323dc4dd5fe6ce7dcebf7d03d3671032cb20dc9f84ef5c7d652b"
#define APUB	"0424ac923b7211ddd1da58d1a1bac605dc9060b4da5542c8432f1bd42c459532716a81b1e71d07038e36f4100fb1d7bc5a0e5df22cbb25cc98c0791c04d3c5ac86"
#define ECDH_X	"afa8506e9f0db56c46d7f9d0b3f736be910caf001c7f96d87fa09d01c549da0b"
#define RAND_A	"3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a3a"
#define OWE_PMK	"fa70b5f74d3a95b0b2a038794dabbab0cd955fd114af786aa9c721d0d95a385d"
#define MIC0	"cf453af0acd9eeda3783cbc0312db82e"

/* IEEE Std 802.11-2020 Annex J.10 (as in hostap src/common/common_module_tests.c) */
static const uint8_t v_addr1[6] = { 0x4d, 0x3f, 0x2f, 0xff, 0xe3, 0x87 };
static const uint8_t v_addr2[6] = { 0xa5, 0xd8, 0xaa, 0x95, 0x8e, 0x3c };
static const uint8_t v_local_rand[32] = { 0x99, 0x24, 0x65, 0xfd, 0x3d, 0xaa, 0x3c, 0x60, 0xaa, 0x65, 0x65, 0xb7, 0xf6, 0x2a, 0x2a, 0x7f, 0x2e, 0x12, 0xdd, 0x12, 0xf1, 0x98, 0xfa, 0xf4, 0xfb, 0xed, 0x89, 0xd7, 0xff, 0x1a, 0xce, 0x94 };
static const uint8_t v_local_mask[32] = { 0x95, 0x07, 0xa9, 0x0f, 0x77, 0x7a, 0x04, 0x4d, 0x6a, 0x08, 0x30, 0xb9, 0x1e, 0xa3, 0xd5, 0xdd, 0x70, 0xbe, 0xce, 0x44, 0xe1, 0xac, 0xff, 0xb8, 0x69, 0x83, 0xb5, 0xe1, 0xbf, 0x9f, 0xb3, 0x22 };
static const uint8_t v_local_commit[98] = { 0x13, 0x00, 0x2e, 0x2c, 0x0f, 0x0d, 0xb5, 0x24, 0x40, 0xad, 0x14, 0x6d, 0x96, 0x71, 0x14, 0xce, 0x00, 0x5c, 0xe1, 0xea, 0xb0, 0xaa, 0x2c, 0x2e, 0x5c, 0x28, 0x71, 0xb7, 0x74, 0xf6, 0xc2, 0x57, 0x5c, 0x65, 0xd5, 0xad, 0x9e, 0x00, 0x82, 0x97, 0x07, 0xaa, 0x36, 0xba, 0x8b, 0x85, 0x97, 0x38, 0xfc, 0x96, 0x1d, 0x08, 0x24, 0x35, 0x05, 0xf4, 0x7c, 0x03, 0x53, 0x76, 0xd7, 0xac, 0x4b, 0xc8, 0xd7, 0xb9, 0x50, 0x83, 0xbf, 0x43, 0x82, 0x7d, 0x0f, 0xc3, 0x1e, 0xd7, 0x78, 0xdd, 0x36, 0x71, 0xfd, 0x21, 0xa4, 0x6d, 0x10, 0x91, 0xd6, 0x4b, 0x6f, 0x9a, 0x1e, 0x12, 0x72, 0x62, 0x13, 0x25, 0xdb, 0xe1 };
static const uint8_t v_peer_commit[98] = { 0x13, 0x00, 0x59, 0x1b, 0x96, 0xf3, 0x39, 0x7f, 0xb9, 0x45, 0x10, 0x08, 0x48, 0xe7, 0xb5, 0x50, 0x54, 0x3b, 0x67, 0x20, 0xd8, 0x83, 0x37, 0xee, 0x93, 0xfc, 0x49, 0xfd, 0x6d, 0xf7, 0xe0, 0x8b, 0x52, 0x23, 0xe7, 0x1b, 0x9b, 0xb0, 0x48, 0xd3, 0x87, 0x3f, 0x20, 0x55, 0x69, 0x53, 0xa9, 0x6c, 0x91, 0x53, 0x6f, 0xd8, 0xee, 0x6c, 0xa9, 0xb4, 0xa6, 0x8a, 0x14, 0x8b, 0x05, 0x6a, 0x90, 0x9b, 0xe0, 0x3e, 0x83, 0xae, 0x20, 0x8f, 0x60, 0xf8, 0xef, 0x55, 0x37, 0x85, 0x80, 0x74, 0xdb, 0x06, 0x68, 0x70, 0x32, 0x39, 0x98, 0x62, 0x99, 0x9b, 0x51, 0x1e, 0x0a, 0x15, 0x52, 0xa5, 0xfe, 0xa3, 0x17, 0xc2 };
static const uint8_t v_kck[32] = { 0x1e, 0x73, 0x3f, 0x6d, 0x9b, 0xd5, 0x32, 0x56, 0x28, 0x73, 0x04, 0x33, 0x88, 0x31, 0xb0, 0x9a, 0x39, 0x40, 0x6d, 0x12, 0x10, 0x17, 0x07, 0x3a, 0x5c, 0x30, 0xdb, 0x36, 0xf3, 0x6c, 0xb8, 0x1a };
static const uint8_t v_pmk[32] = { 0x4e, 0x4d, 0xfa, 0xb1, 0xa2, 0xdd, 0x8a, 0xc1, 0xa9, 0x17, 0x90, 0xf9, 0x53, 0xfa, 0xaa, 0x45, 0x2a, 0xe5, 0xc6, 0x87, 0x3a, 0xb7, 0x5b, 0x63, 0x60, 0x5b, 0xa6, 0x63, 0xf8, 0xa7, 0xfe, 0x59 };
static const uint8_t v_pmkid[16] = { 0x87, 0x47, 0xa6, 0x00, 0xee, 0xa3, 0xf9, 0xf2, 0x24, 0x75, 0xdf, 0x58, 0xca, 0x1e, 0x54, 0x98 };
static const uint8_t v_pwe_19_x[32] = { 0xc9, 0x30, 0x49, 0xb9, 0xe6, 0x40, 0x00, 0xf8, 0x48, 0x20, 0x16, 0x49, 0xe9, 0x99, 0xf2, 0xb5, 0xc2, 0x2d, 0xea, 0x69, 0xb5, 0x63, 0x2c, 0x9d, 0xf4, 0xd6, 0x33, 0xb8, 0xaa, 0x1f, 0x6c, 0x1e };
static const uint8_t v_pwe_19_y[32] = { 0x73, 0x63, 0x4e, 0x94, 0xb5, 0x3d, 0x82, 0xe7, 0x38, 0x3a, 0x8d, 0x25, 0x81, 0x99, 0xd9, 0xdc, 0x1a, 0x5e, 0xe8, 0x26, 0x9d, 0x06, 0x03, 0x82, 0xcc, 0xbf, 0x33, 0xe6, 0x14, 0xff, 0x59, 0xa0 };
static const uint8_t v_addr1b[6] = { 0x00, 0x09, 0x5b, 0x66, 0xec, 0x1e };
static const uint8_t v_addr2b[6] = { 0x00, 0x0b, 0x6b, 0xd9, 0x02, 0x46 };

/* a mod-p / mod-n integer from big-endian hex */
static void load(const struct ec_mod *c, uint32_t *x, const char *hex)
{
	uint8_t b[32];

	unhex(hex, b);
	ec_mod_load(c, x, b, 32);
}

static void test_hkdf(void)
{
	uint8_t ikm[22], salt[13], info[10], prk[32], okm[42];
	int i;

	memset(ikm, 0x0b, sizeof(ikm));
	for (i = 0; i < 13; i++)
		salt[i] = (uint8_t)i;
	for (i = 0; i < 10; i++)
		info[i] = (uint8_t)(0xf0 + i);
	ec_hkdf_extract(salt, sizeof(salt), ikm, sizeof(ikm), prk);
	check("HKDF-extract RFC 5869 A.1", eqhex(prk, PRK_HEX));
	ec_hkdf_expand(prk, info, sizeof(info), okm, sizeof(okm));
	check("HKDF-expand RFC 5869 A.1 (42 bytes)", eqhex(okm, OKM_HEX));
}

static void test_ec(void)
{
	uint8_t one[32] = { 0 }, two[32] = { 0 }, pub[65], g[65], x[32], d[32];
	ec_int a, b, r;

	ec_init();
	one[31] = 1;
	two[31] = 2;
	check("pubkey(1) = G", ec_pubkey(one, pub) == 0 && eqhex(pub, "04" GX GY));
	unhex("04" GX GY, g);
	check("ec_on_curve(G)", ec_on_curve(g) == 1);
	g[64] ^= 1;
	check("ec_on_curve rejects a changed y", ec_on_curve(g) == 0);
	check("2G x-coordinate (NIST value)", ec_pubkey(two, pub) == 0 && eqhex(pub + 1, X2G));

	load(&ec_p, a, AA);
	load(&ec_p, b, BB);
	ec_mm(&ec_p, r, a, b);
	ec_mod_store(d, 32, r);
	check("mod p: a*b", eqhex(d, MULP));
	ec_madd(&ec_p, r, a, b);
	ec_mod_store(d, 32, r);
	check("mod p: a+b", eqhex(d, ADDP));
	ec_msub(&ec_p, r, a, b);
	ec_mod_store(d, 32, r);
	check("mod p: a-b", eqhex(d, SUBP));
	load(&ec_n, a, AA);
	load(&ec_n, b, BB);
	ec_mm(&ec_n, r, a, b);
	ec_mod_store(d, 32, r);
	check("mod n: a*b", eqhex(d, MULN));
	ec_msub(&ec_n, r, a, b);
	ec_mod_store(d, 32, r);
	check("mod n: a-b", eqhex(d, SUBN));

	load(&ec_p, a, RES);
	check("sqrt: residue is a square", ec_sqrt(a, r) == 1);
	ec_mm(&ec_p, b, r, r);
	ec_mod_store(d, 32, b);
	check("sqrt: root squared = the residue", eqhex(d, RES));
	load(&ec_p, a, NONRES);
	check("sqrt: non-residue", ec_sqrt(a, r) == 0);

	unhex(RAND_A, d);
	feed_p = d;
	check("ec_scalar: takes the random bytes when 1 <= k < n", ec_scalar(x, feed) == 0 && !memcmp(x, d, 32));
}

static void test_owe(void)
{
	uint8_t c[32], s_[32], cpub[65], apub[65], ie[OWE_IE_LEN], buf[80], pf[65], pmk[32], x[32];
	uint8_t blank[80] = { 0 };

	unhex(C_HEX, c);
	unhex(S_HEX, s_);
	check("OWE: client public key", ec_pubkey(c, cpub) == 0 && eqhex(cpub, CPUB));
	check("OWE: AP public key", ec_pubkey(s_, apub) == 0 && eqhex(apub, APUB));
	check("OWE: ECDH from the client side", ec_ecdh(c, apub, x) == 0 && eqhex(x, ECDH_X));
	check("OWE: ECDH from the AP side agrees", ec_ecdh(s_, cpub, x) == 0 && eqhex(x, ECDH_X));
	check("OWE: DH element length (x only)", owe_ie(ie, cpub) == OWE_IE_LEN && OWE_IE_LEN == 37);
	check("OWE: DH element header 255/35/32/19/0", ie[0] == 255 && ie[1] == 35 && ie[2] == 32 && ie[3] == 19 && ie[4] == 0);
	check("OWE: DH element carries x", !memcmp(ie + 5, cpub + 1, 32));
	memcpy(buf, "\x30\x02\x01\x02", 4);
	memcpy(buf + 4, ie, OWE_IE_LEN);
	check("OWE: element found among other IEs, point recovered from x",
	      owe_find(buf, 4 + OWE_IE_LEN, pf) == 0 && !memcmp(pf + 1, cpub + 1, 32) && ec_on_curve(pf));
	check("OWE: ECDH with the recovered point", ec_ecdh(s_, pf, x) == 0 && eqhex(x, ECDH_X));
	check("OWE: no element -> not found", owe_find(blank, sizeof(blank), pf) == -1);
	ie[5] ^= 0xff;					/* almost surely no point with this x... */
	ie[6] ^= 0x5a;
	check("OWE: x not on the curve -> not found", owe_find(ie, OWE_IE_LEN, pf) == -1 || ec_on_curve(pf));
	owe_ie(ie, cpub);
	ie[3] = 20;					/* another group: not ours */
	check("OWE: other group rejected", owe_find(ie, OWE_IE_LEN, pf) == -1);
	check("OWE: PMK = hostap formula (salt x(C) | x(A) | 19 LE)", owe_pmk(c, cpub, apub, pmk) == 0 && eqhex(pmk, OWE_PMK));
	{
		/* an 11ax Association Response: HE capabilities (255/ext 35) before the DH element (255/ext 32) */
		uint8_t r[200];
		int n = 0;

		memset(r, 0x44, sizeof(r));
		r[n++] = 255; r[n++] = 30; r[n++] = 35; n += 29;
		r[n++] = 221; r[n++] = 100; n += 100;
		owe_ie(r + n, cpub);
		n += OWE_IE_LEN;
		check("OWE: DH element found after other extension elements",
		      owe_elem(r, n) == r + n - OWE_IE_LEN && owe_find(r, n, pf) == 0 && !memcmp(pf + 1, cpub + 1, 32));
		check("OWE: element cut off by the list end -> not found", owe_elem(r, n - 1) == NULL);
	}
}

/* deterministic rand, then mask */
static const uint8_t *rm[2];
static int rm_i;
static int rnd_rm(uint8_t *b, size_t n)
{
	memcpy(b, rm[rm_i++ & 1], n);
	return 0;
}

static void test_wpa3(void)
{
	static const uint8_t r2[32] = { 0x42, 1, 2, 3 }, m2[32] = { 0x17, 9, 8, 7 };
	struct sae a, b, x;
	uint8_t msg[SAE_MSG_MAX], ma[SAE_MSG_MAX], mb[SAE_MSG_MAX], pt[EC_POINT], ca[SAE_CONFIRM_LEN], cb[SAE_CONFIRM_LEN];
	uint8_t tok[2 + 3 + 8] = { 19, 0, 255, 9, 93, 1, 2, 3, 4, 5, 6, 7, 8 };
	int n, la, lb;

	/* Annex J.10, hunting-and-pecking: addr1 is ours */
	memset(&a, 0, sizeof(a));
	check("SAE J.10: H&P password element", sae_pwe(&a, "mekmitasdigoat", v_addr1, v_addr2) == 0 && ec_on_curve(a.pwe));
	rm[0] = v_local_rand; rm[1] = v_local_mask; rm_i = 0;
	check("SAE J.10: commit", sae_commit(&a, rnd_rm) == 0);
	n = sae_commit_msg(&a, msg);
	check("SAE J.10: commit message", n == SAE_COMMIT_LEN && !memcmp(msg, v_local_commit, SAE_COMMIT_LEN));
	check("SAE J.10: peer commit accepted", sae_peer_commit(&a, v_peer_commit, sizeof(v_peer_commit), v_addr1, v_addr2) == 0);
	check("SAE J.10: KCK", !memcmp(a.kck, v_kck, 32));
	check("SAE J.10: PMK", !memcmp(a.pmk, v_pmk, 32));
	check("SAE J.10: PMKID", !memcmp(a.pmkid, v_pmkid, 16));

	/* Annex J.10, H2E */
	memset(&a, 0, sizeof(a));
	check("SAE J.10: H2E PT", sae_pt(pt, (const uint8_t *)"byteme", 6, "mekmitasdigoat", "psk4internet") == 0 && ec_on_curve(pt));
	check("SAE J.10: H2E PWE from PT", sae_pwe_h2e(&a, pt, v_addr1b, v_addr2b) == 0 &&
	      !memcmp(a.pwe + 1, v_pwe_19_x, 32) && !memcmp(a.pwe + 33, v_pwe_19_y, 32) && a.h2e);
	memset(&b, 0, sizeof(b));
	check("SAE: H2E PWE independent of MAC order", sae_pwe_h2e(&b, pt, v_addr2b, v_addr1b) == 0 && !memcmp(a.pwe, b.pwe, EC_POINT));

	/* both sides, H2E, without identifier: the same keys, the confirms check */
	memset(&a, 0, sizeof(a));
	memset(&b, 0, sizeof(b));
	sae_pt(pt, (const uint8_t *)"net", 3, "sae-test-pass", NULL);
	sae_pwe_h2e(&a, pt, v_addr1, v_addr2);
	sae_pwe_h2e(&b, pt, v_addr2, v_addr1);
	rm[0] = v_local_rand; rm[1] = v_local_mask; rm_i = 0;
	sae_commit(&a, rnd_rm);
	rm[0] = r2; rm[1] = m2; rm_i = 0;
	sae_commit(&b, rnd_rm);
	la = sae_commit_msg(&a, ma);
	lb = sae_commit_msg(&b, mb);
	check("SAE H2E: both commits accepted", sae_peer_commit(&a, mb, (size_t)lb, v_addr1, v_addr2) == 0 &&
	      sae_peer_commit(&b, ma, (size_t)la, v_addr2, v_addr1) == 0);
	check("SAE H2E: same KCK, PMK and PMKID", !memcmp(a.kck, b.kck, 32) && !memcmp(a.pmk, b.pmk, 32) && !memcmp(a.pmkid, b.pmkid, 16));
	sae_confirm(&a, ca);
	sae_confirm(&b, cb);
	check("SAE H2E: confirms check", sae_check_confirm(&a, cb) == 0 && sae_check_confirm(&b, ca) == 0);
	cb[10] ^= 1;
	check("SAE: a changed confirm is rejected", sae_check_confirm(&a, cb) != 0);

	/* wrong password (H&P): keys differ, the confirm fails */
	memset(&a, 0, sizeof(a));
	memset(&x, 0, sizeof(x));
	sae_pwe(&a, "sae-test-pass", v_addr1, v_addr2);
	sae_pwe(&x, "not-the-pass", v_addr2, v_addr1);
	rm[0] = v_local_rand; rm[1] = v_local_mask; rm_i = 0;
	sae_commit(&a, rnd_rm);
	rm[0] = r2; rm[1] = m2; rm_i = 0;
	sae_commit(&x, rnd_rm);
	la = sae_commit_msg(&a, ma);
	lb = sae_commit_msg(&x, mb);
	check("SAE: wrong-password commits still accepted", sae_peer_commit(&a, mb, (size_t)lb, v_addr1, v_addr2) == 0 &&
	      sae_peer_commit(&x, ma, (size_t)la, v_addr2, v_addr1) == 0);
	check("SAE: keys differ with the wrong password", memcmp(a.pmk, x.pmk, 32) != 0);
	sae_confirm(&x, cb);
	check("SAE: the confirm of a wrong password is rejected", sae_check_confirm(&a, cb) != 0);

	/* malformed commits */
	memcpy(msg, v_peer_commit, SAE_COMMIT_LEN);
	msg[SAE_COMMIT_LEN - 1] ^= 1;
	check("SAE: element off the curve rejected", sae_peer_commit(&a, msg, SAE_COMMIT_LEN, v_addr1, v_addr2) == -1);
	memcpy(msg, v_peer_commit, SAE_COMMIT_LEN);
	memset(msg + 2, 0, EC_SCALAR);
	check("SAE: zero scalar rejected", sae_peer_commit(&a, msg, SAE_COMMIT_LEN, v_addr1, v_addr2) == -1);
	msg[2 + EC_SCALAR - 1] = 1;
	check("SAE: scalar 1 rejected", sae_peer_commit(&a, msg, SAE_COMMIT_LEN, v_addr1, v_addr2) == -1);
	memcpy(msg, v_peer_commit, SAE_COMMIT_LEN);
	msg[0] = 20;
	check("SAE: other group rejected", sae_peer_commit(&a, msg, SAE_COMMIT_LEN, v_addr1, v_addr2) == -1);
	check("SAE: short commit rejected", sae_peer_commit(&a, v_peer_commit, SAE_COMMIT_LEN - 1, v_addr1, v_addr2) == -1);
	memcpy(msg, ma, SAE_COMMIT_LEN);
	check("SAE: reflected commit rejected", sae_peer_commit(&a, msg, SAE_COMMIT_LEN, v_addr1, v_addr2) == -1);

	/* anti-clogging token: H&P after the group, H2E in a container at the end */
	memset(&a, 0, sizeof(a));
	sae_pwe(&a, "sae-test-pass", v_addr1, v_addr2);
	rm[0] = v_local_rand; rm[1] = v_local_mask; rm_i = 0;
	sae_commit(&a, rnd_rm);
	check("SAE token (H&P): raw token kept", sae_set_token(&a, (const uint8_t *)"\x13\x00\xaa\xbb\xcc", 5) == 0 && a.token_len == 3);
	n = sae_commit_msg(&a, msg);
	check("SAE token (H&P): group || token || scalar || element", n == SAE_COMMIT_LEN + 3 &&
	      !memcmp(msg + 2, "\xaa\xbb\xcc", 3) && !memcmp(msg + 5, a.scal, EC_SCALAR));
	a.h2e = 1;
	a.token_len = 0;
	check("SAE token (H2E): container parsed", sae_set_token(&a, tok, sizeof(tok)) == 0 && a.token_len == 8);
	n = sae_commit_msg(&a, msg);
	check("SAE token (H2E): commit || 255 len 93 token", n == SAE_COMMIT_LEN + 3 + 8 &&
	      !memcmp(msg + 2, a.scal, EC_SCALAR) && !memcmp(msg + SAE_COMMIT_LEN, tok + 2, 11));
	tok[4] = 92;
	check("SAE token (H2E): wrong container rejected", sae_set_token(&a, tok, sizeof(tok)) == -1);
	check("SAE token: other group rejected", sae_set_token(&a, (const uint8_t *)"\x14\x00\xaa", 3) == -1);
}

static void test_akms_mic(void)
{
	/* RSN IE: CCMP, AKM 8 (SAE) and 18 (OWE), MFPC + MFPR */
	static const uint8_t sae_owe[] = { 0x30, 0x18, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
					   2, 0, 0x00, 0x0F, 0xAC, 8, 0x00, 0x0F, 0xAC, 18, 0xC0, 0x00 };
	/* WPA2-PSK only, no PMF */
	static const uint8_t psk[] = { 0x30, 0x14, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
				       1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0 };
	/* TKIP group cipher: not ours */
	static const uint8_t tkip[] = { 0x30, 0x14, 1, 0, 0x00, 0x0F, 0xAC, 2, 1, 0, 0x00, 0x0F, 0xAC, 4,
					1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0 };
	uint8_t kck[16], frame[10], mic[16];
	int mfpc = 0, mfpr = 0;
	unsigned m;
	int i;

	m = wpa_rsn_akms(sae_owe, sizeof(sae_owe), &mfpc, &mfpr);
	check("AKM mask: SAE + OWE", m == ((1u << 8) | (1u << 18)));
	check("AKM mask: PMF capable and required", mfpc == 1 && mfpr == 1);
	m = wpa_rsn_akms(psk, sizeof(psk), &mfpc, &mfpr);
	check("AKM mask: WPA2-PSK only", m == (1u << 2) && mfpc == 0 && mfpr == 0);
	check("AKM mask: TKIP group cipher -> none", wpa_rsn_akms(tkip, sizeof(tkip), &mfpc, &mfpr) == 0);
	{
		uint8_t b[sizeof(sae_owe)];
		struct rsn_sum rs;

		memcpy(b, sae_owe, sizeof(b));
		b[3] = 1;				/* version 0x0101 */
		check("RSN IE: version high byte checked", wpa_rsn_akms(b, sizeof(b), &mfpc, &mfpr) == 0);
		memcpy(b, sae_owe, sizeof(b));
		b[14] = 3;				/* 3 AKMs claimed, 2 present */
		check("RSN IE: truncated AKM list rejected", wpa_rsn_akms(b, sizeof(b), &mfpc, &mfpr) == 0 &&
		      wpa_rsn_sum(b, sizeof(b), &rs) != 0);
		memcpy(b, sae_owe, sizeof(b));
		b[8] = 200;				/* pairwise count past the element */
		check("RSN IE: truncated pairwise list rejected", wpa_rsn_sum(b, sizeof(b), &rs) != 0);
		check("RSN IE: element longer than the buffer rejected", wpa_rsn_sum(sae_owe, sizeof(sae_owe) - 1, &rs) != 0);
		check("RSN IE: suites summed", wpa_rsn_sum(sae_owe, sizeof(sae_owe), &rs) == 0 && rs.group == 1u << 4 &&
		      rs.pairwise == 1u << 4 && rs.akms == ((1u << 8) | (1u << 18)) && rs.caps == 0xC0);
	}

	for (i = 0; i < 16; i++)
		kck[i] = (uint8_t)(0x11 + i);
	for (i = 0; i < 10; i++)
		frame[i] = (uint8_t)i;
	wpa_mic(0, kck, frame, sizeof(frame), mic);
	check("MIC version 0 (OWE): HMAC-SHA256 truncated", eqhex(mic, MIC0));
}

/* ---- 4-way handshake with the PMK of SAE (AKM 8) or OWE (AKM 18): simulated AP ---- */
static uint8_t snonce_fixed[32];
static int rnd_snonce(uint8_t *b, size_t n)
{
	memcpy(b, snonce_fixed, n);
	return 0;
}

static void ap_ptk(const uint8_t *pmk, const uint8_t aa[6], const uint8_t spa[6], const uint8_t *anonce,
		   const uint8_t *snonce, uint8_t ptk[48])
{
	uint8_t d[76];
	int a = memcmp(aa, spa, 6) < 0, nn = memcmp(anonce, snonce, 32) < 0;

	memcpy(d, a ? aa : spa, 6);
	memcpy(d + 6, a ? spa : aa, 6);
	memcpy(d + 12, nn ? anonce : snonce, 32);
	memcpy(d + 44, nn ? snonce : anonce, 32);
	wpa_kdf_sha256(pmk, 32, "Pairwise key expansion", d, 76, ptk, 48);
}

/* rsn: 0 no RSN IE in M3 and no check; 1 M3 with the beacon's RSN IE and Transition Disable; 2 M3 with an RSN
 * IE other than the beacon's (SAE in M3, WPA2-PSK only in the beacon) */
static const uint8_t rsn_m3[] = { 0x30, 0x18, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
				  2, 0, 0x00, 0x0F, 0xAC, 2, 0x00, 0x0F, 0xAC, 8, 0x80, 0x00 };
static const uint8_t rsn_psk[] = { 0x30, 0x14, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4,
				   1, 0, 0x00, 0x0F, 0xAC, 2, 0x80, 0x00 };

static void sim_4way(const char *name, int akm, int rsn)
{
	static const uint8_t aa[6] = { 2, 0, 0, 0, 0, 1 }, spa[6] = { 2, 0, 0, 0, 0, 2 };
	uint8_t anonce[32], pmk[32], m[256], r[256], z[256], kde[64], wrapped[72], ptk[48], mic[16], gtk[16];
	struct wpa s;
	struct wpa_keys k;
	/* SAE and OWE: descriptor version 0 (AKM-defined); the MIC is AES-CMAC (SAE) or HMAC-SHA256-128 (OWE) */
	int ver = 0, mic_alg = akm == WPA_AKM_SAE ? 3 : 0, n, done, len, i, ok, fr, kl;
	uint16_t info;

	for (i = 0; i < 32; i++) {
		pmk[i] = (uint8_t)(i * 3 + 1);
		anonce[i] = 0x33;
		snonce_fixed[i] = 0x44;
	}
	memset(gtk, 0x77, sizeof(gtk));
	memset(&s, 0, sizeof(s));
	memset(&k, 0, sizeof(k));
	memcpy(s.pmk, pmk, 32);
	memcpy(s.aa, aa, 6);
	memcpy(s.spa, spa, 6);
	s.akm = akm;
	s.mfp = 1;
	s.ie_len = wpa_rsn_ie(s.ie, akm, 1, 1);
	if (rsn) {
		s.ap_rsn_ok = 1;
		wpa_rsn_sum(rsn == 1 ? rsn_m3 : rsn_psk, rsn == 1 ? sizeof(rsn_m3) : sizeof(rsn_psk), &s.ap_rsn);
	}

	/* M1 (AP): pairwise, ACK, version of the AKM */
	info = (uint16_t)(0x0080 | 0x0008 | ver);
	memset(m, 0, sizeof(m));
	len = 4 + 95;
	m[0] = 2; m[1] = 3; m[2] = (uint8_t)((len - 4) >> 8); m[3] = (uint8_t)(len - 4); m[4] = 2;
	m[5] = (uint8_t)(info >> 8); m[6] = (uint8_t)info;
	m[16] = 1;
	memcpy(m + 17, anonce, 32);
	n = wpa_rx(&s, m, (size_t)len, r, sizeof(r), &k, &done, rnd_snonce);
	ok = n == 4 + 95 + 22 ? 1 : 0;				/* M2 is ours */
	/* the AP derives the PTK from the nonces and checks the M2 MIC */
	ap_ptk(pmk, aa, spa, anonce, r + 17, ptk);
	memcpy(z, r, (size_t)n);
	memset(z + 81, 0, 16);
	wpa_mic(mic_alg, ptk, z, (size_t)n, mic);
	fr = ok && !memcmp(mic, r + 81, 16) && (r[6] & 7) == 0;
	if (!rsn)
		check(name[0] == 'S' ? "SAE 4-way: M2 version 0, AES-CMAC MIC with the AP's PTK" :
		      "OWE 4-way: M2 version 0, HMAC-SHA256 MIC with the AP's PTK", fr);

	/* M3 (AP): GTK KDE wrapped with the KEK (ptk[16..31]), MIC with the KCK */
	kde[0] = 0xdd; kde[1] = 22; kde[2] = 0x00; kde[3] = 0x0f; kde[4] = 0xac; kde[5] = 1; kde[6] = 1; kde[7] = 0;
	memcpy(kde + 8, gtk, 16);
	kl = 24;
	if (rsn) {			/* RSN IE, Transition Disable (WPA3-Personal), padding to 64 */
		memcpy(kde + kl, rsn_m3, sizeof(rsn_m3));
		kl += sizeof(rsn_m3);
		memcpy(kde + kl, "\xdd\x05\x00\x0f\xac\x20\x01", 7);
		kl += 7;
		kde[kl] = 0xdd;
		memset(kde + kl + 1, 0, sizeof(kde) - (size_t)kl - 1);
		kl = sizeof(kde);
	}
	wpa_aes_wrap(ptk + 16, kde, (size_t)kl, wrapped);
	info = (uint16_t)(0x0080 | 0x0008 | 0x0100 | 0x0040 | 0x0200 | 0x1000 | ver);
	memset(m, 0, sizeof(m));
	len = 4 + 95 + kl + 8;
	m[0] = 2; m[1] = 3; m[2] = (uint8_t)((len - 4) >> 8); m[3] = (uint8_t)(len - 4); m[4] = 2;
	m[5] = (uint8_t)(info >> 8); m[6] = (uint8_t)info;
	m[16] = 2;
	memcpy(m + 17, anonce, 32);
	m[97] = 0; m[98] = (uint8_t)(kl + 8);
	memcpy(m + 99, wrapped, (size_t)kl + 8);
	wpa_mic(mic_alg, ptk, m, (size_t)len, m + 81);
	n = wpa_rx(&s, m, (size_t)len, r, sizeof(r), &k, &done, rnd_snonce);
	if (rsn == 2) {
		check("4-way M3: RSN IE other than the beacon's -> WPA_RSN_MISMATCH, no keys",
		      n == WPA_RSN_MISMATCH && !done && !k.have_ptk && !k.have_gtk);
		return;
	}
	check(rsn ? "4-way M3 with the beacon's RSN IE: accepted, Transition Disable seen" :
	      "4-way M3: MIC checked, GTK unwrapped, PTK and GTK to install",
	      n > 0 && done == (WPA_PTK | WPA_GTK) && k.have_ptk && !memcmp(k.tk, ptk + 32, 16) &&
	      k.have_gtk && k.gtk_len == 16 && !memcmp(k.gtk, gtk, 16) && (!rsn || (k.have_rsn && k.td == 1)));
	if (rsn || n <= 0 || n > (int)sizeof(z))
		return;

	/* M4 (station): MIC with the AP's KCK */
	memcpy(z, r, (size_t)n);
	memset(z + 81, 0, 16);
	wpa_mic(mic_alg, ptk, z, (size_t)n, mic);
	check("4-way M4: version 0, MIC with the AP's KCK", n > 0 && !memcmp(mic, r + 81, 16) && (r[6] & 7) == 0);
}

int main(void)
{
	test_hkdf();
	test_ec();
	test_owe();
	test_wpa3();
	test_akms_mic();
	sim_4way("SAE 4-way (AKM 8)", WPA_AKM_SAE, 0);
	sim_4way("OWE 4-way (AKM 18)", WPA_AKM_OWE, 0);
	sim_4way("SAE 4-way (AKM 8)", WPA_AKM_SAE, 1);
	sim_4way("SAE 4-way (AKM 8)", WPA_AKM_SAE, 2);
	printf("%d of %d checks failed\n", fails, tests);
	return fails ? 1 : 0;
}
