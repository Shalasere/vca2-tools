/*
 * eepdump.c - READ-ONLY dump of a PLX PEX87xx configuration EEPROM through
 *             the switch register window exposed in BAR0 of a PLX NT
 *             endpoint (Intel VCA2 card, plx87xx_vca driver).
 *
 * Build:  gcc -O2 -Wall -o eepdump eepdump.c
 * Usage:  eepdump [--dry-run] [--out FILE] [--passes N] [--length BYTES]
 *                 [--any-device] <BDF>
 *
 * Register layout, opcode values and the wait logic are copied from the
 * Intel driver: intel-vca2-dkms/modules/vca/plx87xx/plx_hw.h:160-215 and
 * plx_hw.c:1313-1413 (eeprom_wait_for_cmd_complete, eeprom_send_cmd,
 * eeprom_wait_for_access_ready, eeprom_read32) and plx_hw.c:1513-1553 (CRC).
 *
 * ------------------------------------------------------------------------
 * HOW "READ-ONLY" IS GUARANTEED
 *
 *  1. There is exactly ONE store to device memory in this file: the line
 *     marked "THE ONLY MMIO STORE" inside eep_issue(). The writable alias
 *     g_bar is dereferenced only there (grep "g_bar\[" -> one hit); all
 *     reads go through the const-qualified alias g_bar_ro via rd(), so the
 *     compiler rejects any accidental store through it.
 *  2. eep_issue() only writes to offset 0x260 (PLX_EEP_STATUS_CONTROL). The
 *     data buffer (0x264), the 3rd-address-byte register (0x26C) and the
 *     CRC register (0x270) are only ever READ. (The driver writes 0x26C
 *     in plx_update_eeprom; this tool refuses to run instead.)
 *  3. eep_issue() takes an enum eep_op with exactly two members. It maps
 *     them to the hard-coded opcodes 3 (READ) and 5 (READ_STATUS) through a
 *     switch with no default value path; anything else calls abort().
 *     It then clears bits [15:13] and inserts that opcode itself, so
 *     whatever the caller left in the command field is discarded.
 *  4. Immediately before the store, the composed value is re-checked:
 *     if bits [15:13] are not 3 or 5, abort() is called and nothing is
 *     written.
 *  5. The opcodes WRITE (2), WRITE_ENABLE (6), WRITE_STATUS and
 *     WRITE_DISABLE are not defined anywhere in this file.
 *  6. --dry-run never opens or maps resource0 at all.
 *
 * Side effects that DO remain (same as the driver's own read path):
 *  - Writing 0x260 to issue READ/READ_STATUS writes back every other
 *    field of the register as it was read (address width, override, etc.),
 *    exactly like eeprom_read32()/eeprom_wait_for_access_ready(). If a bit
 *    in that register is write-1-to-clear (bit 19 "CRC error" might be),
 *    writing back a 1 could clear it. The tool reports the before/after
 *    register values so this can be seen.
 *  - eep_blk_addr (bits 12:0) is left pointing at the last dword read.
 * ------------------------------------------------------------------------
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- from plx_hw.h:182-215 ------------------------------------------ */
#define PLX_EEP_STATUS_CONTROL   0x260
#define PLX_EEP_BUFFER           0x264
#define PLX_EEP_ADDRESS_BYTE     0x26C
#define PLX_EEP_CRC              0x270

#define PLX_EEP_CMD_READ         3   /* plx_hw.h PLX_EEP_CMD_READ        */
#define PLX_EEP_CMD_READ_STATUS  5   /* plx_hw.h PLX_EEP_CMD_READ_STATUS */

#define PLX_EEP_START_CRC_OFFSET     2
#define PLX_EEP_HEADER_LENGTH_BYTE   4
#define PLX_EEP_CRC_LENGTH_BYTE      4
#define PLX_EEP_CONFIG_ALIGN_BYTE    6
#define PLX_EEP_WAIT_US              50
#define PLX_EEP_WAIT_TRIES           1000
#define PLX_EEP_VALIDATION_HEADER    0x5A
#define PLX_EEP_CONST_CRC_XOR_VALUE  0xDB710641u

