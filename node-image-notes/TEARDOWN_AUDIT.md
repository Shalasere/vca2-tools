# VCA2 host driver stack: unload/teardown audit

Scope: `/root/src/intel-vca2-dkms/modules/vca/` (host role, kernel 6.12), read-only review, 2026-12-08.
Paths below are relative to that directory unless they start with `/`. Kernel references are to
`/usr/src/linux-source-6.12.tar.xz` (extracted copy: `drivers/dma/dmaengine.c`, `kernel/irq/manage.c`).

Labels: **CERTAIN** means the code alone proves it. **SUSPECTED** means it depends on timing or on
hardware behaviour.

---

## 0. Executive summary

`rmmod plx87xx` is unsafe for three separate reasons. The hang reports probably mix all three.

1. **Untracked kernel threads that outlive their data and their module text.** These are the
   MV first-boot manager (`plx87xx/plx_main.c:1044`), the vca_mgr power/reset ioctl threads
   (`vca_mgr/vca_mgr_main.c:111,141,211`) and the VOP `vinit` thread (`vop/vop_common.c:1370`).
   Removing the module while one of them runs gives a use-after-free and then execution of freed
   module text.
2. **Wrong order in `plx_remove()`** (`plx87xx/plx_main.c:1108-1138`). The LBP IRQ and the
   cross-device context table are torn down *before* their consumers. The doorbell IRQ stays live
   while the device page, the A-LUT manager, the bounce buffer and the DMA channel are freed. The
   device-page address is cleared in the scratchpad *after* the page is freed.
3. **DMA that can still be in flight when its memory is freed.** plx87xx_dma has no
   `device_terminate_all` (`plx87xx_dma/plx_dma.c:792-801`). Completion timeouts are disabled on
   the engine (`plx_dma.c:338`). `free_chan_resources` frees the descriptor ring even when the
   graceful pause timed out (`plx_dma.c:156-167,422`). Clients free their buffers after only
   NULLing `tx->callback`.

Independently, **loading plx87xx on a MonteVista (VCA2) card power-cycles every node.** The
first-boot manager does a 5.2 s hold and then a 0.2 s press of each node's power button
(`plx_main.c:867-877`, `plx87xx/plx_hw.c:37-38`). So "load with all nodes off" turns them on, and
"nodes sitting in BIOS" gets them force-cycled. A module parameter to skip this is a prerequisite
for the stage goal.

With the daemon stopped, no device node open, and nodes powered off, most of the remaining hazards
need a race to trigger. The certain ones are listed first in §5.

---

## 1. Module dependency and unload order

### 1.1 How it was derived

* I grepped every `EXPORT_SYMBOL*` in the dkms tree and every caller of each exported symbol.
* I cross-checked against `modinfo -F depends` on the prebuilt modules in
  `/root/src/VCAC-SW/modules` (an older tree built for 6.19; it uses the same module split).
* Non-symbol couplings (dmaengine, bus drivers, struct layout) come from reading the code.

| Module | Hard (symbol) deps | Evidence |
|---|---|---|
| plx87xx | vop_bus, vca_csm_bus, vca_mgr_bus, vca_mgr_extd_bus, vca_csa_bus, **vop**, **vcablkfe**, **vcablk_bckend** | `plx_main.c:323-372` (bus register calls, `vcablkebe_register`, `vcablk_register`), `plx_hw_ops_blockio.c:182` (`vop_stop_network_traffic`, exported `vop/vop_vringh.c:1165`), `plx_hw_ops_vca_csm.c:124,129`; modinfo: `vca_csm_bus,vcablkfe,vcablk_bckend,vop_bus,vca_csa_bus,vca_mgr_bus,vca_mgr_extd_bus,vop` |
| vop | vop_bus, vca_virtio, vca_virtio_ring, vca_vringh, vca_virtio_net | modinfo |
| vca_virtio_net | vca_virtio, vca_virtio_ring | modinfo |
| vca_csm / vca_mgr / vca_mgr_extd / vca_csa | their own bus only | modinfo |
| vcablkfe, vcablk_bckend, plx87xx_dma, all buses, vca_virtio, vca_virtio_ring, vca_vringh | none | modinfo |

Soft couplings that modinfo does not show:

* **plx87xx to plx87xx_dma, through dmaengine.** `dma_request_channel()` (`plx_main.c:269`) calls
  `try_module_get(chan->device->owner)` (`dmaengine.c:459`). The owner is set from
  `device->dev->driver->owner` (`dmaengine.c:1192`). So `rmmod plx87xx_dma` fails with EBUSY while
  plx87xx holds channels. Unbinding the DMA PCI device through sysfs bypasses that protection
  (see §3.1).
* **vop to plx87xx, through struct layout.** vop dereferences `struct plx_device` directly
  (`vop/vop_common.c:46,1289-1291,1340-1342`). A rebuilt plx87xx with a changed `struct plx_device`
  must never run under an old vop. Always reload both.
* **The vop device carries `dma_ops` that point into plx87xx** (`plx_main.c:359`,
  `plx87xx/plx_boot.c:_plx_dma_ops`). The vop device must be gone before plx87xx text is freed.
* **vca_csm, vca_mgr and vca_mgr_extd are bus drivers with no symbol link to plx87xx.** They can be
  removed while plx87xx stays loaded. Their `remove` calls back into plx87xx hw_ops
  (`vca_csm/vca_csm_main.c:401` leads to `plx_stop`). That makes them a good first, separate step.
* The host does not load vca_csa (`load_host_core.sh` comment). plx87xx still needs vca_csa_bus.

### 1.2 Required order

Unload: plx87xx (or its management clients first, see below), then plx87xx_dma, then
vcablk_bckend and vcablkfe, then vop, then vca_virtio_net, vca_vringh, vca_virtio_ring and
vca_virtio, then vca_csm, vca_mgr, vca_mgr_extd and vca_csa if any are still loaded, then the five
buses.

The load order is the reverse, as in `/root/src/intel-vca2-dkms/modules/load_host_core.sh`. That
script hides every failure with `|| true`; the new one must not.

### 1.3 Proposed script outline (unload, reload)

