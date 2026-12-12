# vca2-tools

Debug tools, notes and build logs from bringing up an Intel VCA2 (VCA1585LMV) card on a modern Debian host.
The driver itself lives in `intel-vca2-dkms` (branch `engine-reads`); the local VCAC-SW forward-port is in `VCAC-SW-port`.

- `vca-debug/` – kernel test modules and tools (dmapeek, nodedump, nt_poke, ridscan, eepdump)
- `SESSION_NOTES.md` – running engineering notes
- `UPSTREAM_PR_PROMPT.md` – prompt for preparing an upstream PR
- `node-image-notes/` – Debian node image teardown audit, build logs, Intel reference listings

Left out on purpose: node disk images, Intel reference images and vendor tools (AMISCE, BIOSControl).