/* struct plx_eep_status_register bit fields (plx_hw.h:160-180) */
#define F_BLK_ADDR_SHIFT   0
#define F_BLK_ADDR_MASK    0x00001FFFu   /* 12:0  */
#define F_CMD_SHIFT        13
#define F_CMD_MASK         0x0000E000u   /* 15:13 */
#define F_PRSNT_SHIFT      16
#define F_PRSNT_MASK       0x00030000u   /* 17:16 */
#define F_CMD_STATUS       0x00040000u   /* 18    */
#define F_CRC_ERR          0x00080000u   /* 19    */
#define F_BLK_ADDR_UPPER   0x00100000u   /* 20    */
#define F_ADDR_W_OVERRIDE  0x00200000u   /* 21    */
#define F_ADDR_W_SHIFT     22
#define F_ADDR_W_MASK      0x00C00000u   /* 23:22 */
#define F_READY            0x01000000u   /* 24    */
#define F_WRITE_EN         0x02000000u   /* 25    */
#define F_WBP_SHIFT        26
#define F_WBP_MASK         0x0C000000u   /* 27:26 */
#define F_WSTATUS_SHIFT    28
#define F_WSTATUS_MASK     0x70000000u   /* 30:28 */
#define F_WP_EN            0x80000000u   /* 31    */

#define PRSNT_NOT_PRESENT  0
#define PRSNT_SIG_OK       1
#define PRSNT_SIG_FAIL     3

/* eep_blk_addr is 13 bits of DWORD address and the driver always forces
 * eep_blk_addr_upper_bit = 0, so the reachable window is 8192 dwords. */
#define EEP_MAX_BYTES      (8192u * 4u)
#define MAP_LEN            4096u

/* ---- the only two operations this program can issue ----------------- */
enum eep_op { OP_READ_STATUS, OP_READ };

static volatile uint32_t *g_bar;          /* writable view: eep_issue only */
static const volatile uint32_t *g_bar_ro; /* read-only view: everyone else */
static unsigned long g_writes;            /* count of stores to 0x260      */

static uint32_t rd(uint32_t off)
{
	return g_bar_ro[off / 4];
}

static void sleep_us(unsigned us)
{
	struct timespec ts = { 0, (long)us * 1000L };
	nanosleep(&ts, NULL);
}

/* eeprom_wait_for_cmd_complete (plx_hw.c:1313): poll bit 18 until 0,
 * PLX_EEP_WAIT_TRIES x 50us. */
static int wait_cmd_complete(void)
{
	unsigned tries = PLX_EEP_WAIT_TRIES;
	do {
		if ((rd(PLX_EEP_STATUS_CONTROL) & F_CMD_STATUS) == 0)
			return 0;
		sleep_us(PLX_EEP_WAIT_US);
	} while (--tries);
	return -1;
}

/* eeprom_send_cmd (plx_hw.c:1330) restricted to READ / READ_STATUS. */
static int eep_issue(enum eep_op op, uint32_t v)
{
	uint32_t opcode;

	switch (op) {
	case OP_READ_STATUS: opcode = PLX_EEP_CMD_READ_STATUS; break;
	case OP_READ:        opcode = PLX_EEP_CMD_READ;        break;
	default:             abort();
	}
	v = (v & ~F_CMD_MASK) | (opcode << F_CMD_SHIFT);

	/* last-line guard: never store anything but opcode 3 or 5 */
	{
		uint32_t c = (v & F_CMD_MASK) >> F_CMD_SHIFT;
		if (c != PLX_EEP_CMD_READ && c != PLX_EEP_CMD_READ_STATUS)
			abort();
	}

	g_bar[PLX_EEP_STATUS_CONTROL / 4] = v;   /* THE ONLY MMIO STORE */
	g_writes++;

	return wait_cmd_complete();
}

/* eeprom_wait_for_access_ready (plx_hw.c:1346).
 * DELIBERATE DEVIATION: on a retry the driver writes back the raw value it
 * just read (whatever command/ready/status bits it contains). Here the
 * command field is re-forced to READ_STATUS and ready / write_status are
 * re-cleared on every iteration, so a stale opcode can never be replayed. */