```sh
#!/bin/sh
# vca-reload.sh  -- outline only; run with console capture (NanoKVM/netconsole), never over the VCA link
set -eu
K=<dir with new .ko>

# --- 0. stop every user ----------------------------------------------------
systemctl stop vca-thermal.timer vca-thermal.service vcactl.service vca_agent.service || true
#   vca-thermal.sh issues `vcactl pwrbtn-long`, which spawns a detached kthread (§3.4, fix F2)
pgrep -x vcactld && die "vcactld still running"
pgrep -x vcactl  && die "vcactl still running"
sleep 7            # > POWER_OFF_HOLD_TIME (5.2 s + margin, plx_hw.c:37) until F2 lands
for f in /dev/vca[0-9]* /dev/vca_mgr* /dev/vca_blk_bcknd* /dev/vop_virtio* /proc/vca_os_reboot; do
    [ -e "$f" ] && fuser -s "$f" && die "$f is open"          # §4: open fds => UAF after unbind
done
# host virtio-net interfaces (if any node was booted) down + no IPs in use
# record HW state for diffing:   cat /sys/kernel/debug/plx87xx/*/spad  (and dump_regs_complete)
# refuse if the DMA engine is already hung:  grep -q 1 /sys/bus/pci/drivers/plx87xx_dma/*/plx_dma_hang && die
# refuse unless every node is confirmed off (csm sysfs state / link width), see §6

# --- 1. management clients first (each triggers plx_stop -> vop unregister) --
rmmod vca_mgr_extd; rmmod vca_mgr; rmmod vca_csm

# --- 2. NT endpoints one at a time, cpu0 LAST (owns vca_mgr and plx_contexts[card][0]) --
for id in <CPU2 dev-id> <CPU1 dev-id> <CPU0 dev-id>; do
    d=$(device path whose /device == $id under /sys/bus/pci/drivers/plx87xx_vca/)
    echo "${d##*/}" > /sys/bus/pci/drivers/plx87xx_vca/unbind      # watch dmesg between steps
done
rmmod plx87xx
[ "$(cat /sys/module/plx87xx_dma/refcnt)" = 0 ] || die "DMA channel still held"
rmmod plx87xx_dma
rmmod vcablk_bckend vcablkfe
rmmod vop
rmmod vca_virtio_net vca_vringh vca_virtio_ring vca_virtio
rmmod vca_csa 2>/dev/null || true
rmmod vca_csa_bus vca_mgr_extd_bus vca_mgr_bus vca_csm_bus vop_bus

# --- 3. reload (same order as load_host_core.sh, but fail fast) -------------
for m in bus/vop_bus bus/vca_csm_bus bus/vca_mgr_bus bus/vca_mgr_extd_bus bus/vca_csa_bus \
         vca_virtio/vca_virtio vca_virtio/vca_virtio_ring vca_virtio/vca_vringh vca_virtio/vca_virtio_net \
         vca_csm/vca_csm vca_mgr/vca_mgr vca_mgr_extd/vca_mgr_extd \
         blockio/vcablkfe blockio/vcablk_bckend plx87xx_dma/plx87xx_dma; do insmod "$K/vca/$m.ko"; done
insmod "$K/plx87xx.ko" first_boot_mgr=0      # parameter to be added (F1); without it nodes get power-cycled
dmesg | grep -E 'dma hang detected|Probe failed|DMA channels # 0' && die   # plx_dma.c:179, plx_main.c:1096, :271
systemctl start vcactl.service vca-thermal.timer
```

Step 2 (per-device unbind) is optional once the fixes land. Until then it localises any hang to
one endpoint, and it makes the cpu0-last order explicit. The order `pci_unregister_driver` uses
depends on bind order, which deferred probing can permute.

---

## 2. plx87xx: probe and error unwind, remove

### 2.1 What probe sets up (`plx_probe`, `plx_main.c:904-1099`)

| # | Step | Line | Resource / side effect | Undone on probe error? | Undone in remove? |
|---|---|---|---|---|---|
| P1 | `plx_device_create` | 932, 606-631 | kzalloc xdev, `g_plx_ida` id | yes, 1094 | yes, 1137 |
| P2 | `plx_pci_device_init` | 942, 648-677 | enable, bus master, regions, DMA mask | yes, 1092 | yes, 1136 |
| P3 | `plx_map_resources` | 948, 695-730 | ioremap MMIO, ioremap_wc aperture | yes, 1090 | yes, 1135 |
| P4 | `plx_hw_init` | 954, `plx_hw.c:386-507` | **HW:** RID LUT and DMA RID LUT (`plx_hw.c:472-481`); A-LUT disable+clear+enable (`plx_hw.c:297-311`); **kzalloc ALM entries** (`plx_hw.c:496`, `plx_alm.c:156`) | **no**: `plx_hw_deinit` is never called on the error path | partly: ALM freed (1126), A-LUT control cleared (1128); entries and RID LUT left |
| P5 | `plx_identify_self` | 961, 551-584 | **takes a reference on the node-0 pci_dev** (`pci_get_device`, 558; loop breaks with `found_dev` held, 566-572) | **no** | **no** (ref leaked on every probe) |
| P6 | `plx_setup_interrupts` | 976, `plx_intr.c:494-515` | callback table+IDA, `request_threaded_irq` (INTx, shared), affinity hint, **HW: doorbell mask cleared** (`plx_hw.c:706-711`) | yes, 1086 | yes, 1134 (late, see R10) |
| P7 | `plx_dp_init` + `plx_bootparam_init` + `plx_dp_notify` | 989-995 | coherent device page; **HW: dp address in SPAD** (`plx_main.c:143`, `plx_hw.c:1807-1812`) | yes, 1082 | yes, 1133 (free happens *before* the SPAD clear, 131-133) |
| P8 | `plx_create_debug_dir` | 1003 | debugfs files with `xdev` as private data | yes, 1080 | yes, 1131 |
| P9 | `plx_request_dma_chan` | 1007 | dmaengine channel (module ref on plx87xx_dma); failure gives **-EPROBE_DEFER** | yes, 1078 | yes, 1130 |
| P10 | `plx_remote_init` | 1012, `plx_remote.c:176-192` | 2-page coherent bounce buffer on the **DMA engine's** struct device | yes, 1077 | yes, 1129 |
| P11 | `register_plx_context` | 1016 | global `plx_contexts[card][cpu] = xdev` | **no** if `plx_lbp_init` fails (goto at 1021 skips the `lbp_deinit:` label) | yes, 752 via 1115 |
| P12 | `plx_lbp_init` | 1017, `plx_lbp.c:95-139` | doorbell-0 callback; **HW: SPAD E5_READY = NOT_READY** (`plx_lbp.c:120`) | yes, 1075 | yes, 1115 (first, see R1) |
| P13 | VV: `plx_card_reset`; **MV: `plx_init_vca_g2_gpios` + `kthread_run(plx_first_boot_mgr)`** | 1036-1046 | **untracked kthread** pressing node power buttons for up to 3x(0.5+5.2+0.2+60) s (`plx_main.c:854-894`) | **no** | **no** |
| P14 | `plx_register_device` | 1056, 317-388 | csm, mgr (cpu0), mgr_extd (cpu2), blockio backend (misc device + f2b IRQ callback) | yes (internal unwind at 382-385) | yes, 1121 |
| P15 | `plx_create_symlink_to_dma_engine` | 1063 | sysfs link `dma_device` | n/a (last step) | yes, 1118 |
| (non-production only) | `plx_register_deffered_hs` | 1027, 488-522 | global kthread (`plx_main.c:84,495`) + doorbell callback `hs_irq`, **HW: HSDB SPAD** (515) | n/a: success path is `goto exit` | **never**: neither thread nor `hs_irq` is released |

### 2.2 Probe error-unwind asymmetries (`plx_main.c:1071-1094`)

* **U1 (CERTAIN): ALM leak on every failed probe, including every -EPROBE_DEFER.** -EPROBE_DEFER
  is the normal result when plx87xx_dma is not bound yet. `plx_hw_deinit` is never called on the
  error path: the labels from `unmap_resources:` downward do not include it.
* **U2 (CERTAIN): pci_dev reference leak in `plx_identify_self`** (`plx_main.c:558-583`). There is
  no `pci_dev_put(found_dev)`. One leak per probe attempt.
