// SPDX-License-Identifier: GPL-2.0
/*
 * nt_poke - read (and optionally write) ONE 32-bit register in BAR0 of a PCI
 * device at module load, then stay loaded doing nothing. Debug aid for the
 * Intel VCA2 PLX switch registers, whose BAR0 is owned by plx87xx.
 *   insmod nt_poke.ko bdf=0x0300 off=0x3edb4            (read)
 *   insmod nt_poke.ko bdf=0x0300 off=0x3edb4 val=0x10009 wr=1   (write, reads back)
 */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/io.h>

static unsigned int bdf = 0x0300;	/* bus<<8 | devfn */
static unsigned int off;
static unsigned int val;
static bool wr;
module_param(bdf, uint, 0444);
module_param(off, uint, 0444);
module_param(val, uint, 0444);
module_param(wr, bool, 0444);

static int __init nt_poke_init(void)
{
	struct pci_dev *pdev = pci_get_domain_bus_and_slot(0, bdf >> 8, bdf & 0xff);
	void __iomem *va;
	u32 before, after;

	if (!pdev)
		return -ENODEV;
	if ((off & 3) || off + 4 > pci_resource_len(pdev, 0)) {
		pci_dev_put(pdev);
		return -EINVAL;
	}
	va = ioremap(pci_resource_start(pdev, 0) + off, 4);
	if (!va) {
		pci_dev_put(pdev);
		return -ENOMEM;
	}
	before = ioread32(va);
	if (wr)
		iowrite32(val, va);
	after = ioread32(va);
	pr_info("nt_poke: %s BAR0+0x%x: %08x%s -> %08x\n", pci_name(pdev), off,
		before, wr ? " (written)" : "", after);
	iounmap(va);
	pci_dev_put(pdev);
	return 0;
}

static void __exit nt_poke_exit(void) { }

module_init(nt_poke_init);
module_exit(nt_poke_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("One-shot PCI BAR0 register peek/poke for VCA2 debugging");
