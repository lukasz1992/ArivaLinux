// SPDX-License-Identifier: GPL-2.0
/*
 * ALi C3503D DSC block: one engine with one DMA for the CSA descrambler, AES
 * and SHA, so one driver owns it and one lock serialises its users.
 *
 *  - CSA: for ali-dmx (linux/platform_data/ali-dsc.h); keys in the key RAM.
 *  - AES-128/256 ecb/cbc/ctr and SHA-1/SHA-256: /dev/alice (uapi/linux/alice.h). The
 *    crypto API and AF_ALG are not used: they copy the data several times, and
 *    this CPU copies far slower than the engine works. The key is written to the
 *    key registers for each request.
 */
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/platform_data/ali-dsc.h>
#include <crypto/aes.h>
#include <crypto/sha.h>
#include <uapi/linux/alice.h>
#include <asm/io.h>
#include <asm/unaligned.h>

/* registers, from the vendor reference DSC register block */
#define DSC_CFG		0x000		/* [1:0] key mode (1: key registers), [19:16] stream, [28] set at init */
#define DSC_PID_CTL	0x004		/* [13:8] PID RAM index, [0] write */
#define DSC_PID_A	0x008
#define DSC_KEY_CTL	0x010		/* [14:8] key slot, [0] write, [16] even half, [17] odd half, [25:24] 0 = key RAM */
#define DSC_KEY_ODD	0x014		/* +14, +18 */
#define DSC_KEY_EVEN	0x01C		/* +1C, +20 */
#define DSC_PID_C	0x034
#define DSC_PID_B	0x038
#define DSC_CONF	0x040
#define DSC_SEQ		0x050
#define DSC_AUX_CTL	0x054		/* per-entry state RAM, cleared when an entry is written */
#define DSC_SRC		0x080
#define DSC_DST		0x084
#define DSC_LEN		0x088		/* TS mode: packets; pure data: bytes */
#define DSC_DMA		0x090
#define DMA_START	BIT(16)
#define DMA_AES		0x20000		/* data target */
#define DMA_SHA		0x40000
#define DMA_CSA		0x60000
#define DMA_TS		BIT(24)
#define DSC_ST		0x094		/* bit 4 done, bits 0/5 error, W1C; bit 8 busy */
#define DSC_CMDQ_CFG	0x0D8		/* [16] command queue on (left on by the boot loader) */
#define AES_CTL		0x200		/* [1:0] key bank, [2] data by DMA, [6:4] mode, [8] decrypt, [10:9] size (0: 128) */
#define AES_IV		0x230
#define AES_KEY1	0x250		/* bank 1 */
#define AES_KEY0	0x270		/* bank 0 */
#define AES_CTR		0x280		/* CTR: the counter block */
#define AES_256		0x400		/* size field: 2 */
#define AES_M_CBC	0x00
#define AES_M_ECB	0x10
#define AES_M_CTR	0x40
#define SHA_CTL		0x300		/* [31:29] 0 SHA-1, 2 SHA-256; [2:1] source, 0: the DMA */
#define SHA_WORD	0x314
#define SHA_INDEX	0x318		/* [3:0] word, [4] byte order, [5] data from the DMA */
#define DSC_SIZE	0x400

#define DSC_STREAM	0		/* stream id = DMX index */
#define SYS_RESET	0x18000084	/* bit 16: DSC */
#define TS_PACKET	188

#define ALI_AES_CHUNK	(16 * 1024)
#define ALI_BOUNCE	ALICE_SHA_MAX	/* a TLS record with the HMAC block and header in front */
#define GUARD		64		/* bytes on both sides of the bounce buffers, checked after each DMA */
#define GUARD_BYTE	0xA7

struct ali_dsc {
	void __iomem *regs, *rst;
	struct mutex lock;		/* the engine: registers, PID and key RAM, DMA, bounce buffers */
	u8 *in, *out;			/* bounce buffers of AES */
	/* CSA */
	s16 pid[ALI_DSC_PIDS];		/* -1 = free */
	u8 key[ALI_DSC_PIDS];
	u8 cw[ALI_DSC_KEYS][2][8];	/* even, odd: replayed after a reset */
	DECLARE_BITMAP(cw_set, 2 * ALI_DSC_KEYS);	/* bit 2*k + parity */
	unsigned int npids;
	unsigned long dmas, errors;
	unsigned int fails;		/* consecutive DMA failures */
	bool broken;			/* too many: pass packets through scrambled */
};

static struct ali_dsc *dsc;

