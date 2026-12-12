// SPDX-License-Identifier: GPL-2.0
/*
 * nodedump - copy a range of VCA2 node RAM to the host through the PLX DMA
 * engine and expose it as /sys/kernel/debug/nodedump/data.
 *
 *   insmod nodedump.ko ntb_bdf=0x0300 dma_bdf=0x0102 node_pa=0x27d6000 len=0x40000
 *   strings /sys/kernel/debug/nodedump/data ; rmmod nodedump
 *
 * Read-only on the node. Only point it at node RAM: an engine read of an
 * address the node cannot serve wedges the DMA channel until the host reboots.
 */
#include <linux/debugfs.h>
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/vmalloc.h>

static unsigned int ntb_bdf = 0x0300;
static unsigned int dma_bdf = 0x0102;
static unsigned long node_pa = 0x100000;
static unsigned long len = 4096;
module_param(ntb_bdf, uint, 0444);
module_param(dma_bdf, uint, 0444);
module_param(node_pa, ulong, 0444);
module_param(len, ulong, 0444);

#define CHUNK 4096UL
#define MAXLEN (4UL << 20)

typedef int (*add_fn)(void *xdev, dma_addr_t addr, size_t len, dma_addr_t *out);
typedef void (*del_fn)(void *xdev, dma_addr_t addr);

struct plx_dma_device_head {
	struct pci_dev *pdev;
	struct dma_device dma_dev;
};

static struct dentry *dir;
static struct debugfs_blob_wrapper blob;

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

static int __init nodedump_init(void)
{
	struct pci_dev *ntb = NULL, *dma = NULL;
	struct plx_dma_device_head *d;
	struct dma_device *dd;
	struct dma_chan *chan;
	add_fn add_entry;
	del_fn del_entry;
	dma_addr_t loc_dma = 0;
	void *xdev, *loc = NULL;
	unsigned long off;
	int rc = -ENODEV;

	if (!len || len > MAXLEN || (len & (CHUNK - 1)) || (node_pa & (CHUNK - 1)))
		return -EINVAL;
	add_entry = (add_fn)ksym("plx_add_a_lut_entry");
	del_entry = (del_fn)ksym("plx_del_a_lut_entry");
	if (!add_entry || !del_entry)
		return -ENOENT;
	ntb = pci_get_domain_bus_and_slot(0, ntb_bdf >> 8, ntb_bdf & 0xff);
	dma = pci_get_domain_bus_and_slot(0, dma_bdf >> 8, dma_bdf & 0xff);
	if (!ntb || !dma)
		goto out;
	xdev = pci_get_drvdata(ntb);
	d = pci_get_drvdata(dma);
	if (!xdev || !d || d->pdev != dma || d->dma_dev.dev != &dma->dev ||
	    list_empty(&d->dma_dev.channels) || !d->dma_dev.device_prep_dma_memcpy) {
		pr_err("nodedump: driver data layout check failed\n");
		goto out;
	}
	dd = &d->dma_dev;
	chan = list_first_entry(&dd->channels, struct dma_chan, device_node);

	blob.data = vzalloc(len);
	loc = dma_alloc_coherent(&dma->dev, CHUNK, &loc_dma, GFP_KERNEL);
	if (!blob.data || !loc) {
		rc = -ENOMEM;
		goto out;
	}

	for (off = 0; off < len; off += CHUNK) {
		struct dma_async_tx_descriptor *tx;
		dma_addr_t peer_off = 0;
		dma_cookie_t cookie;
		enum dma_status st;

		if (add_entry(xdev, (dma_addr_t)(node_pa + off), CHUNK, &peer_off)) {
			pr_err("nodedump: A-LUT entry failed at +0x%lx\n", off);
			rc = -EIO;
			goto out;
		}
		tx = dd->device_prep_dma_memcpy(chan, loc_dma,
				pci_resource_start(ntb, 2) + peer_off, CHUNK,
				DMA_PREP_FENCE);
		if (!tx) {
			del_entry(xdev, peer_off);
			rc = -ENOMEM;
			goto out;
		}
		cookie = tx->tx_submit(tx);
		st = dma_submit_error(cookie) ? DMA_ERROR : dma_sync_wait(chan, cookie);
		del_entry(xdev, peer_off);
		if (st != DMA_COMPLETE) {
			pr_err("nodedump: engine read failed at +0x%lx (status %d)\n", off, st);
			rc = -EIO;
			goto out;
		}
		memcpy(blob.data + off, loc, CHUNK);
	}
	blob.size = len;
	dir = debugfs_create_dir("nodedump", NULL);
	debugfs_create_blob("data", 0400, dir, &blob);
	pr_info("nodedump: %s node_pa 0x%lx len 0x%lx copied\n", pci_name(ntb), node_pa, len);
	rc = 0;
out:
	if (loc)
		dma_free_coherent(&dma->dev, CHUNK, loc, loc_dma);
	if (rc) {
		vfree(blob.data);
		blob.data = NULL;
	}
	pci_dev_put(dma);
	pci_dev_put(ntb);
	return rc;
}

static void __exit nodedump_exit(void)
{
	debugfs_remove_recursive(dir);
	vfree(blob.data);
}

module_init(nodedump_init);
module_exit(nodedump_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Dump VCA2 node RAM through the PLX DMA engine");