* **U3 (CERTAIN): dangling `plx_contexts` entry if `plx_lbp_init` fails.** Line 1021 jumps to
  `dma_remove:` (1076), which skips `plx_try_deinit_lbp` (1075). The freed xdev stays in
  `plx_contexts`. Other endpoints and vca_mgr then dereference it (`plx_hw.c:1077`,
  `plx_hw_ops_vca_mgr.c:30-36`, `plx_main.c:870`).
* **U4 (CERTAIN): first-boot manager thread outlives a failed probe.** If `plx_register_device`
  fails (1056-1059) after the kthread started (1044), xdev is freed under the running thread.
* **U5 (CERTAIN): device page freed before its bus address is withdrawn from the node.**
  `plx_dp_uninit` (128-135) calls `dma_free_coherent` first and only then `plx_set_dp_addr(xdev, 0)`.
  This is the same ordering defect as in remove. The host published the address at 143, during the
  same failed probe.
* **U6 (CERTAIN): IRQ handler left installed on an error inside `plx_setup_intx`.**
  `plx_intr.c:345-358`: if `plx_irq_set_affinity_node_hint` fails after `request_threaded_irq`
  succeeded, the `err:` path frees only the callback table. The handler stays registered with an
  xdev that will be freed. This is rare, because the affinity hint seldom fails.
* **U7 (CERTAIN, HW state): stale A-LUT entries are never cleared at probe.** `_plx_a_lut_enable`
  (`plx_hw.c:297-311`) calls `plx_a_lut_clear`, which loops `segments_num` times (`plx_hw.c:276`).
  `segments_num` is still 0 there because the xdev was kzalloc'd and `plx_alm_init` only runs later
  (`plx_hw.c:496`). The "clear" is therefore a no-op, and `plx_alm_reset` does `memset(NULL, 0, 0)`.
  The previous session's permission bits stay in the hardware while the new allocator thinks every
  segment is free.
* U8 (CERTAIN, minor): if `plx_alm_init` fails (`plx_hw.c:496-506`), probe unwinds with the A-LUT
  left enabled in hardware.

### 2.3 What remove tears down, in order (`plx_remove`, `plx_main.c:1108-1138`)

| # | Line | Action | Problem |
|---|---|---|---|
| R0 | (missing) | first-boot manager kthread not stopped | **CERTAIN UAF** if `rmmod` runs within about 3 min of load on an MV card. The thread uses `xdev` and `plx_contexts[card][0]` (`plx_main.c:870-878`) and runs module text. If cpu0 is removed first, the other endpoints' boot-manager threads pass a NULL or freed context to `plx_card_press_power_button`. |
| R1 | 1115 | `plx_try_deinit_lbp`: `plx_lbp_deinit` (frees the doorbell-0 callback, `plx_lbp.c:142-148`) and `unregister_plx_context` | **Done before the consumers are unregistered (R3).** vca_csm ioctls can still run LBP operations, which then wait out their timeouts with no IRQ (`plx_lbp.c:192`). vca_mgr on cpu0 can still reset or power this node. `plx_card_reset` checks the context (`plx_hw.c:1077`) and later calls `plx_lbp_reset_start`, which dereferences `plx_contexts[card][cpu]` **without a NULL check** (`plx_lbp.c:66`) while holding the LBP mutex. An oops there leaves the mutex held forever. The next `plx_lbp_deinit` (`plx_lbp.c:144`) then **hangs remove in D state**. |
| R2 | 1118 | remove sysfs symlink | fine |
| R3 | 1121 | `plx_unregister_device` (394-432): csm, then mgr, then mgr_extd, then blockio backend | csm remove runs `vca_csm_stop` (`vca_csm_main.c:401`), then `plx_stop` (`plx_hw_ops_vca_csm.c:92-137`). That unregisters the host vop device (up to about 4-10 s per virtio device, §3.2). It then **re-arms the blockio f2b IRQ and allocates a new doorbell** (`plx_hw_ops_vca_csm.c:121-134`) one call before that backend is destroyed. vca_mgr is unregistered *after* csm, so power and reset can still fire during csm teardown. In-flight ioctls are not drained (§3.4). |
| R4 | 1123-1124 | blockio dev page (link side only) | n/a on host |
| R5 | 1126 | `plx_hw_deinit`: free ALM entries | **IRQ, DMA channel, bounce buffer and debugfs are all still live.** The debugfs `alm_state` reader (`plx_debugfs.c:710-728`) and any late `plx_ioremap` run against a freed or zeroed manager. In practice they only see `segments_num == 0` because `plx_alm_release` zeroes it (`plx_alm.c:187-189`), but nothing synchronises them. |
| R6 | 1128 | host-side `A_LUT_CONTROL = 0` | Entries are not cleared (U7). The peer (link-side) A-LUT that the host enabled in `plx_lbp.c:456,697` (`plx_a_lut_peer_enable`, `plx_hw.c:321-328`) is **left enabled**. RID LUTs are left programmed (needed by the node side, see §6). |
| R7 | 1129 | `plx_remote_exit` | Frees the bounce buffer **without `remote_lock`**, so a concurrent `plx_remote_read` can be inside `plx_remote_read_dma` (`plx_remote.c:147-152`). It also frees it **even if an earlier `dma_sync_wait` timed out**. That descriptor is still queued, and its destination is this buffer (`plx_remote.c:37-55,71-73`). plx87xx_dma cannot terminate it (§3.1). |
| R8 | 1130 | `plx_free_dma_chan`, then `dma_release_channel`, then plx87xx_dma `free_chan_resources` | Busy-waits up to 5 s with `mdelay(1000)` (`plx_dma.c:156-163`, `PLX_DMA_PAUSE_TO = 5`, `plx_dma.h:38`). It then frees the descriptor ring even on timeout (§3.1). The channel is shared by vop and vcablk, which already got their copies of `dma_ch` (`plx_main.c:348,361`, `plx_hw_ops_vca_csm.c:55`). They are gone by now, so this is fine. |
| R9 | 1131 | delete debugfs | fine (debugfs drains active readers) |
| R10 | 1132-1133 | `plx_dp_uninit` | Frees the device page and only then clears `PLX_DPLO/DPHI` (U5). A running node OS keeps its own mapping of that page (it maps the host page through its A-LUT) and can keep writing into the freed host page (§6). |
| R11 | 1134 | `plx_free_interrupts` (`plx_intr.c:525-541`) | First point where doorbells are masked (DBIMS). The IRQ was live through R1-R10. Callbacks still on `cb_list` run against torn-down state: at least `hs_irq` (non-production) and anything leaked by U6 or leak L1. Pending doorbell *status* (DBIC) is not cleared. `plx_release_callbacks` **stops at the first empty slot** (`plx_intr.c:259-260`), so later callbacks are leaked, and their `name` strings are never freed (`plx_intr.c:267`; compare 204-205). |
| R12 | 1135-1137 | unmap, `pci_disable_device` (clears bus master), free xdev | fine |
| (missing) | | No SPAD reset for the node BIOS: `PLX_LBP_SPAD_E5_READY` keeps its last value (E5_READY after a handshake, `plx_lbp.c:365`) | The node BIOS may believe a host is present (§6). |