/* --- the engine --------------------------------------------------------------------------------------------- */

/* PID RAM entry n: CSA1/2, 64-bit key from key RAM slot k, TS mode */
static void dsc_pid_write(struct ali_dsc *c, unsigned int n, int pid, unsigned int k)
{
	u32 a = 0, b = 0, cc = 0;
	const u32 st = DSC_STREAM;

	if (pid >= 0) {
		a = (k & 0x1F) | (u32)pid << 5 | (st & 7) << 18 | BIT(21) |
		    ((st >> 3) & 1) << 22 | ((k >> 5) & 1) << 23;
		b = ((k >> 6) & 3) | BIT(12) | ((st >> 4) & 0xF) << 16 | 0xA << 20;
		cc = k & 0x7F;
	}
	writel((readl(c->regs + DSC_PID_CTL) & 0xC0FF) | n << 8, c->regs + DSC_PID_CTL);
	writel(a, c->regs + DSC_PID_A);
	writel(b, c->regs + DSC_PID_B);
	writel(cc, c->regs + DSC_PID_C);
	writel(readl(c->regs + DSC_PID_CTL) | 1, c->regs + DSC_PID_CTL);
	/* clear the entry's state */
	writel(0, c->regs + 0x58);
	writel(0, c->regs + 0x5C);
	writel(0, c->regs + 0x60);
	writel(0, c->regs + 0x64);
	writel(0, c->regs + 0x68);
	writel((readl(c->regs + DSC_PID_CTL) & 0x80FF) | (n & 0x7F) << 8, c->regs + DSC_AUX_CTL);
	writel(readl(c->regs + DSC_AUX_CTL) | 1, c->regs + DSC_AUX_CTL);
}

/* key RAM slot k, even (low) or odd (high) half; words big-endian */
static void dsc_key_write(struct ali_dsc *c, unsigned int k, bool odd, const u8 *cw)
{
	u32 v = readl(c->regs + DSC_KEY_CTL) & ~(3U << 24);
	unsigned int off = odd ? DSC_KEY_ODD : DSC_KEY_EVEN;

	v = odd ? (v | BIT(17)) & ~BIT(16) : (v | BIT(16)) & ~BIT(17);
	v = (v & ~0x7F00) | (k & 0x7F) << 8;
	writel(v, c->regs + DSC_KEY_CTL);
	writel(get_unaligned_be32(cw), c->regs + off);
	writel(get_unaligned_be32(cw + 4), c->regs + off + 4);
	writel(v | 1, c->regs + DSC_KEY_CTL);
}

static void dsc_hw_init(struct ali_dsc *c)
{
	unsigned long flags;
	unsigned int n;

	/* SYS_RESET is shared, so no one may interleave the RMW */
	local_irq_save(flags);
	writel(readl(c->rst) | BIT(16), c->rst);
	local_irq_restore(flags);
	msleep(1);
	local_irq_save(flags);
	writel(readl(c->rst) & ~BIT(16), c->rst);
	local_irq_restore(flags);
	writel(readl(c->regs + DSC_CMDQ_CFG) & ~BIT(16), c->regs + DSC_CMDQ_CFG);
	writel(readl(c->regs + DSC_CFG) | BIT(28), c->regs + DSC_CFG);
	writel(0x3F, c->regs + DSC_ST);
	for (n = 0; n < ALI_DSC_PIDS; n++)
		dsc_pid_write(c, n, c->pid[n], c->key[n]);
	for (n = 0; n < 2 * ALI_DSC_KEYS; n++)
		if (test_bit(n, c->cw_set))
			dsc_key_write(c, n / 2, n & 1, c->cw[n / 2][n & 1]);
}

/* start the DMA set up in the registers and wait for it; called with the lock held */
static int dsc_dma(struct ali_dsc *c, u32 mode)
{
	/* 16 KiB or 128 packets take well below a millisecond */
	unsigned long timeout = jiffies + HZ / 50 + 1;
	/*
	 * Bits 4 and 5 end a transfer.  Bit 0 is an error for AES and SHA, but CSA sets it on good runs as
	 * well, and early: waiting on it there stops the engine in the middle (seen on the receiver).
	 */
	u32 st, bad = mode == (DMA_TS | DMA_CSA) ? 0x20 : 0x21;

	writel(mode | DMA_START, c->regs + DSC_DMA);
	while (!((st = readl(c->regs + DSC_ST)) & (0x10 | bad))) {
		if (time_after(jiffies, timeout))
			break;
		cpu_relax();
	}
	writel(st & 0x33, c->regs + DSC_ST);
	if ((st & bad) || !(st & 0x10)) {
		pr_err_ratelimited("ali-dsc: DMA failed, status %#x\n", st);
		dsc_hw_init(c);
		return -EIO;
	}
	return 0;
}

