/* Read-only register dump for the ALi C3503D AVC path.  /dev/mem on this no-MMU kernel returns the
 * uncached KSEG1 view, so aAligned 32-bit reads are safe.  Nothing here writes to the hardware. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#include "hwdbg.h"

#define PAGE 4096UL

static volatile uint32_t *map_page(unsigned long phys)
{
	static int fd = -1;
	void *p;

	if (fd < 0)
		fd = open("/dev/mem", O_RDONLY);
	if (fd < 0) {
		perror("hwdbg: /dev/mem");
		return NULL;
	}
	p = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, fd, phys & ~(PAGE - 1));
	if (p == MAP_FAILED) {
		perror("hwdbg: mmap");
		return NULL;
	}
	return (volatile uint32_t *)((char *)p + (phys & (PAGE - 1)));
}

struct regdef { uint32_t off; const char *name; };

static void dump_named(const char *title, volatile uint32_t *base, const struct regdef *r, unsigned int n)
{
	printf("hwdbg: %s\n", title);
	for (unsigned int i = 0; i < n; i++)
		printf("hwdbg:   +%03x %-12s %08x\n", r[i].off, r[i].name, base[r[i].off / 4]);
}

static void dump_range(const char *title, volatile uint32_t *base, uint32_t from, uint32_t to)
{
	printf("hwdbg: %s (%03x..%03x)\n", title, from, to);
	for (uint32_t o = from; o <= to; o += 4)
		printf("hwdbg:   +%03x %08x\n", o, base[o / 4]);
}

uint32_t hw_vpo_ctrl(void)
{
	volatile uint32_t *vou = map_page(0x18006000UL);

	return vou ? vou[0x190 / 4] : 0xffffffffU;
}

void hw_regs_dump(const char *tag)
{
	static const struct regdef vedef[] = {
		{ 0x00, "VE_HEADER" }, { 0x04, "PPS/ctl" }, { 0x08, "SLICE0" }, { 0x0C, "SLICE1" },
		{ 0x10, "VE_CTRL" }, { 0x14, "VE_START" }, { 0x18, "VE_STATUS" }, { 0x20, "MB_CNT" },
		{ 0x24, "VBV_ST" }, { 0x28, "BITS" }, { 0x2C, "AVAIL" }, { 0x30, "VBV_END" },
		{ 0x40, "REFLIST" }, { 0x4C, "SLOT" }, { 0x50, "MBCOL" }, { 0x54, "MBNEIGH" },
		{ 0x58, "SCRATCH58" }, { 0x5C, "SCRATCH5C" }, { 0x78, "WINDOW" }, { 0x80, "AVC_CTRL" },
		{ 0x84, "AVC_START" }, { 0x88, "AVC_STATUS" }, { 0x8C, "MB_CNT2" }, { 0xE8, "THRESH" },
		{ 0x100, "MAF_LUMA0" }, { 0x104, "MAF_CHROMA0" }, { 0x118, "MAF_IDX" }, { 0x11C, "MAF_FLAGS" },
	};
	static const struct regdef con[] = {
		{ 0xC0, "RING_BASE" }, { 0xC4, "RING_COUNT" }, { 0xC8, "KICK" }, { 0xCC, "STATUS" },
	};
	static const struct regdef vp[] = {
		{ 0x160, "VP_MAF" }, { 0x164, "VP_Y_TOP" }, { 0x168, "VP_Y_BOT" },
		{ 0x16C, "VP_C_TOP" }, { 0x170, "VP_C_BOT" }, { 0x178, "VP_MB" },
		{ 0x190, "VP_CTRL" }, { 0x194, "VP_FIELD" }, { 0x19C, "VP_ALPHA" },
		{ 0x1E4, "VP_COEF" }, { 0x1E8, "VP_ORDER" }, { 0x1F4, "VP_PREV_Y" },
		{ 0x1F8, "VP_PREV_Y2" },
	};

	volatile uint32_t *ve = map_page(0x18004200UL);
	volatile uint32_t *vou = map_page(0x18006000UL);

	printf("hwdbg: === %s ===\n", tag);
	if (ve) {
		dump_named("VE 0x18004200", ve, vedef, sizeof(vedef) / sizeof(vedef[0]));
		dump_named("AVC console 0x18004000", map_page(0x18004000UL), con, sizeof(con) / sizeof(con[0]));
		dump_range("VE frame table 0x18004240..0x1800425C", ve, 0x40, 0x5C);
	}
	if (vou) {
		dump_named("VOU/VP 0x18006000", vou, vp, sizeof(vp) / sizeof(vp[0]));
		printf("hwdbg:   +004 VOU_ISR %08x\n", vou[0x004 / 4]);
	}
	fflush(stdout);
}