Other teardown-relevant defects in plx87xx:

* `plx_shutdown` calls the whole `plx_remove` (`plx_main.c:1140-1143`) at host shutdown or reboot,
  with all the hazards above, including R1 and the LBP mutex. It is a plausible reboot-hang
  contributor (SUSPECTED).
* `plx_init` returns `1` when procfs fails (`plx_main.c:1158-1161`). A positive init return is
  logged but the module stays loaded with no PCI driver registered. A later `rmmod` then runs
  `pci_unregister_driver` on a driver that was never registered, and frees debugfs twice
  (CERTAIN). procfs creation fails exactly when `/proc/vca_os_reboot` still exists, for example
  left over from a previous instance.
* procfs (`plx87xx/plx_procfs.c`): `proc_ops` has no owner. `proc_remove` drains in-flight calls
  and closes openers. The `poll()` waitqueue is a static object in the module (`plx_procfs.c:27`).
  vcactld polls it with infinite timeout (`/root/src/VCAC-SW/apps/src/daemon.cpp:184-188`). If the
  daemon is still polling when the module text is freed, its eventual `poll_freewait` touches freed
  memory (CERTAIN if the daemon is not stopped).
* `plx_remote_read` checks `remote_buf` without the lock (`plx_remote.c:142`) and reads
  `remote_mode` after unlocking (154). This is harmless during normal operation but racy against
  R7.
* The first-boot manager only runs if cpu0 probed first (`plx_main.c:1036`). Which nodes get
  power-cycled at load therefore depends on probe order.

### 2.4 Hardware state left behind after `rmmod plx87xx`

| State | Left as | Who may act on it |
|---|---|---|
| Doorbell mask | all masked (`plx_hw.c:717-722`) | – |
| Doorbell status | pending bits not cleared | on reload, `plx_setup_interrupts` unmasks (`plx_intr.c:513`) and stale bits fire immediately, with no callbacks registered; harmless |
| Host A-LUT control | 0 (`plx_main.c:1128`) | – |
| Host A-LUT entries / permissions | stale (U7) | host aperture only |
| **Peer (link-side) A-LUT control** | **enabled** (`plx_lbp.c:456,697`) | node to host translation stays open (§6) |
| RID LUT / DMA RID LUT | programmed | must stay; the project notes say removing the DMA entry wedges the engine |
| `PLX_DPLO/DPHI` (dp address) | 0, but only after the free (U5) | node OS/driver |
| `PLX_LBP_SPAD_E5_READY` | last value (READY / WAITING_FOR_IRQ) | **node BIOS LBP** |
| `PLX_LBP_SPAD_i7_*` | last value (node-owned) | node BIOS |
| GPIO power/reset bits | released, if no kthread was mid-press at unload | – |
| DMA engine | paused and registers cleared (`plx_dma.c:128-140`), or **stuck IN_PROGRESS** if a read to a dead peer is outstanding (completion timeout disabled, `plx_dma.c:338`) | survives until PLX reset or host reboot |

---

## 3. Other modules

### 3.1 plx87xx_dma (`plx87xx_dma/plx_pci.c`, `plx_dma.c`, `plx_debugfs.c`)

Probe (`plx_pci.c:88-136`): pcim enable+iomap, `plx_dma_probe` (`plx_dma.c:814-846`: devm threaded
IRQ, MSI, affinity hint, `dma_async_device_register`, per-device debugfs dir), then the sysfs
attribute `plx_dma_hang`.

Remove (`plx_pci.c:138-146`): remove the attribute, run `plx_dma_remove` (`plx_dma.c:853-857`:
`dma_async_device_unregister`, then `devm_free_irq` and `pci_disable_msi`), then `kfree`.

* **D1 (CERTAIN): no `device_terminate_all`** (`plx_dma.c:792-801`), so no client can cancel a
  timed-out descriptor. `dmaengine_terminate_*()` return -ENOSYS.
* **D2 (CERTAIN): `free_chan_resources` frees the descriptor ring even if the engine did not
  pause** (`plx_dma.c:415-424`; `plx_dma_disable_chan` only logs the timeout at 164-165).
  Write-back is enabled (`plx_dma.c:189`), so an engine that later resumes or completes writes
  descriptor status into freed coherent memory. Combined with the disabled completion timeout
  (`plx_dma.c:338`), a read to a powered-off or hung peer never completes. The project notes record
  this as `dma_hang`, cleared only by a host reboot.
* D3 (CERTAIN): `free_chan_resources` busy-waits up to 5 s (`mdelay(1000)` x 5, `plx_dma.c:156-163`)
  in the `dma_release_channel` path under `dma_list_mutex`. That is slow, not a hang.
* **D4 (CERTAIN): no `device_release`, and `dma_dev` is freed straight after unregister**
  (`plx_pci.c:144-145`). If the PCI device is unbound while plx87xx holds the channel (sysfs
  `unbind`, or PCI removal; plain `rmmod` is blocked by the module ref), `dmaengine.c:1150-1152`
  warns and plx87xx continues on freed memory.
* **D5 (CERTAIN): per-device debugfs dir is never removed on remove** (`plx_debugfs.c:650-688`;
  nothing in `plx_dma_remove`). It disappears only through `debugfs_remove_recursive` of the parent
  in module exit (`plx_pci.c:169`), which runs *after* `pci_unregister_driver` has freed `dma_dev`
  (168). Files point at freed data in that window, and permanently after an unbind. A rebind cannot
  create the same name.
* D6 (CERTAIN): the IRQ affinity hint set at `plx_dma.c:742` is not cleared before
  `devm_free_irq` (`plx_dma.c:747-755`). This triggers `WARN_ON_ONCE(desc->affinity_hint)` at
  `kernel/irq/manage.c:1939`. Contrast plx87xx's INTx path, which clears it (`plx_intr.c:535`).
* D7 (CERTAIN): probe error after a successful `plx_dma_probe` (attribute creation fails,
  `plx_pci.c:124-129`) does `kfree(dma_dev)` while it is still registered with dmaengine and has a
  live IRQ.
* D8 (CERTAIN, debug only): debugfs `intr_test` and `flush` submit on the channel without owning it
  (`plx_debugfs.c:366-443`).
* `plx_dma_intr_handler` returns `IRQ_WAKE_THREAD` unconditionally on a possibly shared line
  (`plx_dma.c:719-723,737`). Not a teardown issue.

Module refcounting works for the normal `rmmod` path (dmaengine module ref). The danger is D2: the
hardware outliving the memory it was given.

### 3.2 vop (host side: device created by `plx_start`, `plx_hw_ops_vca_csm.c:52-55`)

Remove path: `vop_unregister_device`, then `vop_driver_remove` (`vop/vop_main.c:988-1003`), then
`vop_host_uninit` (`vop/vop_vringh.c:1307-1336`). For each virtio device that one calls
`vop_virtio_del_card_device` (`vop_vringh.c:1078-1113`), then `misc_deregister`, debugfs removal
and `kfree(vi)`.