/* --- CSA, for the demux ------------------------------------------------------------------------------------- */

bool ali_dsc_present(void)
{
	return dsc;
}

void ali_dsc_csa_reset(void)
{
	unsigned int n;

	if (!dsc)
		return;
	mutex_lock(&dsc->lock);
	for (n = 0; n < ALI_DSC_PIDS; n++)
		dsc->pid[n] = -1;
	dsc->npids = 0;
	bitmap_zero(dsc->cw_set, 2 * ALI_DSC_KEYS);
	dsc->broken = false;
	dsc->fails = 0;
	dsc_hw_init(dsc);
	mutex_unlock(&dsc->lock);
}

void ali_dsc_csa_retry(void)
{
	if (!dsc)
		return;
	mutex_lock(&dsc->lock);
	dsc->broken = false;
	dsc->fails = 0;
	mutex_unlock(&dsc->lock);
}

int ali_dsc_csa_set_key(unsigned int slot, unsigned int odd, const u8 *cw)
{
	if (!dsc)
		return -ENODEV;
	if (slot >= ALI_DSC_KEYS || odd > 1)
		return -EINVAL;
	mutex_lock(&dsc->lock);
	memcpy(dsc->cw[slot][odd], cw, 8);
	set_bit(2 * slot + odd, dsc->cw_set);
	dsc_key_write(dsc, slot, odd, cw);
	mutex_unlock(&dsc->lock);
	return 0;
}

static int dsc_find_pid(struct ali_dsc *c, int pid)
{
	unsigned int n;

	for (n = 0; n < ALI_DSC_PIDS; n++)
		if (c->pid[n] == pid)
			return n;
	return -1;
}

int ali_dsc_csa_set_pid(u16 pid, int slot)
{
	int n, ret = 0;

	if (!dsc)
		return -ENODEV;
	if (pid > 0x1FFF || slot >= ALI_DSC_KEYS)
		return -EINVAL;
	mutex_lock(&dsc->lock);
	n = dsc_find_pid(dsc, pid);
	if (slot < 0) {
		if (n >= 0) {
			dsc->pid[n] = -1;
			dsc_pid_write(dsc, n, -1, 0);
			dsc->npids--;
		}
		goto out;
	}
	if (n < 0)
		n = dsc_find_pid(dsc, -1);
	if (n < 0) {
		ret = -ENOSPC;
		goto out;
	}
	if (dsc->pid[n] < 0)
		dsc->npids++;
	dsc->pid[n] = pid;
	dsc->key[n] = slot;
	dsc_pid_write(dsc, n, pid, slot);
out:
	mutex_unlock(&dsc->lock);
	return ret;
}

bool ali_dsc_csa_active(void)
{
	return dsc && READ_ONCE(dsc->npids) && !READ_ONCE(dsc->broken);
}

/* packets on PIDs without an entry are expected to pass unchanged */
int ali_dsc_csa_run(void *src, void *dst, unsigned int n)
{
	struct ali_dsc *c = dsc;
	int ret;

	if (!c)
		return -ENODEV;
	mutex_lock(&c->lock);
	dma_cache_wback((unsigned long)src, n * TS_PACKET);
	dma_cache_inv((unsigned long)dst, n * TS_PACKET);
	/* key mode 0 (bits 1:0): the boot loader leaves 1, with which the transfer never ends */
	writel((readl(c->regs + DSC_CFG) & ~0x000F0313) | DSC_STREAM << 16, c->regs + DSC_CFG);
	writel(BIT(8), c->regs + DSC_CONF);	/* TS packets */
	writel(readl(c->regs + DSC_SEQ) & ~BIT(4), c->regs + DSC_SEQ);
	writel(DMA_TS | DMA_CSA, c->regs + DSC_DMA);
	writel(n, c->regs + DSC_LEN);
	writel(virt_to_phys(src) & 0x1FFFFFFC, c->regs + DSC_SRC);
	writel(virt_to_phys(dst) & 0x1FFFFFFC, c->regs + DSC_DST);
	ret = dsc_dma(c, DMA_TS | DMA_CSA);
	c->dmas++;
	if (ret) {
		c->errors++;
		if (++c->fails >= 3) {
			/* do not let a dead descrambler stall the pump: CA_RESET / CA_SET_PID retries it */
			c->broken = true;
			pr_err_ratelimited("ali-dsc: CSA failing, descrambling off\n");
		}
	} else {
		c->fails = 0;
	}
	mutex_unlock(&c->lock);
	return ret;
}

