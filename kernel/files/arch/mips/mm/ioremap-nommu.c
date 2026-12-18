/*
 * This file is subject to the terms and conditions of the GNU General Public
 * License.  See the file "COPYING" in the main directory of this archive
 * for more details.
 *
 * Copyright (C) 2026 ALiLinux project
 *
 * No-MMU ioremap: there are no page tables to remap into, so device
 * windows are only reachable through the fixed kseg1 mapping, which
 * covers the low 512 MB of physical address space uncached.  Anything
 * outside that window (and any request for a cachable mapping) cannot
 * be served and is rejected.
 */
#include <linux/export.h>
#include <linux/fb.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/init.h>

#include <asm/addrspace.h>
#include <asm/io.h>

#define IS_LOW512(addr)	(!((phys_addr_t)(addr) & (phys_addr_t) ~0x1fffffffULL))
#define IS_KSEG1(addr)	(((unsigned long)(addr) & ~0x1fffffffUL) == CKSEG1)

void __iomem * __ioremap(phys_addr_t phys_addr, phys_addr_t size,
	unsigned long flags)
{
	phys_addr_t last_addr = phys_addr + size - 1;

	/* Don't allow wraparound or zero size. */
	if (!size || last_addr < phys_addr)
		return NULL;

	if (flags != _CACHE_UNCACHED ||
	    !(IS_LOW512(phys_addr) && IS_LOW512(last_addr))) {
		WARN_ONCE(1, "ioremap(0x%pa, 0x%pa): no fixed kseg1 window "
			  "for this address\n", &phys_addr, &last_addr);
		return NULL;
	}

	return (void __iomem *) CKSEG1ADDR(phys_addr);
}
EXPORT_SYMBOL(__ioremap);

void __iounmap(const volatile void __iomem *addr)
{
	/*
	 * Everything ioremap() hands out here is a fixed kseg1 window,
	 * nothing to unmap.  The generic iounmap() only calls us when
	 * the address is not a statically-known kseg1 address; warn on
	 * anything else.
	 */
	if (!IS_KSEG1(addr))
		WARN_ONCE(1, "iounmap: bad address %p\n", addr);
}
EXPORT_SYMBOL(__iounmap);

#ifdef CONFIG_FB
/*
 * mmap() of /dev/fbN on nommu: the mapping is the framebuffer's own memory
 * through the fixed uncached KSEG1 window (the same view /dev/mem hands out,
 * accepted by remap_pfn_range() in mm/nommu.c).  Needs smem_start in the low
 * 512 MB, as for ioremap above.
 */
unsigned long get_fb_unmapped_area(struct file *filp, unsigned long orig_addr,
				   unsigned long len, unsigned long pgoff,
				   unsigned long flags)
{
	struct fb_info *info = filp->private_data;
	unsigned long start, size, off = pgoff << PAGE_SHIFT;

	if (!info)
		return (unsigned long) -ENODEV;
	start = info->fix.smem_start & PAGE_MASK;
	size = PAGE_ALIGN(info->fix.smem_len + (info->fix.smem_start & ~PAGE_MASK));
	if (off > size || len > size - off || !IS_LOW512(start + size - 1))
		return (unsigned long) -EINVAL;
	return CKSEG1ADDR(start + off);
}
EXPORT_SYMBOL(get_fb_unmapped_area);
#endif