* **"Node not responding" loop** (`vop_vringh.c:1035-1076,1089-1090`). It sends the remove doorbell
  and then waits in 1 s steps for `guest_ack`: at most 10 s, or about 4 s if the node never
  acknowledges reception (`retry > 2`). It is **bounded**, roughly 4 s per virtio device with the
  node off. It is skipped when `h2c_config_db == -1` (1047-1051).
* **V1 (CERTAIN): `common_dev_start` spawns an untracked `vinit` kthread** (`vop_common.c:1370`).
  With the peer not ready it loops in `sync_descr_wait_for_ready` (`vop_common.c:1088-1091`,
  `msleep(100)`). `common_dev_stop` handles `ready_old == STARTING` by *not waiting at all*
  (`vop_common.c:1399`): it sets `ready = STOP` and returns. `vop_release` then frees `vdev`
  (`vop_vringh.c:1194`), which contains `cdev`. The `vinit` thread wakes within 100 ms and reads
  `cdev->ready` from freed memory. If vop is unloaded in that window it executes freed text. This
  is the expected state whenever a virtio device was added and the node is off or hung.
* **V2 (CERTAIN): `common_dev_stop` waits for the worker threads with
  `wait_for_completion_interruptible`** (`vop_common.c:1400-1413`). A signal to the `rmmod`
  process (Ctrl-C, systemd stop timeout) skips the wait, and `buffer_dma_ring_deinit` (1417) then
  frees pages the threads are using.
* V3 (CERTAIN): `kthread_run_on_node` calls `set_cpus_allowed_ptr(__k, …)` before checking
  `IS_ERR(__k)` (`vop_common.c:160-172`).
* V4 (SUSPECTED race): `buffer_dma_ring_item_reset` NULLs `tx->callback` with no lock against
  `plx_dma_cleanup` (`vop_common.c:347-353` vs `plx_dma.c:316-318`). The pages are then
  unmapped and freed (`vop_common.c:431-443`) while a descriptor may still be reading them
  (direction is TO_DEVICE, so the risk is a stale-data leak to the node and a callback UAF, not
  host corruption).
* V5 (CERTAIN with an open fd): `vop_host_uninit` drops `vop_mutex` inside a `list_for_each_safe`
  (`vop_vringh.c:1318-1333`). A concurrent `vop_release` can free `tmp`.
* V6 (CERTAIN with an open fd): after `kfree(vi)` (`vop_main.c:1002`), an fd that never added a
  device calls `vop_release` (`vop_vringh.c:1178`, `mutex_lock(&vi->vop_mutex)`), and `vop_ioctl`
  calls `VCA_VIRTIO_ADD_DEVICE` (1243). Both touch the freed `vi`. fops owner = vop
  (`vop_vringh.c:1271`) pins only vop, not plx87xx, which removes the device.
* The misc-minor workaround grabs static minors 64-254 (`vop_vringh.c:1292-1300`), and the same
  pattern appears in vca_mgr and vcablk. This is cosmetic.

### 3.3 vcablk_bckend (`blockio/vcablk_bcknd/*.c`, `blockio/hal_pci/vcablk_bcknd_hal_pci.c`)

Remove path: `vcablkebe_unregister`, then `vcablk_bcknd_unregister` (`vcablk_bcknd.c:933-942`).
That calls `set_dev_page(0)`, then `clean` (846-861: `unregister_f2b_callback` frees the doorbell
callback, `destroy(i, force)` for each disk, then `flush_work`), then `misc_deregister`, then
`kfree(bdev)`.

* **B1 (CERTAIN race): `flush_work(&bdev->work_ftb)` runs after the disks are destroyed**
  (`vcablk_bcknd.c:854-857`). `vcablk_bcknd_ftb_work` (300-460) takes no lock and walks
  `device_array[]` (399-449), so it can run concurrently with `vcablk_bcknd_destroy`, which frees
  `bckd` (225-227). It can also re-open and re-map the dev page (356-358) after it was closed, which
  leaks an A-LUT mapping. The flush must come right after the IRQ is freed.
* B2 (CERTAIN with an open fd or an in-flight ioctl): `misc_deregister` comes *after* destroy
  (`vcablk_bcknd.c:939-940`), and `clean` does not take `bdev->lock` (which the ioctl does, 526). An
  in-flight `VCA_BLK_OPEN_DISC` can create a disk after the destroy loop. Any open fd keeps
  `container_of(file->private_data)` to the freed `bdev` (522-523).
* **B3 (SUSPECTED, hardware dependent): outstanding async DMA when disk buffers are freed.**
  `vcablk_bcknd_buffer_deinit` NULLs `tx->callback` racily and then does
  `dma_unmap_single`/`free_pages` (`vcablk_bcknd_disk.c:149-178`). These buffers are DMA
  *destinations* for writes from the node (`vcablk_bcknd_dma_async`, `hal_pci/…:131-173`). A
  descriptor still in flight writes into freed host pages. `vcablk_bcknd_disk_end_threads` stops
  the kthreads (`vcablk_bcknd_disk.c:901-933`) but never waits for submitted descriptors.
* Disk kthreads: correctly `kthread_stop`ped, with a 10 s accounting wait
  (`vcablk_bcknd_disk.c:901-927`). File handles: `filp_open`/`filp_close` are paired in the media
  code (`vcablk_bcknd_media.c:35,41`) and closed in `vcablk_bcknd_disk_destroy` (970-973). With the
  dev page already closed, the force-destroy path skips the peer handshakes
  (`vcablk_bcknd.c:104,159`), so **no peer wait occurs on unload**.
* B4 (CERTAIN, slow-path hazard): every peer read goes through `vcablk_rd`, then `read_remote`
  (`vcablk_bcknd_hal.h:63-67`). On compono that is DMA mode, where each read can take a 5 s
  busy-wait `dma_sync_wait` (`dmaengine.c:529-541`) and wedge the engine for good if the node is
  dead (D2). That happens on daemon `VCA_BLK_CLOSE_DISC` with a dev page still mapped
  (`vcablk_bcknd.c:618-633`, then 105-128), so closing disks after a node was powered off can kill
  the DMA engine before unload even starts.
* vcablkfe is loaded on the host only to satisfy symbols (`plx_main.c:372` is link-side only). Its
  module init and exit are empty.

### 3.4 Management modules

**vca_csm** (`vca_csm/vca_csm_main.c`)

* Remove (394-403): `list_del`, `cdev_del`, `vca_csm_stop` (runs `plx_stop` under `vca_csm_mutex`),
  then `device_destroy`. In-flight ioctls are **not drained**. `cdev_del` blocks only new opens.
* C1 (CERTAIN race): `VCA_AGENT_COMMAND` (`_plx_csm_agent_command`, `plx_hw_ops_vca_csm.c:447-505`)
  polls `xdev->dp` for up to 20 s without any lock held by remove. plx87xx can unregister csm and
  free `dp` (R10) under it. LBP ioctls (boot ramdisk etc.) serialise only on `lbp_lock`, which R1
  frees *before* csm is unregistered.
* C2 (CERTAIN with an open fd): `vca_cpu_open` stores a raw `cdev` pointer without `get_device`
  (315-330). After the device is unregistered and its last reference dropped
  (`bus/vca_csm_bus.c` `vca_csm_release_dev`, kfree), an ioctl on the old fd jumps through
  `cdev->hw_ops` into freed memory, and into freed plx87xx text if plx87xx was unloaded. The
  cdev/fops owner (340, 363) pins only vca_csm.