void ali_dsc_csa_stats(unsigned int *pids, unsigned long *dmas, unsigned long *errors)
{
	*pids = dsc ? dsc->npids : 0;
	*dmas = dsc ? dsc->dmas : 0;
	*errors = dsc ? dsc->errors : 0;
}

/* --- AES ---------------------------------------------------------------------------------------------------- */

#define AES_LINE	32		/* cache line: only whole lines of a caller's buffer take DMA */
#define AES_MAX		(1024 * 1024)

/* a key ends where a 128 bit one does (the vendor library): a longer one starts that much lower */
static unsigned int aes_key_reg(unsigned int reg, unsigned int len)
{
	return reg + AES_BLOCK_SIZE - len;
}

static void aes_words(struct ali_dsc *c, unsigned int reg, const u8 *p, unsigned int words)
{
	int i;

	for (i = 0; i < words; i++)
		writel(get_unaligned_be32(p + 4 * i), c->regs + reg + 4 * i);
}

static int guard_ok(const u8 *buf, unsigned int size)
{
	unsigned int i;

	for (i = 0; i < GUARD; i++)
		if (buf[-GUARD + i] != GUARD_BYTE || buf[size + i] != GUARD_BYTE)
			return 0;
	return 1;
}

/*
 * len (a multiple of 16) from src to dst, which may be the same; the engine is
 * left as CSA wants it. Called with the lock held.
 */
static int aes_run(struct ali_dsc *c, const struct alice_aes *a, void *src, void *dst, unsigned int len)
{
	static const u32 modes[] = { AES_M_ECB, AES_M_CBC, AES_M_CTR };
	u32 cfg = readl(c->regs + DSC_CFG), seq = readl(c->regs + DSC_SEQ), mode = modes[a->mode];
	int i, ret;

	writel((cfg & ~0x000F0013) | 1, c->regs + DSC_CFG);
	writel(seq | BIT(4), c->regs + DSC_SEQ);
	writel(0, c->regs + DSC_CONF);
	aes_words(c, aes_key_reg(AES_KEY0, a->keylen), a->key, a->keylen / 4);
	aes_words(c, aes_key_reg(AES_KEY1, a->keylen), a->key, a->keylen / 4);
	if (a->mode != ALICE_ECB)
		aes_words(c, a->mode == ALICE_CTR ? AES_CTR : AES_IV, a->iv, 4);
	writel((readl(c->regs + AES_CTL) & ~0x3777) | 4 | mode |
	       (a->decrypt && a->mode != ALICE_CTR ? 0x100 : 0) | (a->keylen == 32 ? AES_256 : 0), c->regs + AES_CTL);
	dma_cache_wback((unsigned long)src, len);
	dma_cache_wback_inv((unsigned long)dst, len);
	writel(DMA_AES, c->regs + DSC_DMA);
	writel(len, c->regs + DSC_LEN);
	writel(virt_to_phys(src) & 0x1FFFFFFC, c->regs + DSC_SRC);
	writel(virt_to_phys(dst) & 0x1FFFFFFC, c->regs + DSC_DST);
	ret = dsc_dma(c, DMA_AES);
	dma_cache_inv((unsigned long)dst, len);
	/* no key stays behind */
	for (i = 0; i < a->keylen / 4; i++) {
		writel(0, c->regs + aes_key_reg(AES_KEY0, a->keylen) + 4 * i);
		writel(0, c->regs + aes_key_reg(AES_KEY1, a->keylen) + 4 * i);
	}
	writel(cfg, c->regs + DSC_CFG);
	writel(seq, c->regs + DSC_SEQ);
	return ret;
}

static void ctr_add(u8 *ctr, unsigned int blocks)
{
	int i;

	for (i = 15; i >= 0 && blocks; i--) {
		blocks += ctr[i];
		ctr[i] = blocks;
		blocks >>= 8;
	}
}

/* without an MMU a user buffer is a piece of the linear map, and the DMA can take it */
static bool in_ram(unsigned long p, unsigned int len)
{
#ifdef CONFIG_MMU
	return false;
#else
	return p >= PAGE_OFFSET && p + len >= p && p + len <= (unsigned long)high_memory;
#endif
}