static int wait_access_ready(void)
{
	unsigned tries = PLX_EEP_WAIT_TRIES;
	uint32_t v = rd(PLX_EEP_STATUS_CONTROL);

	do {
		v &= ~(F_READY | F_WSTATUS_MASK);          /* plx_hw.c:1355-1356 */
		if (eep_issue(OP_READ_STATUS, v))          /* plx_hw.c:1354/1359 */
			return -1;
		v = rd(PLX_EEP_STATUS_CONTROL);
		if ((v & F_READY) == 0 && (v & F_WSTATUS_MASK) == 0)
			return 0;                          /* plx_hw.c:1370 */
		sleep_us(PLX_EEP_WAIT_US);
	} while (--tries);
	return -1;
}

/* eeprom_read32 (plx_hw.c:1380): byte offset -> dword block address. */
static int eep_read32(uint32_t byte_off, uint32_t *out)
{
	uint32_t v;

	*out = 0;
	if (byte_off & 3 || byte_off >= EEP_MAX_BYTES)
		return -1;
	if (wait_access_ready())
		return -2;

	v = rd(PLX_EEP_STATUS_CONTROL);
	v &= ~(F_BLK_ADDR_MASK | F_BLK_ADDR_UPPER);         /* plx_hw.c:1398,1400 */
	v |= ((byte_off / 4) << F_BLK_ADDR_SHIFT) & F_BLK_ADDR_MASK;
	if (eep_issue(OP_READ, v))                          /* plx_hw.c:1399/1402 */
		return -3;

	*out = rd(PLX_EEP_BUFFER);                          /* plx_hw.c:1410 */
	return 0;
}

/* eeprom_check_crc (plx_hw.c:1513), bit-for-bit. */
static uint32_t plx_crc(const uint8_t *d, size_t size)
{
	uint32_t crc = ~0u;
	uint32_t end = (uint32_t)size - PLX_EEP_CRC_LENGTH_BYTE;
	uint32_t off;

	for (off = PLX_EEP_START_CRC_OFFSET; off < end; off += 4) {
		uint32_t nv;
		int i;
		if (end - off == 2)
			nv = d[off] | (d[off + 1] << 8);
		else
			nv = d[off] | (d[off + 1] << 8) | (d[off + 2] << 16) |
			     ((uint32_t)d[off + 3] << 24);
		for (i = 0; i < 32; i++) {
			uint32_t x = (crc ^ (nv << i)) & 0x80000000u;
			crc = (crc << 1) ^ (x ? PLX_EEP_CONST_CRC_XOR_VALUE : 0);
		}
	}
	return crc;
}

static void decode_ctl(const char *tag, uint32_t v)
{
	printf("%s 0x%08x: blk_addr=0x%04x cmd=%u prsnt=%u cmd_busy=%u crc_err=%u "
	       "blk_hi=%u aw_ovr=%u aw=%u ready=%u wen=%u wbp=%u wstat=%u wp=%u\n",
	       tag, v, v & F_BLK_ADDR_MASK, (v & F_CMD_MASK) >> F_CMD_SHIFT,
	       (v & F_PRSNT_MASK) >> F_PRSNT_SHIFT, !!(v & F_CMD_STATUS),
	       !!(v & F_CRC_ERR), !!(v & F_BLK_ADDR_UPPER),
	       !!(v & F_ADDR_W_OVERRIDE), (v & F_ADDR_W_MASK) >> F_ADDR_W_SHIFT,
	       !!(v & F_READY), !!(v & F_WRITE_EN), (v & F_WBP_MASK) >> F_WBP_SHIFT,
	       (v & F_WSTATUS_MASK) >> F_WSTATUS_SHIFT, !!(v & F_WP_EN));
}

static int valid_bdf(const char *s)
{
	/* dddd:bb:dd.f  only hex digits, ':' and '.' */
	size_t n = strlen(s), i;
	if (n != 12 || s[4] != ':' || s[7] != ':' || s[10] != '.')
		return 0;
	for (i = 0; i < n; i++)
		if (i != 4 && i != 7 && i != 10 &&
		    !strchr("0123456789abcdefABCDEF", s[i]))
			return 0;
	return 1;
}