* C3 (CERTAIN): if no list entry matches the minor, `cdev` is left as `container_of(&vca_csm_list)`,
  a bogus pointer (320-327).
* C4 (CERTAIN, race): a `CSM_START` can run after `vca_csm_stop` in remove (`vca_csm_main.c:224-233`
  vs 401) and register a vop device nobody unregisters. Its `dma_ops` point into plx87xx (§1.1).
* sysfs attributes (`vca_csm_sysfs.c`) are on the class device. kernfs drains them, but they stay
  callable until `device_destroy`, after `plx_stop` has cleared the config buffers. A
  `set_net_config` store in that window leaks a DMA-mapped buffer (SUSPECTED).

**vca_mgr** (`vca_mgr/vca_mgr_main.c`)

* **M1 (CERTAIN): detached kthreads.** `VCA_RESET`, `VCA_POWER_BUTTON` and `VCA_SET_SMB_ID` each
  `kthread_run(ioctl_thread, td)` (111, 141, 211) with no tracking and no module reference.
  `ioctl_thread` (53-79) dereferences `vca_dev->hw_ops`, which is plx87xx code using cpu0's `xdev`
  and `plx_contexts`. Remove (332-337) does `complete_all(&cpu_threads_compl)`, which shortens
  `signal_bit`'s wait (`plx_hw.c:982-984`), but it **does not wait for the threads**. The thread
  then still takes `xdev->mmio_lock`, writes GPIO through `xdev->mmio.va` (`plx_hw.c:987-993`),
  and returns into vca_mgr text. Window: 5.2 s for power-button hold, about 0.2 s for reset. The
  systemd timer `vca-thermal.timer` issues `vcactl pwrbtn-long`
  (`/root/src/intel-vca2-dkms/tools/vca-thermal.sh:22,36`), so this can happen without anyone at
  the keyboard.
* M2 (CERTAIN with an open fd): misc `private_data` is `&vca_dev->misc_dev` (85-86). The device is
  freed on plx87xx removal, but the fd survives. fops owner = vca_mgr (299).
* M3 (CERTAIN, race): `VCA_POWER_BUTTON` re-runs `init_completion(&wait_start_compl)` (126) and can
  undo remove's `complete_all` (335).

**vca_mgr_extd** (`vca_mgr_extd/vca_mgr_extd_main.c`) follows the same remove pattern (144-146:
`complete_all` and `misc_deregister`). It spawns no kthreads, so only M2 applies.

---

## 4. Module reference counting: can code be reached after its module is gone?

| Path | Reference taken? | Result |
|---|---|---|
| char/misc fops: vca_csm (`vca_csm_main.c:340,363`), vca_mgr (`vca_mgr_main.c:299`), vca_mgr_extd (`:81` in its file), vop (`vop_vringh.c:1271`), vcablk (`vcablk_bcknd.c:64`) | `.owner = THIS_MODULE`: yes, for **that** module only | The fd keeps the client module loaded, but **not plx87xx** (hw_ops) and **not the device object**. Unbinding or unloading plx87xx with fds open gives UAF (C2, M2, V6, B2). |
| procfs `vca_os_reboot` (`plx_procfs.c:64-69`) | `proc_ops` has no owner; `proc_remove` runs rundown | ops are drained, but the poll waitqueue lives in module memory (§2.3) |
| debugfs (both drivers) | owner set, plus debugfs file-removal draining | safe, apart from the D5 lifetime bug |
| dmaengine channel | `try_module_get` on plx87xx_dma (`dmaengine.c:459`, owner `dmaengine.c:1192`) | rmmod blocked while held; **unbind not blocked** (D4) |
| Bus drivers (vca_csm/mgr/mgr_extd/vop) | `.driver.owner = THIS_MODULE` (e.g. `vca_csm_main.c:412`, `vop_main.c:1012`) | module unload unbinds first. Device release functions live in the bus modules, which plx87xx depends on, so they outlive the devices. A device ref leaked past full unload would call into an unloaded bus module (SUSPECTED, needs a leak) |
| plx87xx IRQ callback lists, which call into vop/vcablk | indirect: vop/vcablk cannot unload before plx87xx (symbol deps) | safe as long as every callback is freed by its owner (the R11 leak is in plx87xx itself) |
| kthreads: first-boot manager (`plx_main.c:1044`), deferred HS (`plx_main.c:495`), vca_mgr ioctl threads, vop `vinit`/`vrd`/`vdm`/`vsd` (`vop_common.c:1312-1320,1370`) | **none** take a module ref. Only the vop worker threads are joined (through completions); the others are not | **module text can be freed under them** (F1, F2, F3) |
| system workqueue items: vcablk `work_ftb`, vop `virtio_bh_work`, vop `hotplug_work` (node only) | flushed on the device path | vcablk flush order wrong (B1); otherwise flushed before the module can go |
| `plx_contexts[][]` global table, used across devices with no lock | no reference counting | removing one endpoint while another endpoint's thread or ioctl uses it gives UAF or NULL deref (R0, R1, U3) |

---

## 5. Prioritised fix list

Ordering: hang and use-after-free on the planned `stop daemon, unload, load` path first, then
robustness, then hygiene. "Test" assumes a console capture (NanoKVM/serial or netconsole), the
daemon stopped, and nodes off unless stated. The general trick: unbind a single NT endpoint through
`/sys/bus/pci/drivers/plx87xx_vca/unbind` before trying a full `rmmod`, and boot the test kernel
with `slub_debug=FZPU` (kmemleak too if it is available).