static int aes_crypt(struct ali_dsc *c, struct alice_aes *a)
{
	unsigned long addr = a->data;
	unsigned int done = 0;

	if (a->mode > ALICE_CTR || (a->keylen != 16 && a->keylen != 32) || a->len > AES_MAX || (a->mode != ALICE_CTR && a->len % AES_BLOCK_SIZE))
		return -EINVAL;
	while (done < a->len) {
		unsigned long at = addr + done;
		unsigned int left = a->len - done, n = left, blocks;
		u8 __user *u = (u8 __user *)at;
		u8 next[AES_BLOCK_SIZE];
		bool direct = false;
		int ret = 0;

		/* whole cache lines in place; the ends of a buffer, and odd buffers, through ours */
		if (!(at % AES_BLOCK_SIZE) && in_ram(at, left)) {
			if (at % AES_LINE) {
				n = min_t(unsigned int, left, AES_LINE - at % AES_LINE);
			} else if (left >= AES_LINE) {
				n = round_down(left, AES_LINE);
				direct = true;
			}
		}
		n = min_t(unsigned int, n, ALI_AES_CHUNK);
		if (a->mode == ALICE_CTR) {
			/* the width of the engine's counter is not known: never let its low 32 bits wrap */
			u32 room = 0 - get_unaligned_be32(a->iv + 12);

			if (room && room < DIV_ROUND_UP(n, AES_BLOCK_SIZE)) {
				n = room * AES_BLOCK_SIZE;
				direct = false;
			}
		}
		blocks = DIV_ROUND_UP(n, AES_BLOCK_SIZE);
		if (a->mode == ALICE_CBC && a->decrypt &&
		    copy_from_user(next, u + n - AES_BLOCK_SIZE, AES_BLOCK_SIZE))
			return -EFAULT;
		mutex_lock(&c->lock);
		if (direct) {
			ret = aes_run(c, a, (void *)at, (void *)at, n);
		} else if (copy_from_user(c->in, u, n)) {
			ret = -EFAULT;
		} else {
			memset(c->in + n, 0, blocks * AES_BLOCK_SIZE - n);
			ret = aes_run(c, a, c->in, c->out, blocks * AES_BLOCK_SIZE);
			if (WARN_ONCE(!guard_ok(c->in, ALI_BOUNCE) || !guard_ok(c->out, ALI_BOUNCE),
				      "ali-dsc: the engine wrote outside its buffer"))
				ret = -EIO;
			if (!ret && copy_to_user(u, c->out, n))
				ret = -EFAULT;
		}
		mutex_unlock(&c->lock);
		if (ret)
			return ret;
		if (a->mode == ALICE_CBC) {
			if (!a->decrypt && copy_from_user(next, u + n - AES_BLOCK_SIZE, AES_BLOCK_SIZE))
				return -EFAULT;
			memcpy(a->iv, next, AES_BLOCK_SIZE);
		} else if (a->mode == ALICE_CTR) {
			ctr_add(a->iv, blocks);
		}
		done += n;
		cond_resched();
	}
	return 0;
}

/* --- SHA ---------------------------------------------------------------------------------------------------- */