static long read_sysfs_hex(const char *bdf, const char *attr)
{
	char path[128], buf[32];
	FILE *f;
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/%s", bdf, attr);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(buf, sizeof(buf), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	return strtol(buf, NULL, 16);
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [--dry-run] [--out FILE] [--passes N] [--length BYTES] "
		"[--any-device] <BDF>\n"
		"  BDF          full form, e.g. 0000:03:00.0\n"
		"  --dry-run    print the plan; never opens resource0\n"
		"  --out FILE   output (default eeprom_<bdf>.bin)\n"
		"  --passes N   read the image N times (1-4, default 2) and compare\n"
		"  --length B   override header length (needed only if signature fails),\n"
		"               capped at %u\n"
		"  --any-device skip the vendor/device allow-list\n", p, EEP_MAX_BYTES);
}

int main(int argc, char **argv)
{
	const char *bdf = NULL, *out = NULL;
	char outbuf[96], path[128];
	int dry = 0, any = 0, passes = 2, i, fd, rc = 1;
	long length_override = 0, ven, dev;
	uint32_t ctl0, ctl1, abyte, crcreg, hdr, total, ndw, csize, dw, p;
	uint8_t *img[4] = { 0 };
	void *map;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dry-run")) dry = 1;
		else if (!strcmp(argv[i], "--any-device")) any = 1;
		else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
		else if (!strcmp(argv[i], "--passes") && i + 1 < argc) passes = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--length") && i + 1 < argc)
			length_override = strtol(argv[++i], NULL, 0);
		else if (argv[i][0] == '-') { usage(argv[0]); return 2; }
		else bdf = argv[i];
	}
	if (!bdf || !valid_bdf(bdf) || passes < 1 || passes > 4 ||
	    length_override < 0 || length_override > (long)EEP_MAX_BYTES) {
		usage(argv[0]);
		return 2;
	}
	if (!out) {
		snprintf(outbuf, sizeof(outbuf), "eeprom_%s.bin", bdf);
		for (i = 0; outbuf[i]; i++)
			if (outbuf[i] == ':') outbuf[i] = '_';
		out = outbuf;
	}

	ven = read_sysfs_hex(bdf, "vendor");
	dev = read_sysfs_hex(bdf, "device");
	if (ven < 0 || dev < 0) {
		fprintf(stderr, "%s: no such PCI device in sysfs\n", bdf);
		return 1;
	}
	printf("device %s  %04lx:%04lx\n", bdf, ven, dev);
	if (!any && !((ven == 0x8086 && dev >= 0x2954 && dev <= 0x2957) ||
		      (ven == 0x10b5 && (dev & 0xff00) == 0x8700))) {
		fprintf(stderr, "not a VCA NT endpoint (8086:2954-2957) or PLX 87xx; "
			"use --any-device to override\n");
		return 1;
	}
	snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", bdf);

	if (dry) {
		printf("DRY RUN - nothing will be opened or touched.\n"
		       "plan:\n"
		       " 1. open %s O_RDWR|O_SYNC, mmap first %u bytes (BAR0)\n"
		       " 2. read 0x%03x (EEP status/control), 0x%03x (3rd addr byte), "
		       "0x%03x (CRC)\n"
		       "    - stop if register reads 0xffffffff\n"
		       "    - stop if prsnt (bits 17:16) != 1 (0=absent, 3=sig fail) "
		       "unless --length given and prsnt==3\n"
		       "    - stop if 0x%03x bits 1:0 != 0 (driver would clear them; "
		       "this tool will not write that register)\n"
		       " 3. per dword N (byte offset 4N):\n"
		       "    a. v=rd(0x260); v&=~(bit24|bits30:28); v=(v&~0xE000)|(5<<13); "
		       "wr(0x260,v)  [READ_STATUS]\n"
		       "       poll bit18==0 (<=%u x %uus); re-read; repeat until bit24==0 && "
		       "bits30:28==0 (<=%u tries)\n"
		       "    b. v=rd(0x260); v&=~(0x1FFF|bit20); v|=N; v=(v&~0xE000)|(3<<13); "
		       "wr(0x260,v)  [READ]\n"
		       "       poll bit18==0; data=rd(0x%03x)\n"
		       " 4. dword 0 -> header: byte0 must be 0x5A, size=u16 at byte2 "
		       "(multiple of 6)\n"
		       "    total = 4 + size + 4 bytes, capped at %u; read ceil(total/4) dwords\n"
		       " 5. repeat for %d pass(es), compare passes, check CRC (driver "
		       "algorithm) vs image trailer and vs reg 0x%03x\n"
		       " 6. write exactly <total> bytes to %s\n"
		       "only opcodes ever written to bits 15:13 of 0x260: 5 (READ_STATUS), "
		       "3 (READ)\n",
		       path, MAP_LEN, PLX_EEP_STATUS_CONTROL, PLX_EEP_ADDRESS_BYTE,
		       PLX_EEP_CRC, PLX_EEP_ADDRESS_BYTE, PLX_EEP_WAIT_TRIES,
		       PLX_EEP_WAIT_US, PLX_EEP_WAIT_TRIES, PLX_EEP_BUFFER,
		       EEP_MAX_BYTES, passes, PLX_EEP_CRC, out);
		return 0;
	}

	fd = open(path, O_RDWR | O_SYNC);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		if (errno == EACCES || errno == EPERM)
			fprintf(stderr, "  needs root (CAP_SYS_ADMIN). Not attempting anything else.\n");
		return 1;
	}
	map = mmap(NULL, MAP_LEN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (map == MAP_FAILED) {
		fprintf(stderr, "mmap %s: %s\n", path, strerror(errno));
		fprintf(stderr,
			"  The kernel refused to map BAR0. This is expected while the\n"
			"  plx87xx_vca driver owns the region on a kernel with\n"
			"  CONFIG_IO_STRICT_DEVMEM / lockdown. This tool will NOT unbind\n"
			"  the driver; do that yourself if you decide to.\n");
		return 1;
	}
	g_bar = map;
	g_bar_ro = map;

	ctl0 = rd(PLX_EEP_STATUS_CONTROL);
	abyte = rd(PLX_EEP_ADDRESS_BYTE);
	crcreg = rd(PLX_EEP_CRC);
	decode_ctl("ctl(before)", ctl0);
	printf("3rd-addr-byte reg 0x%03x = 0x%08x, CRC reg 0x%03x = 0x%08x\n",
	       PLX_EEP_ADDRESS_BYTE, abyte, PLX_EEP_CRC, crcreg);

	if (ctl0 == 0xffffffffu) {
		fprintf(stderr, "register reads all-ones: device not responding\n");
		goto out;
	}
	switch ((ctl0 & F_PRSNT_MASK) >> F_PRSNT_SHIFT) {
	case PRSNT_NOT_PRESENT:
		fprintf(stderr, "EEPROM not present - stopping\n");
		goto out;
	case PRSNT_SIG_OK:
		printf("EEPROM present, signature valid\n");
		break;
	case PRSNT_SIG_FAIL:
		if (!length_override) {
			fprintf(stderr, "EEPROM present but signature FAIL; header length "
				"cannot be trusted. Re-run with --length to dump anyway.\n");
			goto out;
		}
		printf("EEPROM signature FAIL; using --length %ld\n", length_override);
		break;
	default:
		fprintf(stderr, "unknown EEPROM present status - stopping\n");
		goto out;
	}
	if (ctl0 & F_CRC_ERR)
		printf("WARNING: switch reports EEPROM CRC error (bit 19)\n");
	if (abyte & 0x3) {
		fprintf(stderr, "3rd address byte bits 1:0 = %u: reads would come from a "
			"different 64K window. The driver clears this before access "
			"(plx_hw.c:1632-1637); this tool refuses to write it. Stopping.\n",
			abyte & 3);
		goto out;
	}
	if (ctl0 & F_CMD_STATUS) {
		printf("command in progress at start; waiting\n");
		if (wait_cmd_complete()) {
			fprintf(stderr, "timeout waiting for idle - stopping\n");
			goto out;
		}
	}

	/* header */
	if (eep_read32(0, &hdr)) {
		fprintf(stderr, "timeout/error reading header dword\n");
		goto out;
	}
	csize = hdr >> 16;
	printf("header dword 0x%08x: signature=0x%02x flags=0x%02x config_size=%u (%u records)\n",
	       hdr, hdr & 0xff, (hdr >> 8) & 0xff, csize, csize / PLX_EEP_CONFIG_ALIGN_BYTE);
	if (length_override) {
		total = (uint32_t)length_override;
	} else {
		if ((hdr & 0xff) != PLX_EEP_VALIDATION_HEADER) {
			fprintf(stderr, "header signature != 0x5A although prsnt says OK; "
				"stopping (use --length to force)\n");
			goto out;
		}
		if (csize % PLX_EEP_CONFIG_ALIGN_BYTE)
			printf("WARNING: config_size not a multiple of 6\n");
		total = PLX_EEP_HEADER_LENGTH_BYTE + csize + PLX_EEP_CRC_LENGTH_BYTE;
	}
	if (total > EEP_MAX_BYTES) {
		printf("WARNING: length %u capped to %u\n", total, EEP_MAX_BYTES);
		total = EEP_MAX_BYTES;
	}
	ndw = (total + 3) / 4;
	printf("reading %u bytes (%u dwords) x %d pass(es)\n", total, ndw, passes);

	for (p = 0; p < (uint32_t)passes; p++) {
		img[p] = calloc(ndw, 4);
		if (!img[p]) { perror("calloc"); goto out; }
		for (dw = 0; dw < ndw; dw++) {
			uint32_t val;
			int r = eep_read32(dw * 4, &val);
			if (r) {
				fprintf(stderr, "pass %u: read of dword %u failed (%d) - stopping\n",
					p, dw, r);
				goto out;
			}
			img[p][dw * 4 + 0] = val & 0xff;
			img[p][dw * 4 + 1] = (val >> 8) & 0xff;
			img[p][dw * 4 + 2] = (val >> 16) & 0xff;
			img[p][dw * 4 + 3] = (val >> 24) & 0xff;
		}
		if (p && memcmp(img[0], img[p], ndw * 4)) {
			fprintf(stderr, "pass %u differs from pass 0 - unstable read, "
				"not writing output\n", p);
			goto out;
		}
	}
	if (passes > 1)
		printf("all %d passes identical\n", passes);

	if (total >= 8) {
		uint32_t calc = plx_crc(img[0], total);
		uint32_t stored = img[0][total - 4] | (img[0][total - 3] << 8) |
				  (img[0][total - 2] << 16) | ((uint32_t)img[0][total - 1] << 24);
		printf("CRC: computed 0x%08x  image trailer 0x%08x  switch reg 0x%08x  -> %s%s\n",
		       calc, stored, crcreg, calc == stored ? "image OK" : "IMAGE MISMATCH",
		       stored == crcreg ? ", matches reg" : ", DIFFERS from reg");
	}
	if (ndw * 4 > total)
		printf("note: %u trailing byte(s) of the last dword not part of the image "
		       "(not written to file)\n", ndw * 4 - total);

	{
		FILE *f = fopen(out, "wbx");
		if (!f) {
			fprintf(stderr, "create %s: %s (refusing to overwrite)\n", out, strerror(errno));
			goto out;
		}
		if (fwrite(img[0], 1, total, f) != total || fclose(f)) {
			fprintf(stderr, "write %s failed\n", out);
			goto out;
		}
	}
	printf("wrote %s: %u bytes (0x%x)\n  verify with: sha256sum %s ; stat -c %%s %s\n",
	       out, total, total, out, out);
	rc = 0;
out:
	ctl1 = rd(PLX_EEP_STATUS_CONTROL);
	decode_ctl("ctl(after) ", ctl1);
	printf("stores to 0x260: %lu (all READ/READ_STATUS)\n", g_writes);
	for (p = 0; p < 4; p++)
		free(img[p]);
	munmap(map, MAP_LEN);
	return rc;
}