| # | Where | Defect | Minimal fix | Risk on hardware | Test | Cert. |
|---|---|---|---|---|---|---|
| **F1** | `plx87xx/plx_main.c:1041-1045`, `:854-894` | MV first-boot manager: untracked kthread (UAF on remove or a failed probe). Also **power-cycles every node at every load** | Add `module_param first_boot_mgr` (default 1 to keep behaviour; the reload script passes 0). Store the `task_struct` in xdev. Check `kthread_should_stop()` between presses and inside `plx_wait_good_link` (replace `msleep(1000)` with `msleep_interruptible` + check). `kthread_stop()` at the top of `plx_remove` and in the probe unwind | Stopping mid-sequence can leave a node half-cycled (forced off, never pressed back on). `signal_bit` always releases the GPIO (`plx_hw.c:987-993`), so the button is never left held | (a) load with `first_boot_mgr=0`, nodes off, then confirm nodes stay off (link width 0); (b) load with 1, `rmmod` after 10 s, then expect a clean dmesg and no oops | CERTAIN |
| **F2** | `vca_mgr/vca_mgr_main.c:53-79,111,141,211,332-337` | detached ioctl kthreads outlive the device and module | Add `atomic_t threads` + `wait_queue_head_t` to `vca_mgr_device`. Increment before `kthread_run`, decrement+wake at the end of `ioctl_thread`. In remove: `complete_all`, then `wait_event(threads == 0)` (bounded by the 5.2 s hold), then `misc_deregister`. Take `__module_get(THIS_MODULE)` and use `module_put_and_kthread_exit()` in the thread | remove may block up to about 6 s if a power press is in progress (intended) | Run `vcactl pwrbtn-long 0 N` with the node off, `rmmod vca_mgr` within 1 s, check that remove waits and nothing oopses. Then repeat with plx87xx unbind | CERTAIN |
| **F3** | `vop/vop_common.c:1337-1419` | `vinit` thread not joined when stopping from STARTING; interruptible joins free under live threads | Add `struct completion init_done` completed on every exit of `common_dev_init_task` (both `end:` and `err:`). In `common_dev_stop`, always `wait_for_completion(&init_done)` when `ready_old != 0`. Replace the three `wait_for_completion_interruptible` with `wait_for_completion` (all threads poll `ready` at 100-500 ms granularity, `vop_common.c:185-200`, `vop_kvec_buff.c:154-177`). Fix V3 at the same time | If a worker thread is genuinely wedged (e.g. inside a 5 s `dma_sync_wait` per item), remove now blocks instead of corrupting memory. That is the right trade, but watch the hung-task warnings | Boot a node, let vcactld add the virtio-net device, power the node off hard, stop the daemon (closes the vop fd), `rmmod vop` 1 s later | CERTAIN |
| **F4** | `plx87xx/plx_lbp.c:62-68` | NULL deref of `plx_contexts[..]` while holding `lbp_lock`. An oops leaves the mutex held, and the next `plx_lbp_deinit` hangs remove | `struct plx_device *c = plx_contexts[..]; mutex_lock(..); if (c) c->lbp_resetting = true;` (mirrors `plx_lbp_reset_stop`, 74-75) | none | static review; then the F5 test (reset during unbind) | CERTAIN |
| **F5** | `plx87xx/plx_main.c:1108-1138` | remove order (R1, R5, R10, R11) | New order: (1) stop the first-boot manager (F1); (2) unregister the vca_mgr and vca_mgr_extd devices; (3) unregister csm (stops vop); (4) unregister the blockio backend; (5) `plx_try_deinit_lbp`; (6) write `PLX_LBP_SPAD_E5_READY = E5_NOT_READY`; (7) `plx_set_dp_addr(xdev, 0)` + read-back flush; (8) `plx_free_interrupts` (mask, then `free_irq`, which syncs); (9) remove symlink and debugfs; (10) `plx_remote_exit` (F8), then `plx_free_dma_chan`; (11) clear A-LUT entries + control, then `plx_hw_deinit`; (12) `dma_free_coherent(dp)` *after* the SPAD clear (and only if the node is known down, F11); (13) unmap / disable / destroy. Swap `plx_dp_uninit` internals so the SPAD is cleared before the free (`plx_main.c:128-135`) | Writing E5_NOT_READY to a node BIOS that is mid-LBP may make it restart its handshake loop (§6). Clearing A-LUT entries while a node OS is up can cut its access mid-transfer, but that case is already "live card" territory | Unbind each endpoint separately; the dmesg order should match the list. With a node in BIOS (stretch), check that the BIOS LBP state recovers after reload + `vcactl` handshake | CERTAIN (order); effect on BIOS SUSPECTED |
| **F6** | `plx87xx/plx_main.c:1016-1022`, `:1074-1076` | `plx_contexts` keeps a freed xdev after an LBP init failure | Add `unregister_plx_context(xdev)` on the `dma_remove:` path when `card_type & VCA_PRODUCTION && !link_side`, or move `register_plx_context` after a successful `plx_lbp_init` | none | fault injection: force `plx_lbp_init` to fail with a temporary module param, then load, unload | CERTAIN |
| **F7** | `plx87xx/plx_main.c:1071-1094`; `:558-583` | probe unwind leaks the ALM (every EPROBE_DEFER) and the pci_dev ref | Call `plx_hw_deinit(xdev)` at the top of the `unmap_resources:` label (guard it with a flag set when `plx_hw_init` succeeded). `pci_dev_put(found_dev)` after reading the card id | none | load plx87xx before plx87xx_dma (forces defer), then load plx87xx_dma, unload all; kmemleak clean | CERTAIN |
| **F8** | `plx87xx/plx_remote.c:37-55,194-201` | bounce buffer freed without the lock and with possibly-pending DMA into it | In `plx_remote_exit`: `mutex_lock(&remote_lock)`. If any `plx_remote_dma_copy` ever timed out (record a flag at line 52), **leak** the buffer with a `dev_warn` instead of freeing it, because plx87xx_dma cannot terminate (D1). Set `remote_buf = NULL` under the lock. Callers should also stop issuing DMA reads once a timeout is seen (switch to `remote_mode = PLX_REMOTE_BROKEN` and return -EIO) | leaking 8 KiB per wedged session is harmless; a wedged engine needs a reboot anyway | `remote_read=dma`, boot a node, power it off, trigger a peer read (blockio close), then unload. Expect a warning, not corruption | CERTAIN (race), SUSPECTED (in-flight completion) |
| **F9** | `plx87xx_dma/plx_dma.c:142-168,415-424,747-755` | desc ring freed with the engine possibly still active; affinity hint WARN | Make `plx_dma_disable_chan` return success or failure; on failure or `dma_hang`, skip `plx_dma_free_desc_ring` (leak it, log `dev_crit`). Use `msleep` instead of `mdelay`. Add `irq_set_affinity_hint(pdev->irq, NULL)` before `devm_free_irq` | leak on failure only | Normal unload: no WARN in dmesg. Wedged-engine unload (only after a deliberate hang, already reboot-bound): warning and no corruption | CERTAIN |
| **F10** | `plx87xx_dma/plx_dma.c:853-857`, `plx_debugfs.c:650-688`, `plx_pci.c:124-133` | per-device debugfs never removed; probe error frees a registered device | Add `debugfs_remove_recursive(plx_dma_dev->dbg_dir)` first in `plx_dma_remove`. In the probe error after `plx_dma_probe` succeeded, call `plx_dma_remove()` before `kfree`. Document: never unbind plx87xx_dma via sysfs while plx87xx is loaded (or add `device_release` + refcount; a larger change) | none | `rmmod plx87xx; echo DEV > .../plx87xx_dma/unbind; ls /sys/kernel/debug/plx87xx_dma` shows it empty; rebind works | CERTAIN |
| **F11** | `vca_csm_main.c:315-403`, `vca_mgr_main.c:85-86,332-337`, `vop_vringh.c:1134-1336`, `vcablk_bcknd.c:518-526,933-942`, `plx_procfs.c:46-61` | open fds across device removal give UAF; no ioctl draining | Short term: the script refuses to unload if any node is open (§1.3). Proper fix: per-device `kref` + `dead` flag + `rw_semaphore`. Ioctls take it for read and return -ENODEV if dead; remove takes it for write, sets dead, and drops its ref. `open` does `get_device`, `release` does `put_device`. For procfs, `try_module_get(THIS_MODULE)` in `open` and `module_put` in `release`, so `rmmod plx87xx` fails with EBUSY while vcactld polls | ioctls in flight make remove wait up to their own timeouts (20 s for the agent command, 1 s-scale for LBP) | Keep `/dev/vca_mgr0` open from a test program, unbind plx87xx, then ioctl: expect -ENODEV, no oops. Keep `/proc/vca_os_reboot` open, then `rmmod plx87xx`: expect EBUSY | CERTAIN |
| **F12** | `blockio/vcablk_bcknd/vcablk_bcknd.c:801-814,846-861,933-942` | `flush_work` after the disks are freed; misc deregistered last | In `vcablk_bcknd_unregister_f2b_callback`, `flush_work(&bdev->work_ftb)` right after `free_irq` (outside `bdev->lock`, because the work does not take it). In `vcablk_bcknd_unregister`: `misc_deregister` first, then `set_dev_page(0)`, then clean, then kfree. Take `bdev->lock` around the destroy loop | none | open a disk with the node off, unload; kmemleak and slub_debug clean | CERTAIN |
| **F13** | `vcablk_bcknd_disk.c:149-178,901-933`; `vop/vop_common.c:343-353,416-446` | buffers freed with DMA descriptors possibly outstanding; racy callback NULLing | Before freeing: for each item with `tx`, poll `dma_async_is_tx_complete(chan, tx->cookie)` up to about 1 s. Items still pending are leaked (no unmap, no free) with a warning. Remove the unlocked `tx->callback = NULL` writes, or perform them under the channel's `cleanup_lock` (needs a plx87xx_dma export) | leaking under fault conditions | Requires traffic at teardown: a node running fio over blockio, then a forced node power-off, then an unload attempt (only on a machine where a reboot is acceptable) | SUSPECTED |
| **F14** | `plx87xx/plx_intr.c:259-260,267,345-358` | release stops at the first empty slot; names leak; intx error path leaves the IRQ | `continue` instead of `break`; `kfree(intr_cb->name)`; add `free_irq(pdev->irq, xdev)` on the affinity-hint failure path | none | kmemleak after load/unload | CERTAIN |
| **F15** | `plx87xx/plx_main.c:1158-1161` | init returns 1, so a half-initialised module stays loaded | `ret = -ENOMEM` | none | `touch`-style collision cannot be faked for proc; review only | CERTAIN |
| **F16** | `plx87xx/plx_hw.c:297-311`, `:496` | A-LUT clear at probe is a no-op (stale HW entries) | After `plx_alm_init` succeeds, call `plx_a_lut_clear(xdev, xdev->a_lut_array_base)` under `alm_lock` | none; entries are only host-side translation | dump `alm_state` and the A-LUT registers (`dump_regs_complete`) before and after reload; stale permissions are gone | CERTAIN |
| **F17** | `plx87xx/plx_hw_ops_vca_csm.c:120-134` | `plx_stop` re-arms the blockio IRQ and doorbell during remove | Only re-arm when `force` is true (ioctl path, `vca_csm_main.c:237`); remove passes `false` (401) | none | dmesg during unload shows no `IRQ_BLOCKIO_FTB` registration | CERTAIN |
| F18 | `vca_csm/vca_csm_main.c:320-327` | bogus `cdev` on a minor mismatch | Track `found`; return -ENODEV | none | review | CERTAIN |
| F19 | `vca_csm_main.c:224-237,394-403` | `CSM_START` racing remove leaks a vop device | Set a `dying` flag under `vca_csm_mutex` in remove; `vca_csm_start` returns -ENODEV once it is set | none | review | CERTAIN (race) |
| F20 | `plx87xx/plx_main.c:84,495-516,1027-1033` | non-production deferred-handshake thread and `hs_irq` never cleaned; one global thread for all devices | per-xdev task, `kthread_stop` + `plx_free_irq(hs_irq)` in remove. Not reachable on VCA2 (MV is `VCA_PRODUCTION`, `common/vca_common.h:44-47`) | none | n/a on this card | CERTAIN |