/* the engine hashes one contiguous buffer and pads it itself: it cannot be fed in pieces */
static int sha_hash(struct ali_dsc *c, struct alice_sha *h)
{
	u32 seq, mode = h->size == SHA1_DIGEST_SIZE ? 0 : 2;
	unsigned int i, len = 0;
	const u8 *buf = c->in;
	int ret = 0;

	if ((h->size != SHA1_DIGEST_SIZE && h->size != SHA256_DIGEST_SIZE) || h->n > ALICE_PIECES)
		return -EINVAL;
	mutex_lock(&c->lock);
	if (h->n == 1 && !(h->piece[0].data % AES_BLOCK_SIZE) && h->piece[0].len <= ALICE_SHA_MAX &&
	    in_ram(h->piece[0].data, h->piece[0].len)) {
		buf = (const u8 *)(unsigned long)h->piece[0].data;	/* one aligned piece: no copy */
		len = h->piece[0].len;
	} else {
		for (i = 0; i < h->n; i++) {
			if (h->piece[i].len > ALICE_SHA_MAX - len) {
				ret = -EMSGSIZE;
				goto out;
			}
			if (copy_from_user(c->in + len, (void __user *)(unsigned long)h->piece[i].data,
					   h->piece[i].len)) {
				ret = -EFAULT;
				goto out;
			}
			len += h->piece[i].len;
		}
	}
	if (!len) {		/* the engine takes no empty DMA */
		memcpy(h->out, h->size == SHA1_DIGEST_SIZE ?
		       "\xda\x39\xa3\xee\x5e\x6b\x4b\x0d\x32\x55\xbf\xef\x95\x60\x18\x90\xaf\xd8\x07\x09" :
		       "\xe3\xb0\xc4\x42\x98\xfc\x1c\x14\x9a\xfb\xf4\xc8\x99\x6f\xb9\x24"
		       "\x27\xae\x41\xe4\x64\x9b\x93\x4c\xa4\x95\x99\x1b\x78\x52\xb8\x55", h->size);
		goto out;
	}
	seq = readl(c->regs + DSC_SEQ);
	writel(seq | BIT(4), c->regs + DSC_SEQ);
	writel(mode << 29, c->regs + SHA_CTL);
	writel(BIT(4) | BIT(5), c->regs + SHA_INDEX);
	dma_cache_wback((unsigned long)buf, len);
	writel(DMA_SHA, c->regs + DSC_DMA);
	writel(len, c->regs + DSC_LEN);
	writel(virt_to_phys((void *)buf) & 0x1FFFFFFC, c->regs + DSC_SRC);
	ret = dsc_dma(c, DMA_SHA);
	for (i = 0; !ret && i < h->size / 4; i++) {
		writel((readl(c->regs + SHA_INDEX) & 0x30) | i, c->regs + SHA_INDEX);
		/* the words come out in the CPU's order: the digest is big-endian */
		put_unaligned_be32(swab32(readl(c->regs + SHA_WORD)), h->out + 4 * i);
	}
	writel(seq, c->regs + DSC_SEQ);
out:
	mutex_unlock(&c->lock);
	return ret;
}

/* --- /dev/alice --------------------------------------------------------------------------------------------- */

static long alice_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *u = (void __user *)arg;
	union {
		struct alice_aes aes;
		struct alice_sha sha;
	} r;
	long ret;

	if (cmd != ALICE_AES && cmd != ALICE_SHA)
		return -ENOTTY;
	if (copy_from_user(&r, u, _IOC_SIZE(cmd)))
		return -EFAULT;
	ret = cmd == ALICE_AES ? aes_crypt(dsc, &r.aes) : sha_hash(dsc, &r.sha);
	if (!ret && copy_to_user(u, &r, _IOC_SIZE(cmd)))
		ret = -EFAULT;
	memzero_explicit(&r, sizeof(r));
	return ret;
}

static const struct file_operations alice_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= alice_ioctl,
	.llseek		= noop_llseek,
};

static struct miscdevice alice_dev = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "alice",
	.fops	= &alice_fops,
	.mode	= 0600,
};

/* --- the device --------------------------------------------------------------------------------------------- */

static u8 *bounce_alloc(struct device *dev)
{
	u8 *p = devm_kmalloc(dev, ALI_BOUNCE + 2 * GUARD, GFP_KERNEL);

	if (!p)
		return NULL;
	memset(p, GUARD_BYTE, ALI_BOUNCE + 2 * GUARD);
	return p + GUARD;
}

static int ali_dsc_probe(struct platform_device *pdev)
{
	struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	struct ali_dsc *c;
	unsigned int i;

	if (!res || resource_size(res) < DSC_SIZE)
		return -ENODEV;
	c = devm_kzalloc(&pdev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	mutex_init(&c->lock);
	for (i = 0; i < ALI_DSC_PIDS; i++)
		c->pid[i] = -1;
	c->regs = devm_ioremap_resource(&pdev->dev, res);
	c->rst = devm_ioremap(&pdev->dev, SYS_RESET, 4);
	c->in = bounce_alloc(&pdev->dev);
	c->out = bounce_alloc(&pdev->dev);
	if (IS_ERR(c->regs) || !c->rst || !c->in || !c->out)
		return -ENOMEM;
	dsc_hw_init(c);
	dsc = c;
	if (misc_register(&alice_dev))
		dev_warn(&pdev->dev, "no /dev/alice\n");
	dev_info(&pdev->dev, "CSA, AES-128/256, SHA-1/256\n");
	return 0;
}

static struct platform_driver ali_dsc_driver = {
	.probe	= ali_dsc_probe,
	.driver	= {
		.name = "ali-dsc",
		.suppress_bind_attrs = true,	/* the demux calls into it */
	},
};
static int __init ali_dsc_init(void)
{
	return platform_driver_register(&ali_dsc_driver);
}
/* before the demux, which asks at its probe whether the engine is there */
fs_initcall(ali_dsc_init);
