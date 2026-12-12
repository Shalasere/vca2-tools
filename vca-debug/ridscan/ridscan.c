// SPDX-License-Identifier: GPL-2.0
/*
 * ridscan - find which requester ID (bus:dev) the PLX NT virtual-side RID LUT
 * must contain for CPU reads of VCA2 node memory to complete.
 * Tries every bus:dev, 16 LUT entries at a time, with one 4-byte CPU read of
 * node address `node_pa` per trial; restores the LUT afterwards.
 *   insmod ridscan.ko ; dmesg | grep ridscan ; rmmod ridscan
 */
#include <linux/io.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/sched.h>

static unsigned int ntb_bdf = 0x0300;
static unsigned int lut_off = 0x3edb4;	/* NT0 virtual RID LUT, 8 regs x 2 entries */
static unsigned long node_pa;		/* node address 0: IVT, never all-ones */
module_param(ntb_bdf, uint, 0444);
module_param(lut_off, uint, 0444);
module_param(node_pa, ulong, 0444);

typedef int (*add_fn)(void *xdev, dma_addr_t addr, size_t len, dma_addr_t *out);
typedef void (*del_fn)(void *xdev, dma_addr_t addr);

static unsigned long ksym(const char *name)
{
	struct kprobe kp = { .symbol_name = name };
	unsigned long addr;

	if (register_kprobe(&kp) < 0)
		return 0;
	addr = (unsigned long)kp.addr;
	unregister_kprobe(&kp);
	return addr;
}

static u16 ent(unsigned int bus, unsigned int dev)
{
	return (bus << 8) | (dev << 3) | 1;
}

static int __init ridscan_init(void)
{
	add_fn add_entry = (add_fn)ksym("plx_add_a_lut_entry");
	del_fn del_entry = (del_fn)ksym("plx_del_a_lut_entry");
	struct pci_dev *ntb;
	void __iomem *lut = NULL, *win = NULL;
	dma_addr_t peer_off = 0;
	void *xdev;
	u32 saved[8], v;
	unsigned int bus, base, i, trials = 0;
	int mapped = 0, found = 0;

	if (!add_entry || !del_entry)
		return -ENOENT;
	ntb = pci_get_domain_bus_and_slot(0, ntb_bdf >> 8, ntb_bdf & 0xff);
	if (!ntb)
		return -ENODEV;
	xdev = pci_get_drvdata(ntb);
	lut = ioremap(pci_resource_start(ntb, 0) + lut_off, 32);
	if (!xdev || !lut)
		goto out;
	if (add_entry(xdev, (dma_addr_t)node_pa, 4096, &peer_off))
		goto out;
	mapped = 1;
	win = ioremap(pci_resource_start(ntb, 2) + peer_off, 4096);
	if (!win)
		goto out;
	for (i = 0; i < 8; i++)
		saved[i] = ioread32(lut + 4 * i);

	for (bus = 0; bus < 256 && !found; bus++) {
		for (base = 0; base < 32 && !found; base += 16) {
			for (i = 0; i < 8; i++)
				iowrite32(ent(bus, base + 2 * i) |
					  ((u32)ent(bus, base + 2 * i + 1) << 16), lut + 4 * i);
			v = ioread32(win);
			trials++;
			if (v != 0xffffffff) {
				unsigned int dev;

				pr_info("ridscan: HIT bus %u devs %u..%u: read %08x\n",
					bus, base, base + 15, v);
				for (dev = base; dev < base + 16; dev++) {
					for (i = 0; i < 8; i++)
						iowrite32(0, lut + 4 * i);
					iowrite32(ent(bus, dev), lut);
					v = ioread32(win);
					if (v != 0xffffffff) {
						pr_info("ridscan: requester is %02x:%02x.x (single entry read %08x)\n",
							bus, dev, v);
						found = 1;
					}
				}
			}
			cond_resched();
		}
	}
	for (i = 0; i < 8; i++)
		iowrite32(saved[i], lut + 4 * i);
	pr_info("ridscan: %s after %u trials; LUT restored (%08x %08x)\n",
		found ? "found" : "NO requester ID made a CPU read work",
		trials, ioread32(lut), ioread32(lut + 4));
out:
	if (win)
		iounmap(win);
	if (mapped)
		del_entry(xdev, peer_off);
	if (lut)
		iounmap(lut);
	pci_dev_put(ntb);
	return 0;
}

static void __exit ridscan_exit(void) { }

module_init(ridscan_init);
module_exit(ridscan_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Brute-force the host requester ID needed in the VCA2 NT RID LUT");