Suggested landing order on hardware: F4, F14, F15, F7, F6 (pure code, no behaviour change); then
F1 (with the parameter); then F2, F3, F12, F9, F10; then F5 (behaviour change, test node-in-BIOS
separately); then F8, F11, F13, F16-F20.

Until F1-F3 land, the safe-ish manual procedure is §1.3, including the 7 s sleep and the fd
checks, with nodes confirmed off for at least 10 s.

---

## 6. What cannot be determined without hardware

1. **What disabling the host-side A-LUT (`plx_main.c:1128`) means for node-initiated traffic, and
   what translation the BAR2/3 window falls back to.** `plx_program_bar23_at` exists
   (`plx_hw.c:831-846`) but is never called. It also matters whether node to host traffic is
   governed by the link-side A-LUT that the host enabled (`plx_lbp.c:456,697`) and never disables.
   This decides whether a running node can still write into host physical memory after unload, and
   therefore whether freeing `dp` and the other DMA buffers is ever safe while a node OS is up. It
   also depends on whether the host IOMMU is on; I could not check that from code.
2. **How the node BIOS LBP reacts to an unloaded host**: SPAD `E5_READY` left at READY, `DPLO/DPHI`
   zeroed, doorbells masked. Also what happens at reload when `plx_lbp_init` writes E5_NOT_READY
   (`plx_lbp.c:120`). Does the BIOS re-enter its waiting state, or need a node reset? This is the
   crux of the "nodes in BIOS" stretch goal.
3. **The electrical meaning of the MV power-button GPIO sequence** (5.2 s hold, then 0.2 s press,
   `plx_main.c:867-877`) for a node that is off, on, or in BIOS. From the code it looks like
   "force off, then power on", but I have not observed it.
4. **Whether the PLX DMA engine's graceful pause completes on an idle engine** (`plx_dma.c:148-160`),
   and whether a stuck engine (completion timeout disabled, `plx_dma.c:338`) can be recovered
   without a PLX or host reset. The project notes say only a host reboot cleared `dma_hang`. Also
   whether `plx_dma_enable_chan`'s IN_PROGRESS check (`plx_dma.c:177-181`) reliably detects a
   leftover hang at reload.
5. **Whether a DMA-engine read or a CPU read through the NT window to a powered-off node fails fast
   or never completes.** CPU reads on compono cost 48 ms each (completion timeout); the engine never
   gets a completion. This decides how long the bounded loops (vop "Node not responding",
   `vcablk_bcknd_wait_ack`, LBP polls) really take with nodes off, and whether any teardown path
   wedges the engine (B4).
6. **How many PLX DMA functions exist versus NT endpoints**, and therefore whether each endpoint
   gets its own channel or later ones defer forever. This matters for the `refcnt` check in the
   script.
7. **Interrupt routing**: whether the plx87xx INTx line is shared with the DMA engine or other
   devices (`IRQF_SHARED`, `plx_intr.c:346`, `plx_dma.c:737`), and whether stale doorbell status
   fires at reload.
8. **Real-world probability of the races** (V1, M1, C1, B1, R1): they need instrumented runs,
   ideally with KASAN/slub_debug and lockdep enabled on the host test kernel.
9. **Whether the earlier hangs were R1/F4 (mutex held after an oops), D3 (5 s busy pauses
   repeated), a wedged DMA engine (D2), or the first-boot manager running at unload (F1).** The
   console log from the next attempt (§1.3 with per-device unbind) should tell them apart.
