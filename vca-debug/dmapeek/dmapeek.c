// SPDX-License-Identifier: GPL-2.0
/*
 * dmapeek - one-shot: read `len` bytes of VCA2 node memory at `node_pa` into
 * a host buffer using the PLX DMA engine (not the CPU), then print the first
 * words. Everything happens in init; the module then sits idle until rmmod.
 *
 * Method follows austingregoryus/vca2 compute/dma (alut_hmap.c, dmabench.c):
 * borrow the dma_chan plx87xx_dma registered, map node memory with the
 * driver's own plx_add_a_lut_entry(), pull through NTB BAR2.
 *
 *   insmod dmapeek.ko ntb_bdf=0x0300 dma_bdf=0x0102 node_pa=0x100000 len=64
 */
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/pci.h>

static unsigned int ntb_bdf = 0x0300;	/* 03:00.0 node 0 NTB */
static unsigned int dma_bdf = 0x0102;	/* 01:00.2 node 0 DMA engine */
static unsigned long node_pa = 0x100000;
static unsigned long len = 64;
module_param(ntb_bdf, uint, 0444);
module_param(dma_bdf, uint, 0444);
module_param(node_pa, ulong, 0444);
module_param(len, ulong, 0444);
static unsigned int cpu_write;		/* 1: CPU writes cpu_val to node_pa first */
static unsigned int cpu_val = 0xc0ffee01;
module_param(cpu_write, uint, 0444);
static unsigned int cpu_read;		/* 1: CPU does ioread32/ioread8 at node_pa */
module_param(cpu_read, uint, 0444);
module_param(cpu_val, uint, 0444);
static unsigned int no_dma;		/* 1: skip every engine operation */
module_param(no_dma, uint, 0444);

#define BUF_SZ 4096UL

typedef int (*add_fn)(void *xdev, dma_addr_t addr, size_t len, dma_addr_t *out);
typedef void (*del_fn)(void *xdev, dma_addr_t addr);

struct plx_dma_device_head {
	struct pci_dev *pdev;
	struct dma_device dma_dev;
};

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

