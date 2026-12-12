# eepdump: read-only PLX EEPROM dump for the VCA2 card

Status: built and dry-run only. No real dump has been run yet. Review `eepdump.c` before running it as root.

## Build

    gcc -O2 -Wall -o eepdump eepdump.c

## Which BDF reaches which EEPROM

| BDF | ID | Behind switch | EEPROM reached via BAR0+0x260 | Driver path |
|---|---|---|---|---|
| 0000:03:00.0 | 8086:2954 (NODE0) | PEX 8749 (01:00.0) | switch 1 "first/primary" EEPROM | `vca_mgr` (cpu id 0, plx_main.c:351-356) -> `_plx_update_eeprom`, plx_hw_ops_vca_mgr.c:122 |
| 0000:05:00.0 | 8086:2955 (NODE1) | PEX 8749 (same chip) | the same switch-1 EEPROM as 03:00.0 (expected, not verified) | no EEPROM ops registered (cpu id 1) |
| 0000:08:00.0 | 8086:2956 (NODE2) | PEX 8717 (06:00.0 / 07:01.0) | switch 2 "secondary" EEPROM | `vca_mgr_extd` (cpu id 2, plx_main.c:357-363) -> `plx_update_secondary_eeprom`, plx_hw_ops_vca_mgr_extd.c:31 |

The driver comments say 8733/8713, but lspci shows PEX 8749 and PEX 8717 on this card. vcactrl's table header says "8749/8733, 8717/8713".

## Commands for this card (as root, after review)

    ./eepdump --dry-run 0000:03:00.0          # prints the plan; touches nothing
    ./eepdump 0000:03:00.0 --out vca2_sw1_8749.bin
    ./eepdump 0000:08:00.0 --out vca2_sw2_8717.bin
    ./eepdump 0000:05:00.0 --out vca2_sw1_via05.bin   # optional: should equal sw1
    sha256sum *.bin
    python3 eepdecode.py vca2_sw1_8749.bin vca2_sw2_8717.bin
    python3 eepdecode.py --diff vca2_sw1_8749.bin vca2_sw1_via05.bin

`eepdump` reads the image twice by default and compares the two reads (`--passes N`, 1-4). It won't overwrite an existing output file. If `mmap` fails while `plx87xx_vca` is bound, it says so and exits; it never unbinds anything. If the CRC in the dumped image matches an entry in vcactrl's `known_eeproms[]`, `eepdecode.py` prints the VCA2 release name.

## Decoder

    python3 eepdecode.py [-q] IMAGE...        # raw PLX image or vcactrl container
    python3 eepdecode.py --diff A B           # container image: PATH::first / PATH::second

Record address: bits [15:10] are the port select and bits [9:0] are the dword index (byte offset = index*4). The names of the non-port selects are inferred from the IDs the images program: 0x28-0x2B = DMA functions (2952), 0x39/0x3B = NT0/NT1 host-facing (2954/2955), 0x38/0x3A = NT0/NT1 node-facing (2958/2959/295a).

## Uncertain

- **Opcodes.** Opcode values 3 (READ) and 5 (READ_STATUS) come from the driver. I could not check them against a PLX data book.
- **Write-back of other fields.** Writing 0x260 writes back all other fields as they were read, exactly as the driver does. If bit 19 (CRC error) is write-1-to-clear, it may be cleared. Before/after values are printed.
- **Deviation from the driver.** On a retry inside `eeprom_wait_for_access_ready`, the driver writes back the raw re-read value, including whatever command bits it holds. `eepdump` re-forces opcode 5 instead.
- **Register 0x26C.** The driver clears bits [1:0] of 0x26C before writing. `eepdump` never writes 0x26C. If those bits are non-zero, it stops.
- **Shared register.** I assume 0x260 at BAR0 of any NT endpoint on a switch reaches that switch's single EEPROM controller.
- **Length.** Only `4 + config_size + 4` bytes are read. Data past the CRC, if any, is not dumped.
- **Address window.** Only 13 address bits are used (the upper bit is forced to 0, as in the driver), so at most 32 KB is reachable.
- **Reference images.** They are VCAC-A/VCAC-R images (subsystem 1006/1009), not VCA2 (1004). Their CRCs are not in vcactrl's VCA2 `known_eeproms[]`. The "second" image is an empty 8-byte stub in v1.3. In the v1.5.1 DMA-disabled container, "second" points at the same bytes as "first".
- **Concurrency.** Don't run this at the same time as `vcactrl update-eeprom`. The driver's mutex does not protect against userspace mmap access.
