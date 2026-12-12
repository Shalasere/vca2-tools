#!/usr/bin/env python3
"""eepdecode.py - decode / verify / diff PLX PEX87xx EEPROM images (stdlib only).

Accepts either
  * a raw PLX image (what eepdump writes, and what the driver's
    plx_update_eeprom() burns):
        u8  signature (0x5A)   u8 flags   u16 config_size (bytes, multiple of 6)
        config_size/6 records of { u16 reg_addr, u32 value }   (little endian)
        u32 CRC  (PLX algorithm, plx_hw.c eeprom_check_crc, over bytes [2, len-4))
  * an Intel vcactrl update container (vca_eeprom_update.{h,cpp}):
        GUID{A924C9B6-B1D0-4C4A-8215-314539495ED4} (16 raw bytes)
        u32 file_format_version, u32 file_version, u32 n_entries
        n_entries x {card_gen, fab_bitmap, first_off, first_size, second_off, second_size}
        ...embedded raw images...
        u32 CRC-32 (boost::crc_32_type == zlib.crc32) over everything before it
    Each embedded image is decoded ("first" = PEX8749/8733 switch via the
    vca_mgr device, "second" = PEX8717/8713 switch via vca_mgr_extd).

reg_addr decoding (inferred from the reference images, see README):
    bits [9:0]  = register DWORD index  -> byte offset = idx*4
    bits [15:10]= port select

usage:
    eepdecode.py IMAGE [IMAGE...]         decode + verify
    eepdecode.py -q IMAGE [IMAGE...]      summary only
    eepdecode.py --diff A B               diff (if a container, the image
                                          selector A[:first|second|N] picks one)
"""
import struct
import sys
import zlib

GUID = bytes([0xa9, 0x24, 0xc9, 0xb6, 0xb1, 0xd0, 0x4c, 0x4a,
              0x82, 0x15, 0x31, 0x45, 0x39, 0x49, 0x5e, 0xd4])
PLX_SIG = 0x5A
XOR = 0xDB710641

# Known (switch1, switch2) CRC pairs from vca_eeprom_update.h (VCA2 releases)
KNOWN = [
    (0x6796f2a7, 0x0bfca75b, "1.23"), (0xA172AB39, 0x1EF8459C, "1.25"),
    (0xa407d63e, 0x78d7d1f2, "2.1"), (0xD3D967CB, 0xCEAEE1C3, "2.2"),
    (0x5D7DF7F5, 0xCEAEE1C3, "2.3"), (0x17F654AD, 0xCEAEE1C3, "2.4"),
    (0xB0E8290F, 0x10499C8D, "2.5/2.6"), (0xFFC3AFE9, 0x10B4B784, "2.7"),
    (0x70747760, 0xE3CD6EA0, "2.8"), (0x195555DB, 0x2A40E70B, "2.9"),
    (0xC5A6EDD0, 0x29370C31, "2.10"), (0xD726E8AF, 0x996EC62B, "2.11"),
    (0x0BD550A4, 0x9A192D11, "2.12"),
]

# Port-select names. 0x00-0x17: ordinary switch ports. The rest is inferred
# from which Vendor/Device IDs the images program there (see README).
def port_name(p):
    if p < 0x18:
        return "port%-2d" % p
    names = {
        0x28: "DMA0", 0x29: "DMA1", 0x2A: "DMA2", 0x2B: "DMA3",
        0x38: "NT0-node", 0x39: "NT0-host", 0x3A: "NT1-node", 0x3B: "NT1-host",
    }
    return names.get(p, "sel0x%02x" % p)

REGNAMES = {
    0x000: "VendorID/DeviceID", 0x004: "Command/Status", 0x008: "ClassCode/Rev",
    0x00C: "CacheLine/Lat/Hdr/BIST", 0x010: "BAR0", 0x014: "BAR1", 0x018: "BAR2",
    0x01C: "BAR3", 0x020: "BAR4", 0x024: "BAR5", 0x02C: "SubsysVendor/SubsysID",
    0x03C: "IntLine/IntPin",
}