static int __init dmapeek_init(void)
{
	struct pci_dev *ntb = NULL, *dma = NULL;
	struct plx_dma_device_head *d;
	struct dma_device *dd;
	struct dma_chan *chan;
	struct dma_async_tx_descriptor *tx;
	dma_cookie_t cookie;
	enum dma_status st;
	add_fn add_entry;
	del_fn del_entry;
	dma_addr_t peer_off = 0, loc_dma = 0;
	void *xdev, *loc = NULL;
	u32 *p;
	int rc = -ENODEV, mapped = 0;

	if (!len || len > BUF_SZ || (len & 63) || (node_pa & 63))
		return -EINVAL;
	add_entry = (add_fn)ksym("plx_add_a_lut_entry");
	del_entry = (del_fn)ksym("plx_del_a_lut_entry");
	if (!add_entry || !del_entry) {
		pr_err("dmapeek: A-LUT symbols not found\n");
		return -ENOENT;
	}
	ntb = pci_get_domain_bus_and_slot(0, ntb_bdf >> 8, ntb_bdf & 0xff);
	dma = pci_get_domain_bus_and_slot(0, dma_bdf >> 8, dma_bdf & 0xff);
	if (!ntb || !dma)
		goto out;
	xdev = pci_get_drvdata(ntb);
	d = pci_get_drvdata(dma);
	if (!xdev || !d || d->pdev != dma || d->dma_dev.dev != &dma->dev ||
	    list_empty(&d->dma_dev.channels) || !d->dma_dev.device_prep_dma_memcpy) {
		pr_err("dmapeek: driver data layout check failed\n");
		goto out;
	}
	dd = &d->dma_dev;
	chan = list_first_entry(&dd->channels, struct dma_chan, device_node);
	if (chan->device != dd)
		goto out;

	loc = dma_alloc_coherent(&dma->dev, BUF_SZ, &loc_dma, GFP_KERNEL);
	if (!loc) {
		rc = -ENOMEM;
		goto out;
	}
	memset(loc, 0x5a, BUF_SZ);
	p = loc;

	/* control: host buffer -> host buffer through the same engine */
	if (!no_dma) {
		dma_addr_t ctl_dma;
		u32 *ctl = dma_alloc_coherent(&dma->dev, BUF_SZ, &ctl_dma, GFP_KERNEL);

		if (!ctl) {
			rc = -ENOMEM;
			goto out;
		}
		memset(ctl, 0xc3, BUF_SZ);
		tx = dd->device_prep_dma_memcpy(chan, loc_dma, ctl_dma, len, DMA_PREP_FENCE);
		if (tx) {
			cookie = tx->tx_submit(tx);
			st = dma_submit_error(cookie) ? DMA_ERROR : dma_sync_wait(chan, cookie);
			pr_info("dmapeek: control host->host: status %d, buffer %08x %08x (expect c3c3c3c3)\n",
				st, p[0], p[1]);
		} else {
			pr_err("dmapeek: control prep failed\n");
		}
		dma_free_coherent(&dma->dev, BUF_SZ, ctl, ctl_dma);
		if (!tx || p[0] != 0xc3c3c3c3) {
			pr_err("dmapeek: control copy failed, not touching the node\n");
			rc = -EIO;
			goto out;
		}
		memset(loc, 0x5a, BUF_SZ);
	}

	if (add_entry(xdev, (dma_addr_t)node_pa, BUF_SZ, &peer_off)) {
		pr_err("dmapeek: plx_add_a_lut_entry failed\n");
		rc = -EIO;
		goto out;
	}
	mapped = 1;
	pr_info("dmapeek: %s via %s: node_pa=0x%lx -> BAR2 0x%llx + 0x%llx, host buf dma=0x%llx, len=%lu\n",
		pci_name(ntb), pci_name(dma), node_pa,
		(u64)pci_resource_start(ntb, 2), (u64)peer_off, (u64)loc_dma, len);

	if (cpu_write) {
		void __iomem *va = ioremap(pci_resource_start(ntb, 2) + peer_off, 4);

		if (va) {
			iowrite32(cpu_val, va);
			iounmap(va);
			pr_info("dmapeek: CPU wrote %08x to node_pa 0x%lx\n", cpu_val, node_pa);
		}
	}
	if (cpu_read) {
		void __iomem *va = ioremap(pci_resource_start(ntb, 2) + peer_off, 4096);

		if (va) {
			ktime_t t0 = ktime_get();
			u32 v32 = ioread32(va);
			s64 us32 = ktime_us_delta(ktime_get(), t0);
			u8 v8;

			t0 = ktime_get();
			v8 = ioread8(va);
			pr_info("dmapeek: CPU ioread32=%08x (%lld us), ioread8=%02x (%lld us)\n",
				v32, us32, v8, ktime_us_delta(ktime_get(), t0));
			iounmap(va);
		}
	}
	if (no_dma) {
		rc = 0;
		goto out;
	}
	tx = dd->device_prep_dma_memcpy(chan, loc_dma,
			pci_resource_start(ntb, 2) + peer_off, len, DMA_PREP_FENCE);
	if (!tx) {
		pr_err("dmapeek: prep failed\n");
		rc = -ENOMEM;
		goto out;
	}
	cookie = tx->tx_submit(tx);	/* releases the driver's prep_lock */
	if (dma_submit_error(cookie)) {
		pr_err("dmapeek: submit error %d\n", cookie);
		rc = -EIO;
		goto out;
	}
	st = dma_sync_wait(chan, cookie);
	pr_info("dmapeek: dma status %d (%s); buffer now %08x %08x %08x %08x%s\n", st,
		st == DMA_COMPLETE ? "complete" : "NOT complete",
		p[0], p[1], p[2], p[3],
		p[0] == 0x5a5a5a5a ? "  (unchanged fill pattern)" : "");
	rc = 0;
out:
	if (mapped)
		del_entry(xdev, peer_off);
	if (loc)
		dma_free_coherent(&dma->dev, BUF_SZ, loc, loc_dma);
	pci_dev_put(dma);
	pci_dev_put(ntb);
	return rc;
}

static void __exit dmapeek_exit(void) { }

module_init(dmapeek_init);
module_exit(dmapeek_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("One-shot PLX DMA engine read of VCA2 node memory");
