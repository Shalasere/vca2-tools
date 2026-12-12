# Prompt: upstream the VCA2 driver work as pull requests

Paste everything below the line into the other model. Give it the file
`engine-reads.bundle` (118 KB, sha256
`12731dc25faa63ca4cd8a1aef56eeae84223ec05df27055c1a11671e9e2daa51`) from
`explorare:/root/src/intel-vca2-dkms/`.

---

You are preparing and opening pull requests against the public GitHub repo
`chainsx/intel-vca2-dkms` (GPL-2.0, default branch `main`) on my behalf, using
my personal GitHub account. The work already exists as a local branch; your
job is to reshape it into reviewable pull requests. You are not writing new
driver features.

## What this is

`intel-vca2-dkms` is Intel's out-of-tree driver stack (version 2.3.26) for the
Intel VCA2 card (VCA1585LMV: three Xeon E3-1585L v5 nodes behind PLX
PEX8749/8717 non-transparent bridges with PLX DMA engines), ported by the
upstream maintainer to current kernels. Everything lives under `modules/vca/`:
`plx87xx` (bridge driver), `plx87xx_dma` (DMA engine), `vop` (virtio
transport), `blockio/vcablk_bcknd` (disk backend), `vca_mgr`, `vca_mgr_extd`,
`vca_csm` (management).

I got the card working in a consumer PC (ASRock Z370M-ITX/ac, Debian 13,
kernel 6.12.121) where it did not work with the stock driver, and then made
the driver safer to unload and reload. All of it was tested on that one
machine with one card.

## Getting the code