def plx_crc(d):
    """eeprom_check_crc() (plx_hw.c:1513) bit-for-bit."""
    crc = 0xFFFFFFFF
    end = len(d) - 4
    off = 2
    while off < end:
        if end - off == 2:
            nv = struct.unpack_from("<H", d, off)[0]
        else:
            nv = struct.unpack_from("<I", d, off)[0]
        for i in range(32):
            x = (crc ^ (nv << i)) & 0x80000000
            crc = ((crc << 1) & 0xFFFFFFFF) ^ (XOR if x else 0)
        off += 4
    return crc


class Image:
    def __init__(self, data, label):
        self.data = data
        self.label = label
        self.problems = []
        if len(data) < 8:
            raise ValueError("%s: too short for a PLX image (%d bytes)" % (label, len(data)))
        self.sig, self.flags, self.csize = struct.unpack_from("<BBH", data, 0)
        if self.sig != PLX_SIG:
            self.problems.append("signature 0x%02x != 0x5A" % self.sig)
        if self.csize % 6:
            self.problems.append("config_size %d not a multiple of 6" % self.csize)
        exp = 4 + self.csize + 4
        if len(data) != exp:
            self.problems.append("length %d != 4+config_size+4 = %d" % (len(data), exp))
            data = data[:exp] if len(data) > exp else data
        self.img = data
        n = min(self.csize, len(data) - 8) // 6
        self.records = []
        for k in range(n):
            a, v = struct.unpack_from("<HI", data, 4 + 6 * k)
            self.records.append((a >> 10, (a & 0x3FF) * 4, v, a))
        self.crc_stored = struct.unpack_from("<I", data, len(data) - 4)[0]
        self.crc_calc = plx_crc(data)
        if self.crc_calc != self.crc_stored:
            self.problems.append("CRC mismatch")

    def ok(self):
        return not self.problems

    def summary(self):
        ports = sorted({r[0] for r in self.records})
        s = ["%s: %d bytes sig=0x%02x flags=0x%02x config_size=%d records=%d "
             "CRC stored=0x%08x calc=0x%08x %s" % (
                 self.label, len(self.img), self.sig, self.flags, self.csize,
                 len(self.records), self.crc_stored, self.crc_calc,
                 "OK" if self.crc_calc == self.crc_stored else "BAD")]
        if ports:
            s.append("  port selects: " + ", ".join(
                "0x%02x(%s)" % (p, port_name(p).strip()) for p in ports))
        for key, val in self.ids():
            s.append("  %s" % val)
        for p in self.problems:
            s.append("  PROBLEM: " + p)
        return "\n".join(s)

    def ids(self):
        out = []
        for p, off, v, _ in self.records:
            if off == 0x000:
                out.append((p, "ID      %-9s %04x:%04x" % (port_name(p), v & 0xFFFF, v >> 16)))
            elif off == 0x02C:
                out.append((p, "SubsysID %-9s %04x:%04x" % (port_name(p), v & 0xFFFF, v >> 16)))
        return out

    def listing(self):
        lines = []
        for i, (p, off, v, a) in enumerate(self.records):
            lines.append("  [%3d] addr=0x%04x  %-9s +0x%03x  = 0x%08x  %s" % (
                i, a, port_name(p), off, v, REGNAMES.get(off, "")))
        return "\n".join(lines)


