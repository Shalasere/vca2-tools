# vca-debug: one-off debug tools for the VCA2 card

Built against the running kernel with
`make -C /lib/modules/$(uname -r)/build M=$PWD modules`. All need root.
Power nodes off afterwards; a node left in BIOS runs hot.

| Tool | What it does | Notes |
|---|---|---|
| `eepdump/` | Read-only dump and decoder for the two switch EEPROMs | See its README. The endpoint must be unbound from `plx87xx_vca` first. Dumps are in `eepdump/dumps/` (stock Intel release 2.11 images). |
| `nt_poke/` | Read or write one 32-bit register in BAR0 of a card endpoint | `insmod nt_poke.ko bdf=0x0300 off=0x3ed94 [val=... wr=1]`, then `rmmod`. Result in `dmesg`. |
| `dmapeek/` | CPU read/write of node memory through the bridge | Always pass `no_dma=1`: its engine self-check times out against the current driver and leaves the engine stuck until `vca-reload.sh`. |
| `ridscan/` | Old requester ID table scan | Superseded by the entry-0 finding (not re-checked which slots it wrote). |
| `nodedump/`, `vca2-ref/` | Earlier memory dump helper and reference code | |

## Useful register offsets (BAR0 of 03:00.0 / 08:00.0; node 1 on 05:00.0 uses 0x3c000 / 0x3d000)

- `0x3e000 + reg`: NT virtual (host-facing) side. `0x3f000 + reg`: NT link (node-facing) side.
- `0x3ed94`: requester ID table entries 0 and 1 (16 bits each: bus [15:8], device [7:3], enable bit 0). The EEPROM sets entry 0 = 00:00, which breaks CPU reads; the driver now disables it.
- `0x3edb4`, `0x3edb8`: entries 16/17 (root complex, root port) and 18 (DMA engine), written by the driver.
- `0x3f070`: link-side Device Control / Status. `0x3ffb8` / `0x3ffc4`: link-side uncorrectable / correctable error status.

## How the CPU read fault was found (2026-12-09)

Full write-up: "CPU read root cause" at the end of
`../intel-vca2-dkms/REWRITE_PLAN.md`. Test used, with node 0 in BIOS
(`vcactl pwrbtn-short 0 0`, wait for `bios_up`):

    insmod dmapeek/dmapeek.ko ntb_bdf=0x0300 dma_bdf=0x0102 node_pa=0x0 len=64 cpu_read=1 no_dma=1; rmmod dmapeek

`ffffffff` after 48 ms means the read was lost; `f000eef3` at once is the
node's real memory. With a node OS running, the node's IOMMU blocks reads of
unmapped addresses such as 0, so test in BIOS state.

Ruled out along the way: EEPROM corruption (CRC matches Intel's image) and
the MaxPayload mismatch (root port 128, card 512, node side 256; no effect).
Reference: PEX 8749 data book v1.2, sections 16.2 and 17.13.2.