The branch is not on GitHub. It is in the bundle, 35 commits on top of
upstream commit `edb3e5159dc3e27d76665a889eebd0effa01f2b9` ("add support for
Linux 7.0"):

```bash
git clone https://github.com/chainsx/intel-vca2-dkms.git
```

```bash
cd intel-vca2-dkms && git fetch /path/to/engine-reads.bundle engine-reads:engine-reads
```

First check whether upstream `main` has moved past `edb3e51`. If it has,
rebase onto the new tip and resolve conflicts before anything else, and tell
me what conflicted.

Read these on the branch before you plan anything: `REWRITE_PLAN.md` (the last
section, "Status and close-out", lists what was tested and what is known to be
left), `docs/TEARDOWN_AUDIT.md`, `docs/TEARDOWN_CHANGES.md`, `NODE_DKMS.md`.

## Before you open anything: ask me

Stop and get my answers to these first. Do not guess.

1. **Author identity.** Every commit is authored with my work email and
   carries a `Co-Authored-By: Claude ...` trailer. Ask which name and email I
   want on public commits, and whether to keep or drop the AI trailers, then
   rewrite the commits accordingly.
2. **Contact with the maintainer.** I have had no contact with them. The repo
   has no forks and has never received a pull request, so there is no known
   contribution process. Ask whether I want to open an issue first describing
   the work and asking how they would like it delivered, or go straight to
   pull requests.
3. **How many PRs to open at once.** My suggestion is to open the first one
   alone and wait for a response before sending the rest.

Show me each PR's title, description and commit list and get my go-ahead
before you push to my fork or open it. Never push to `chainsx` directly.

## Proposed split

One 35-commit PR would not be reviewable. Split into these, in this order.
Each must build on its own on top of the ones before it. Squash and reorder
freely; the commit list at the end shows where each piece comes from.

**PR 0 (send this first, on its own): keep the host out of requester ID
table entry 0.** This is the root cause of the card not working on my board,
found on 2026-12-09 after the rest of this prompt was written; read the
"CPU read root cause" section at the end of `REWRITE_PLAN.md`. Intel's EEPROM
enables entry 0 of the NT virtual-side requester ID table for 00:00, ahead of
the entries the driver writes at 16 and 17. A CPU request that matches entry 0
reaches the node with the NT link endpoint's own address as requester, and
the completion is dropped: writes arrive, reads time out (48 ms) and return
all ones. The fix (`plx_rid_lut_fix_slot0()` in `plx_hw.c`, called from
`plx_program_rid_lut()`) disables entry 0 when it duplicates a driver entry;
parameter `rid_lut_skip_slot0`, default on. Source: 0bcdfa9.
On the branch the fix is also called from `plx_remote.c`, which only exists
after PR 1. For PR 0 on top of upstream, call it from the places where the
stock driver reads peer memory after a node powers up, or at least after the
node link comes up, because the switch re-applies its EEPROM records at node
power-up and reset and sets entry 0 again. Ask me before choosing the hook;
this part is new code and must be said to be build-tested only unless I run
it. It is a small, self-contained bug fix and the most likely to be accepted.

**PR 1: read peer memory through the DMA engine when CPU reads fail.**
With PR 0 this is no longer needed to make my board work. Offer it as an
option: on my board the engine path is faster for the block rings (about 475
against 260 MB/s) and it is a fallback for hosts with other read problems.
Before PR 0, CPU writes through the bridge window reached node memory and
the DMA engine read it correctly, but CPU reads never completed. The fix
here is an access layer in `plx87xx`
(`plx_remote.c`, `plx_remote_read()`), which self-tests once per node and uses
plain CPU reads when they work, otherwise the DMA engine through a bounce
buffer. Module parameter `remote_read=auto|cpu|dma`, default `auto`. Block
backend and VOP call it through two new hw_ops (`read_remote`, `cpu_read_ok`).
On a host where CPU reads work the behaviour is unchanged; I verified that
`remote_read=cpu` on my board fails exactly as the stock driver does.
Include the DMA safety follow-up (bounce buffer quarantined after a failed
copy, aperture range check, fail fast when the engine is hung) and the VOP
debugfs fix (reading `vdev_info` dumped remote rings by CPU read and hung the
host for minutes).
Sources: 399dad2, 38b6d0c, 223e798, d370754, 9b70541, and the parts of
d1ee878 that touch `modules/`.

**PR 2: block backend fixes.**
Batched request-ring reads, backing-file I/O errors reported to the node
instead of dropped, a completion backlog instead of dropping completions when
the ring is full, `send_resp_lock` turned into a mutex (the old code slept
under a spinlock). Disk read went from about 240 to about 740 MB/s on my
setup. Source: 5ec3ba7. It depends on PR 1's `read_remote`.

**PR 3: `boot_power_on` parameter.**
Loading `plx87xx` presses every node's power button. `boot_power_on=0` skips
that. Default keeps the existing behaviour. Small and self-contained:
9eda56e, plus e87ad1e and 3e17eed (fixes to the same thread).

**PR 4: unload and reload without a host reboot.**
Probe-unwind and remove fixes so the modules can be removed and reinserted:
bd9ab75, 1b94825, 980adb5, e0799a7, 4a61192, 1cc02b8, 49f2d82, a7c599c,
fa867aa. Plus the DMA engine function-level reset at probe (0b6c531, 0ce4f42,
723d232). These three must be squashed into one commit: the first version of
the reset wiped the engine's EEPROM tuning registers and cut disk read speed
by a third; 723d232 saves and restores them. Nobody should be able to check
out the broken intermediate state.

**Leave out of the PRs unless the maintainer asks:** everything under
`tools/` (smoke test, thermal guard, reload script, node image builder,
systemd units) and `REWRITE_PLAN.md`. They have my machine's paths, user name
and addresses baked in. `docs/TEARDOWN_AUDIT.md` is useful as reference
material; offer it in the PR 4 description, do not include it by default.
If the maintainer wants the tools, generalise the paths first.

## Scrub before publishing

Search every commit message and file you intend to publish and remove: my
work email, the host names `compono` and `explorare`, the user name
`shalasere`, `/home/...` paths, and LAN addresses (`10.0.0.x`). The
`172.31.x.x` node addresses are the Intel stack's own defaults and are fine.
Nothing from `tools/` or the plan documents should leak into the driver PRs.

## Be honest in the PR descriptions

State plainly, in each description:

- Tested on one host (ASRock Z370M-ITX/ac, i5-8600K, Debian 13, 6.12.121) and
  one card. Host modules also build against 6.19. Not tested on a board where
  CPU reads work, other than by forcing `remote_read=cpu`.
- The cause of the lost CPU read completions is the requester ID table
  entry 0 described under PR 0. Measured with a node in BIOS: host entry in
  slot 0 gives all ones after 48 ms; the same entry in slot 1 or 2 gives
  correct data at once. That the bridge treats the completion as its own is
  my reading of the PEX 8749 data book (section 16.2) plus those results. I
  have not tested a host whose CPU requests carry a different requester ID.
- Known gaps: a `vca_csm` ioctl-versus-remove race remains; `plx_card_reset`
  uses a sibling node pointer without a reference; reloading while a node OS
  is running is not supported and was not tried; the completion backlog was
  unit-tested but never forced on hardware.
- The teardown work was produced with AI assistance and reviewed by a second
  pass; say so if I choose to keep that visible.

Do not claim more than this. If you rebase onto a newer upstream, say that
the rebased result was build-tested only, unless I re-run it on the card.

## Build check

There is no card where you are, so build-test only. For each PR branch, on top
of its predecessors, the host modules must build with zero errors and no new
warnings. The DKMS make line is in `dkms.conf` on the branch:

```bash
make VCA_CARD_ARCH=l1om KERNEL_VERSION=$(uname -r) KERNEL_SRC=/lib/modules/$(uname -r)/build KERNWARNFLAGS= modules
```

Run it from the `modules/` directory against whatever kernel headers you have
(6.12 or newer). `NODE_DKMS.md` explains the node-role build; build that too
if you can. Clean build artifacts before committing.

## What done looks like

- A fork of `chainsx/intel-vca2-dkms` under my account with one branch per PR.
- Each PR opened only after I approved its text, with a description covering:
  the problem, what changed, how it was tested, what was not tested.
- A short report back to me: PR links, anything you changed from the split
  above and why, any rebase conflicts, and build results per branch.

If anything here is unclear, or the maintainer responds with requests, bring
it to me rather than deciding yourself.

## Commit list on the branch (oldest first)

```
399dad2 plx87xx: read peer memory through the DMA engine when CPU reads fail
38b6d0c vcablk_bcknd: read the request/completion rings through read_remote
223e798 vop, plx87xx: stop the remaining CPU reads of peer memory
d1ee878 Stage 0: build on 6.19, guard vop debugfs, smoke test and thermal guard
d370754 vop debugfs: do not dump peer rings where the CPU cannot read them
9b70541 plx87xx, blockio, vop: DMA safety for peer reads
5ec3ba7 vcablk_bcknd: batch request-ring reads, report I/O errors, keep completions
779d510 Merge stage 2a (DMA safety) and stage 3 (block backend fixes)
aaf633a Stage 1: Debian 13 node image builder; teardown audit
9eda56e plx87xx: add boot_power_on parameter to skip the first-boot power cycle
bd9ab75 plx87xx: fix probe-unwind leaks and teardown NULL deref
1b94825 plx87xx: host remove mirrors probe; stop first-boot manager
980adb5 vca_mgr: track power/reset ioctl threads and wait for them in remove
e0799a7 vop: join the vinit thread and its workers in common_dev_stop
4a61192 vcablk_bckend: flush the ftb work before closing the dev page
1cc02b8 plx87xx_dma: keep the ring of an engine that did not stop
49f2d82 vca: open device files pin plx87xx; csm/mgr refuse work after remove
b9f5f7f tools: add vca-reload.sh
a8ca681 docs: TEARDOWN_CHANGES.md
d4d38bd vca-smoke: recognise off nodes when loaded with boot_power_on=0
0b6c531 plx87xx_dma: function-level reset the engine at probe
b89903f tools: per-node systemd units
f21e512 build-node-image: i915.enable_guc=2 on the node cmdline
fe4a1d9 Merge branch 'node-image-2' into engine-reads
a7c599c plx87xx: light, bounded .shutdown on the host side
e87ad1e plx87xx: first-boot manager re-checks for stop after the 500 ms pause
3e17eed plx87xx: take the first-boot manager task with xchg()
fa867aa vca_mgr_extd: refuse ioctls after remove
0ce4f42 plx87xx_dma: probe_reset off on the node build; fail probe if the reset failed
af7cc37 docs: TEARDOWN_CHANGES.md: review fixes section
723d232 plx87xx_dma: keep the engine's tuning registers across the probe reset
6eec908 tools: vcactld.service and a settle step for nodes after a host boot
7278465 docs: close-out status, stage 6 gate, hardware test results
a6e242b tools: Debian 13 node image is the default in the node config examples
0bcdfa9 plx87xx: keep the host out of requester ID table entry 0
```