def load(path):
    """Return list of (name, Image) plus container notes."""
    data = open(path, "rb").read()
    notes = []
    if data[:16] == GUID:
        fmt, ver, n = struct.unpack_from("<III", data, 16)
        crc_file = struct.unpack_from("<I", data, len(data) - 4)[0]
        crc_calc = zlib.crc32(data[:-4]) & 0xFFFFFFFF
        notes.append("%s: vcactrl container format=%d.%d file_version=%d.%d entries=%d "
                     "file CRC32 stored=0x%08x calc=0x%08x %s" % (
                         path, fmt & 0xFFFF, fmt >> 16, ver & 0xFFFF, ver >> 16, n,
                         crc_file, crc_calc, "OK" if crc_file == crc_calc else "BAD"))
        if n > 1024:
            raise ValueError("too many entries")
        imgs = []
        for e in range(n):
            gen, fab, o1, s1, o2, s2 = struct.unpack_from("<6I", data, 28 + 24 * e)
            notes.append("  entry %d: card_gen=0x%x fab_bitmap=0x%08x first=@0x%x+%d "
                         "second=@0x%x+%d%s" % (e, gen, fab, o1, s1, o2, s2,
                                               "  (second == first!)" if (o1, s1) == (o2, s2) else ""))
            a = Image(data[o1:o1 + s1], "%s[%d].first" % (path, e))
            b = Image(data[o2:o2 + s2], "%s[%d].second" % (path, e))
            imgs += [("%d.first" % e, a), ("%d.second" % e, b)]
            k = [x[2] for x in KNOWN if x[0] == a.crc_stored and x[1] == b.crc_stored]
            notes.append("  entry %d CRC pair (0x%08x, 0x%08x): %s" % (
                e, a.crc_stored, b.crc_stored,
                "known VCA2 release " + k[0] if k else "not in vcactrl known_eeproms[]"))
        return imgs, notes
    img = Image(data, path)
    k1 = [x[2] for x in KNOWN if x[0] == img.crc_stored]
    k2 = [x[2] for x in KNOWN if x[1] == img.crc_stored]
    if k1:
        notes.append("  CRC matches known VCA2 switch-1 (8749) image of release " + "/".join(k1))
    if k2:
        notes.append("  CRC matches known VCA2 switch-2 (8717) image of release " + "/".join(k2))
    return [("raw", img)], notes


def pick(spec):
    path, _, sel = spec.partition("::") if "::" in spec else (spec, "", "")
    imgs, _ = load(path)
    if len(imgs) == 1:
        return imgs[0][1]
    sel = sel or "0.first"
    if sel in ("first", "second"):
        sel = "0." + sel
    for name, im in imgs:
        if name == sel:
            return im
    raise SystemExit("selector %r not found in %s (have %s)" % (
        sel, path, ", ".join(n for n, _ in imgs)))


def diff(a, b):
    print("A: " + a.summary().splitlines()[0])
    print("B: " + b.summary().splitlines()[0])
    if a.img == b.img:
        print("images are byte-identical")
        return 0
    if (a.sig, a.flags) != (b.sig, b.flags):
        print("header: A sig/flags 0x%02x/0x%02x  B 0x%02x/0x%02x" % (a.sig, a.flags, b.sig, b.flags))

    def keyed(im):
        d = {}
        for p, off, v, _ in im.records:
            d.setdefault((p, off), []).append(v)
        return d
    ka, kb = keyed(a), keyed(b)
    nchg = 0
    for key in sorted(set(ka) | set(kb)):
        va, vb = ka.get(key, []), kb.get(key, [])
        if va == vb:
            continue
        nchg += 1
        p, off = key
        name = "%-9s +0x%03x %s" % (port_name(p), off, REGNAMES.get(off, ""))
        fa = " ".join("0x%08x" % v for v in va) or "-"
        fb = " ".join("0x%08x" % v for v in vb) or "-"
        tag = "only A" if not vb else "only B" if not va else "changed"
        print("  %-8s %-40s A: %s   B: %s" % (tag, name, fa, fb))
    same_set = sorted(ka.items()) == sorted(kb.items())
    print("%d register(s) differ%s" % (nchg, "; same records, different ORDER" if nchg == 0 and same_set else ""))
    return 1


def main(argv):
    if len(argv) >= 1 and argv[0] == "--diff":
        if len(argv) != 3:
            raise SystemExit(__doc__)
        return diff(pick(argv[1]), pick(argv[2]))
    quiet = False
    if argv and argv[0] == "-q":
        quiet, argv = True, argv[1:]
    if not argv:
        raise SystemExit(__doc__)
    rc = 0
    for path in argv:
        imgs, notes = load(path)
        for n in notes:
            print(n)
        for name, im in imgs:
            print(im.summary())
            if not quiet:
                print(im.listing())
            if not im.ok():
                rc = 1
        print()
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
