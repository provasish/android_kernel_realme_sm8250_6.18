// SPDX-License-Identifier: GPL-2.0-only
/*
 * debug-init: PID 1 for the first RMX3371 boots (M0).
 *
 * Linked into the kernel's built-in initramfs and started with
 * rdinit=/debug-init (CONFIG_CMDLINE). Stock ABL still passes its Android
 * ramdisk; the kernel unpacks it on top, so the stock /init is there too but
 * is not run unless asked ("exec /init").
 *
 * What it does, in order, logging every step to /dev/kmsg (so the ramoops
 * console in pstore shows how far it got even if USB never comes up):
 *
 *   1. mount proc, sysfs, devtmpfs, configfs, debugfs, pstore, tmpfs
 *   2. create a configfs CDC-ACM gadget and bind it to the first UDC
 *      (dwc3, a600000.usb) -> the PC sees a serial port
 *   3. log deferred probes and the partition list
 *   4. run a tiny command shell on /dev/ttyGS<n> (115200 8N1, any baud)
 *
 * No libc: built with tools/include/nolibc. PID 1 must never exit, so every
 * failure is logged and the shell keeps running. The only fork is the
 * "android" handoff: PID 1 becomes the stock /init (after the read-only
 * guard) and a child keeps the shell.
 *
 * Not PID 1 (e.g. run on a PC for testing): skips mounts and the gadget and
 * runs the shell on stdin/stdout.
 */

#include "nolibc.h"
#include <linux/loop.h>

#define GADGET	"/sys/kernel/config/usb_gadget/m0"
#define ACM_FN	"acm.GS0"
#define UDC_WAIT_MS	30000

#ifndef MNT_DETACH
#define MNT_DETACH	2	/* <sys/mount.h>; not in nolibc */
#endif

static int pid1;
static int kmsg = -1;		/* /dev/kmsg, or stderr when not PID 1 */
static int sh_in = -1;		/* shell input/output, -1 = no shell yet */
static int sh_out = -1;

/* dmesg / cat buffer; .bss, so it costs nothing in the image */
static char big[1 << 20];

/* ---- output -------------------------------------------------------- */

static void wr(int fd, const char *s, size_t n)
{
	ssize_t r;

	while (fd >= 0 && n) {
		r = write(fd, s, n);
		if (r <= 0)
			return;
		s += r;
		n -= r;
	}
}

static void wrs(int fd, const char *s)
{
	wr(fd, s, strlen(s));
}

/* Log to kmsg (-> console, pstore) and, if a shell is up, to the shell. */
static void note(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	int n;

	strcpy(line, "<5>debug-init: ");
	va_start(ap, fmt);
	n = vsnprintf(line + 15, sizeof(line) - 16, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	n = strlen(line);
	if (line[n - 1] != '\n') {
		line[n++] = '\n';
		line[n] = 0;
	}
	wr(kmsg, pid1 ? line : line + 3, pid1 ? n : n - 3);
	if (sh_out >= 0 && sh_out != kmsg)
		wr(sh_out, line + 3, n - 3);
}

static void out(const char *fmt, ...)
{
	char line[1024];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	wrs(sh_out, line);
}

/* ---- files --------------------------------------------------------- */

/* nolibc has no sync() */
static void do_sync(void)
{
	my_syscall0(__NR_sync);
}

static int put(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	ssize_t r;

	if (fd < 0)
		return -errno;
	r = write(fd, val, strlen(val));
	r = r < 0 ? -errno : 0;
	close(fd);
	return r;
}

/* Read a whole (small) file into buf, NUL-terminated. */
static ssize_t slurp(const char *path, char *buf, size_t len)
{
	ssize_t r, n = 0;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -errno;
	while (n < (ssize_t)len - 1) {
		r = read(fd, buf + n, len - 1 - n);
		if (r <= 0)
			break;
		n += r;
	}
	close(fd);
	buf[n] = 0;
	return n;
}

static int cat_fd(int dst, const char *path)
{
	char b[4096];
	ssize_t r;
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -errno;
	while ((r = read(fd, b, sizeof(b))) > 0)
		wr(dst, b, r);
	close(fd);
	return 0;
}

/* Copy up to max lines of a file into kmsg, so they end up in pstore. */
static void file_to_kmsg(const char *tag, const char *path, int max)
{
	ssize_t len = slurp(path, big, 16384);
	char *p, *nl, *end;
	int lines = 0;

	if (len < 0) {
		note("%s: cannot read %s (errno %d)", tag, path, (int)-len);
		return;
	}
	if (!len) {
		note("%s: (empty)", tag);
		return;
	}
	end = big + len;
	for (p = big; p < end && lines < max; p = nl + 1, lines++) {
		nl = strchr(p, '\n');
		if (!nl)
			nl = end;
		*nl = 0;
		note("%s: %s", tag, p);
	}
	if (p < end)
		note("%s: ... (truncated)", tag);
}

/* ---- boot steps ---------------------------------------------------- */

static void do_mount(const char *src, const char *dir, const char *type,
		     const char *data)
{
	mkdir(dir, 0755);
	if (mount(src, dir, type, 0, data))
		note("mount %s on %s: errno %d", type, dir, errno);
	else
		note("mount %s on %s: ok", type, dir);
}

static void mount_all(void)
{
	do_mount("proc", "/proc", "proc", NULL);
	do_mount("sysfs", "/sys", "sysfs", NULL);
	do_mount("configfs", "/sys/kernel/config", "configfs", NULL);
	do_mount("debugfs", "/sys/kernel/debug", "debugfs", NULL);
	do_mount("pstore", "/sys/fs/pstore", "pstore", NULL);
	do_mount("tmpfs", "/tmp", "tmpfs", "mode=1777");
}

/*
 * Before anything opens a file: if the kernel could not open /dev/console,
 * fds 0-2 are closed and the next open() would land on them. Fill them.
 */
static void guard_fds(void)
{
	int fd;

	while ((fd = open("/dev/null", O_RDWR)) >= 0 && fd <= 2)
		;
	if (fd > 2)
		close(fd);
}

/* First entry of /sys/class/udc (the dwc3 controller), or -1. */
static int find_udc(char *name, size_t len)
{
	struct dirent ent, *res;
	DIR *d = opendir("/sys/class/udc");
	int found = -1;

	if (!d)
		return -1;
	while (!readdir_r(d, &ent, &res) && res) {
		if (ent.d_name[0] == '.')
			continue;
		strlcpy(name, ent.d_name, len);
		found = 0;
		break;
	}
	closedir(d);
	return found;
}

static int gput(const char *rel, const char *val)
{
	char path[256];
	int err;

	snprintf(path, sizeof(path), GADGET "/%s", rel);
	err = put(path, val);
	if (err)
		note("gadget: write %s: errno %d", rel, -err);
	return err;
}

/* Returns the ttyGS index, or -1. */
static int setup_gadget(void)
{
	char udc[64], buf[32];
	int waited, port;

	if (mkdir(GADGET, 0755) && errno != EEXIST) {
		note("gadget: mkdir %s: errno %d (USB_CONFIGFS?)", GADGET, errno);
		return -1;
	}
	/*
	 * Linux Foundation multifunction composite. EF/02/01 = "uses IAD":
	 * Windows then reads f_acm's IAD (class 02, subclass 02) and binds the
	 * inbox usbser driver, no .inf needed.
	 */
	gput("idVendor", "0x1d6b");
	gput("idProduct", "0x0104");
	gput("bcdDevice", "0x0618");
	gput("bcdUSB", "0x0200");
	gput("bDeviceClass", "0xef");
	gput("bDeviceSubClass", "0x02");
	gput("bDeviceProtocol", "0x01");
	mkdir(GADGET "/strings/0x409", 0755);
	gput("strings/0x409/manufacturer", "kernel-6.18");
	gput("strings/0x409/product", "RMX3371 debug-init");
	gput("strings/0x409/serialnumber", "m0");
	mkdir(GADGET "/configs/c.1", 0755);
	mkdir(GADGET "/configs/c.1/strings/0x409", 0755);
	gput("configs/c.1/strings/0x409/configuration", "acm");
	gput("configs/c.1/MaxPower", "500");

	if (mkdir(GADGET "/functions/" ACM_FN, 0755) && errno != EEXIST) {
		note("gadget: mkdir %s: errno %d (USB_CONFIGFS_ACM?)", ACM_FN, errno);
		return -1;
	}
	if (symlink(GADGET "/functions/" ACM_FN, GADGET "/configs/c.1/" ACM_FN) &&
	    errno != EEXIST) {
		note("gadget: link %s: errno %d", ACM_FN, errno);
		return -1;
	}
	if (slurp(GADGET "/functions/" ACM_FN "/port_num", buf, sizeof(buf)) <= 0) {
		note("gadget: no port_num");
		return -1;
	}
	port = atoi(buf);

	/* dwc3 may probe-defer (PHY, clocks, interconnect): wait for it. */
	for (waited = 0; find_udc(udc, sizeof(udc)); waited += 500) {
		if (waited >= UDC_WAIT_MS) {
			note("gadget: no UDC in /sys/class/udc after %d ms", waited);
			return -1;
		}
		msleep(500);
	}
	note("gadget: UDC %s after %d ms", udc, waited);
	if (gput("UDC", udc))
		return -1;
	note("gadget: bound, serial port is /dev/ttyGS%d", port);
	return port;
}

/* ---- shell --------------------------------------------------------- */

static char lbuf[1024];
static int lfill;

/* One line from sh_in, without the end of line. 0 on EOF/hangup. */
static int get_line(char *line, size_t len)
{
	ssize_t r;
	char *e;
	int n;

	for (;;) {
		e = NULL;
		for (n = 0; n < lfill; n++)
			if (lbuf[n] == '\n' || lbuf[n] == '\r') {
				e = lbuf + n;
				break;
			}
		if (e || lfill == sizeof(lbuf)) {
			n = e ? e - lbuf : lfill;
			if ((size_t)n >= len)
				n = len - 1;
			memcpy(line, lbuf, n);
			line[n] = 0;
			n = e ? e - lbuf + 1 : lfill;
			memmove(lbuf, lbuf + n, lfill - n);
			lfill -= n;
			return 1;
		}
		r = read(sh_in, lbuf + lfill, sizeof(lbuf) - lfill);
		if (r <= 0)
			return 0;
		lfill += r;
	}
}

#define MAXARGS 16

static int split(char *s, char **argv)
{
	int argc = 0;

	while (*s && argc < MAXARGS - 1) {
		while (*s == ' ' || *s == '\t')
			*s++ = 0;
		if (!*s)
			break;
		argv[argc++] = s;
		while (*s && *s != ' ' && *s != '\t')
			s++;
	}
	argv[argc] = NULL;
	return argc;
}

static void cmd_ls(const char *dir)
{
	struct dirent ent, *res;
	char path[512];
	struct stat st;
	DIR *d = opendir(dir);

	if (!d) {
		out("ls: %s: errno %d\n", dir, errno);
		return;
	}
	while (!readdir_r(d, &ent, &res) && res) {
		if (!strcmp(ent.d_name, ".") || !strcmp(ent.d_name, ".."))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, ent.d_name);
		if (!stat(path, &st) && S_ISDIR(st.st_mode))
			out("%s/\n", ent.d_name);
		else
			out("%s\n", ent.d_name);
	}
	closedir(d);
}

static void cmd_dmesg(void)
{
	/* SYSLOG_ACTION_READ_ALL */
	long n = my_syscall3(__NR_syslog, 3, big, sizeof(big));

	if (n < 0)
		out("dmesg: errno %ld\n", -n);
	else
		wr(sh_out, big, n);
}

static void cmd_reboot(const char *target)
{
	long r;

	note("reboot %s", target ? target : "");
	do_sync();
	if (target)
		r = my_syscall4(__NR_reboot, LINUX_REBOOT_MAGIC1,
				LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2,
				target);
	else
		r = my_syscall4(__NR_reboot, LINUX_REBOOT_MAGIC1,
				LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART, 0);
	out("reboot: errno %ld\n", -r);
}

/* ---- numbers, hex dump, crc32 -------------------------------------- */

/* Decimal or 0x hex. Returns 0 on success. */
static int parse_num(const char *s, unsigned long long *v)
{
	int base = 10, d;

	*v = 0;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
	}
	if (!*s)
		return -1;
	for (; *s; s++) {
		if (*s >= '0' && *s <= '9')
			d = *s - '0';
		else if (base == 16 && *s >= 'a' && *s <= 'f')
			d = *s - 'a' + 10;
		else if (base == 16 && *s >= 'A' && *s <= 'F')
			d = *s - 'A' + 10;
		else
			return -1;
		*v = *v * base + d;
	}
	return 0;
}

/* Open path read-only and seek to off. Returns fd or -errno. */
static int open_at(const char *path, unsigned long long off)
{
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -errno;
	if (lseek(fd, (off_t)off, SEEK_SET) < 0) {
		int e = errno;

		close(fd);
		return -e;
	}
	return fd;
}

static void cmd_xd(char **argv)
{
	unsigned long long off, len;
	unsigned char b[4096];
	char line[100];
	ssize_t n, i, j;
	int fd, p;

	if (parse_num(argv[2], &off) || parse_num(argv[3], &len) || !len) {
		out("usage: xd <file> <offset> <len>  (len <= 4096)\n");
		return;
	}
	if (len > sizeof(b))
		len = sizeof(b);
	fd = open_at(argv[1], off);
	if (fd < 0) {
		out("xd %s: errno %d\n", argv[1], -fd);
		return;
	}
	n = read(fd, b, len);
	close(fd);
	if (n < 0) {
		out("xd: read errno %d\n", errno);
		return;
	}
	for (i = 0; i < n; i += 16) {
		p = snprintf(line, sizeof(line), "%08llx ", off + i);
		for (j = i; j < i + 16; j++)
			p += snprintf(line + p, sizeof(line) - p,
				      j < n ? " %02x" : "   ", b[j]);
		p += snprintf(line + p, sizeof(line) - p, "  ");
		for (j = i; j < i + 16 && j < n; j++)
			line[p++] = b[j] >= 0x20 && b[j] < 0x7f ? b[j] : '.';
		line[p++] = '\n';
		line[p] = 0;
		wrs(sh_out, line);
	}
}

/* zlib/IEEE crc32, so the PC side can use Python's zlib.crc32. */
static unsigned int crc32_upd(unsigned int crc, const unsigned char *p, size_t n)
{
	int k;

	crc = ~crc;
	while (n--) {
		crc ^= *p++;
		for (k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
	}
	return ~crc;
}

static void cmd_crc(char **argv)
{
	unsigned long long off, len, done = 0;
	unsigned int crc = 0;
	ssize_t n;
	size_t want;
	int fd;

	if (parse_num(argv[2], &off) || parse_num(argv[3], &len)) {
		out("usage: crc <file> <offset> <len>\n");
		return;
	}
	fd = open_at(argv[1], off);
	if (fd < 0) {
		out("crc %s: errno %d\n", argv[1], -fd);
		return;
	}
	while (done < len) {
		want = len - done < sizeof(big) ? len - done : sizeof(big);
		n = read(fd, big, want);
		if (n <= 0)
			break;
		crc = crc32_upd(crc, (unsigned char *)big, n);
		done += n;
	}
	close(fd);
	out("crc32 %s off %llu len %llu: %08x%s\n", argv[1], off, done, crc,
	    done < len ? " (short read)" : "");
}

/* ---- block devices: list, read-only guard -------------------------- */

/*
 * Before stock Android init runs on this kernel, everything it must not
 * write is made read-only: every UFS partition except metadata and super
 * (first-stage init needs those), and every whole disk that holds neither.
 * A whole disk is never made read-only when it holds a kept partition:
 * get_disk_ro() checks the disk's own flag, so that would lock the kept
 * partitions too.
 *
 * The kernel's test-only blk_ro_lock=1 (block/blk-core.c) makes writes to
 * read-only devices fail (stock Linux only warns) and stops BLKROSET from
 * undoing read-only. The guard checks that it is active.
 *
 * What this guards against: a failed /data mount makes init write
 * "--wipe_data" to misc and reboot to recovery. With misc read-only that
 * write fails, and init's LOG(FATAL) reboots to the bootloader instead.
 */

#define MAXBLK	256

struct blk {
	char name[16];		/* sde32 */
	char part[40];		/* PARTNAME, "" for a disk */
	char disk[16];		/* the disk it is on (itself for a disk) */
	int is_disk;
	int keep;		/* partition stays writable / disk holds one */
	int ro;
	unsigned long long sectors;
};

static struct blk blks[MAXBLK];
static int nblk;

static const char *const keep_rw[] = { "metadata", "super", NULL };
static const char *const must_ro[] = {
	"misc", "userdata", "persist", "modemst1", "modemst2", "fsg", "frp",
	NULL
};

/* Value of "KEY=" in a uevent buffer, copied to v. */
static void uevent_get(const char *buf, const char *key, char *v, size_t len)
{
	size_t kl = strlen(key);
	const char *p = buf, *e;

	v[0] = 0;
	while (p && *p) {
		if (!strncmp(p, key, kl) && p[kl] == '=') {
			p += kl + 1;
			e = strchr(p, '\n');
			if (!e)
				e = p + strlen(p);
			if ((size_t)(e - p) >= len)
				e = p + len - 1;
			memcpy(v, p, e - p);
			v[e - p] = 0;
			return;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
}

static int read_int_file(const char *path, unsigned long long *v)
{
	char buf[32], *nl;

	if (slurp(path, buf, sizeof(buf)) <= 0)
		return -1;
	nl = strchr(buf, '\n');
	if (nl)
		*nl = 0;
	return parse_num(buf, v);
}

static void blk_refresh_ro(struct blk *b)
{
	char path[96];
	unsigned long long v;

	snprintf(path, sizeof(path), "/sys/class/block/%s/ro", b->name);
	b->ro = read_int_file(path, &v) ? -1 : (int)v;
}

/* Fill blks[] from /sys/class/block (sd* and mmcblk* only). */
static int blk_scan(void)
{
	struct dirent ent, *res;
	char path[96], ue[512], type[16];
	unsigned long long v;
	struct blk *b;
	DIR *d = opendir("/sys/class/block");
	size_t l;

	nblk = 0;
	if (!d)
		return -errno;
	while (!readdir_r(d, &ent, &res) && res && nblk < MAXBLK) {
		if (strncmp(ent.d_name, "sd", 2) && strncmp(ent.d_name, "mmcblk", 6))
			continue;
		b = &blks[nblk];
		memset(b, 0, sizeof(*b));
		strlcpy(b->name, ent.d_name, sizeof(b->name));
		snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", b->name);
		if (slurp(path, ue, sizeof(ue)) <= 0)
			continue;
		uevent_get(ue, "DEVTYPE", type, sizeof(type));
		uevent_get(ue, "PARTNAME", b->part, sizeof(b->part));
		b->is_disk = !strcmp(type, "disk");
		strlcpy(b->disk, b->name, sizeof(b->disk));
		if (!b->is_disk) {
			l = strlen(b->disk);
			while (l && b->disk[l - 1] >= '0' && b->disk[l - 1] <= '9')
				b->disk[--l] = 0;
			if (!strncmp(b->disk, "mmcblk", 6) && l && b->disk[l - 1] == 'p')
				b->disk[--l] = 0;
		}
		snprintf(path, sizeof(path), "/sys/class/block/%s/size", b->name);
		if (!read_int_file(path, &v))
			b->sectors = v;
		blk_refresh_ro(b);
		nblk++;
	}
	closedir(d);
	return nblk;
}

static struct blk *blk_by_part(const char *part)
{
	for (int i = 0; i < nblk; i++)
		if (!blks[i].is_disk && !strcmp(blks[i].part, part))
			return &blks[i];
	return NULL;
}

static void blk_print(const struct blk *b)
{
	out("  %-7s %-24s %8llu MiB  ro=%d%s\n", b->name,
	    b->is_disk ? "(disk)" : b->part, b->sectors >> 11, b->ro,
	    b->keep ? "  writable (kept)" : "");
}

static void cmd_blk(void)
{
	if (blk_scan() <= 0) {
		out("blk: no sd*/mmcblk* devices\n");
		return;
	}
	for (int i = 0; i < nblk; i++)
		blk_print(&blks[i]);
}

/*
 * The DSP firmware (adsp/slpi images, WLAN blobs) lives on the "modem"
 * partition. The PAS remoteprocs autoboot at probe time, long before
 * anything is mounted, so every request_firmware() fails with -ENOENT and
 * the DSPs stay offline: no audio, no sensors, no WLAN. Mount that
 * partition read-only, point the firmware loader at its image/ directory
 * and bring the DSPs up again.
 */
#define M0_FW_DIR "/mnt/m0fw"

static const char *fw_mpart(void)
{
	static const char *const names[] = { "modem_a", "modem", "modem_b" };
	static char dev[48];
	struct blk *b;

	if (blk_scan() <= 0)
		return NULL;
	for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		b = blk_by_part(names[i]);
		if (b && !b->is_disk) {
			snprintf(dev, sizeof(dev), "/dev/%s", b->name);
			return dev;
		}
	}
	return NULL;
}

/* Strip the trailing newline sysfs attributes end with. */
static void chomp(char *s)
{
	for (; *s; s++)
		if (*s == '\n') {
			*s = 0;
			return;
		}
}

static void fw_bringup(void)
{
	static const char *const types[] = { "vfat", "ext4", "f2fs" };
	const char *dev = fw_mpart();
	char dir[96], path[160], fw[64], st[32];
	struct dirent ent, *res;
	DIR *d;
	int mnt = -1;

	if (!dev) {
		note("fw: no modem partition found");
		return;
	}
	mkdir("/mnt", 0755);
	mkdir(M0_FW_DIR, 0755);
	for (unsigned int i = 0; i < sizeof(types) / sizeof(types[0]); i++)
		if (!mount(dev, M0_FW_DIR, types[i], MS_RDONLY, NULL)) {
			mnt = (int)i;
			break;
		}
	if (mnt < 0) {
		note("fw: mount %s failed, errno %d", dev, errno);
		return;
	}
	snprintf(path, sizeof(path), M0_FW_DIR "/image/adsp.mdt");
	if (access(path, R_OK)) {
		note("fw: %s (%s) has no image/adsp.mdt", dev, types[mnt]);
		return;
	}
	snprintf(dir, sizeof(dir), M0_FW_DIR "/image");
	if (put("/sys/module/firmware_class/parameters/path", dir))
		note("fw: cannot set the firmware path");
	else
		note("fw: %s (%s) mounted, firmware path %s", dev, types[mnt],
		     dir);

	/* ADSP (audio) and SLPI (sensors) autobooted too early: restart them. */
	d = opendir("/sys/class/remoteproc");
	if (!d)
		return;
	while (!readdir_r(d, &ent, &res) && res) {
		if (strncmp(ent.d_name, "remoteproc", 10))
			continue;
		snprintf(path, sizeof(path), "/sys/class/remoteproc/%s/firmware",
			 ent.d_name);
		if (slurp(path, fw, sizeof(fw)) <= 0)
			continue;
		chomp(fw);
		if (strcmp(fw, "adsp.mdt") && strcmp(fw, "slpi.mdt"))
			continue;
		snprintf(path, sizeof(path), "/sys/class/remoteproc/%s/state",
			 ent.d_name);
		if (slurp(path, st, sizeof(st)) <= 0)
			continue;
		chomp(st);
		if (strcmp(st, "offline"))
			continue;
		if (put(path, "start"))
			note("fw: %s start failed, errno %d", fw, errno);
		else
			note("fw: %s started", fw);
	}
	closedir(d);
}

/*
 * The SDX55M is flashless: its first stage (sbl1.mbn) lives on the AP modem
 * partition and the stock 4.19 MHI controller pushes it over BHI at probe
 * time. Here the MHI probe runs ~2 s before fw_bringup() mounts that
 * partition, so the image request fails and the modem stays parked in PBL.
 * Now that the firmware path points at the image, remove the PCI function
 * and rescan it: the probe runs again, this time with the image available.
 * The rebind runs in a child because the second probe blocks until the modem
 * has booted or the controller's ready timeout expires.
 */
#define M0_MODEM_SBL	M0_FW_DIR "/image/sdx55m/sbl1.mbn"

static int hexval(const char *s)
{
	int v = 0, n = 0, d, c;

	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;
	for (; *s; s++, n++) {
		c = *s;
		if (c >= '0' && c <= '9')
			d = c - '0';
		else if (c >= 'a' && c <= 'f')
			d = c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			d = c - 'A' + 10;
		else
			break;
		v = (v << 4) | d;
	}
	return n ? v : -1;
}

/* MHI channels (mhi0_IPCR, mhi0_IP_HW0, ...) appear as mhi<N>_<name>. */
static int mhi_channels_up(void)
{
	struct dirent ent, *res;
	DIR *d;
	int up = 0;

	d = opendir("/sys/bus/mhi/devices");
	if (!d)
		return 0;
	while (!readdir_r(d, &ent, &res) && res)
		if (strchr(ent.d_name, '_'))
			up = 1;
	closedir(d);
	return up;
}

/*
 * sbl1 asks for the modem's EFS copies and DDR training data by SAHARA image
 * ID, and the stock ks serves them straight from the raw partitions. The
 * kernel's SAHARA server (m0_sahara) loads files through the firmware loader,
 * so copy each partition, read-only, to /dev/m0fw/sdx55m-part/<name> and put
 * /dev/m0fw on the firmware path. Nothing is ever written back.
 */
#define M0_MODEM_PARTS	"/dev/m0fw/sdx55m-part"

static void modem_parts_copy(void)
{
	static const char *const parts[] = {
		"mdm1m9kefs1", "mdm1m9kefs2", "mdm1m9kefs3", "mdmddr",
		"mdm1oemnvbktmp",	/* image 20 (FSG): see m0_sahara.c */
	};
	char src[48], dst[96], cur[512];
	static char buf[65536];
	unsigned int i;
	struct blk *b;
	ssize_t n, w;
	long long tot;
	int in, out;

	if (blk_scan() <= 0)
		return;
	mkdir("/dev/m0fw", 0755);
	mkdir(M0_MODEM_PARTS, 0755);
	for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		b = blk_by_part(parts[i]);
		if (!b || b->is_disk) {
			note("mhi: no %s partition", parts[i]);
			continue;
		}
		snprintf(src, sizeof(src), "/dev/%s", b->name);
		snprintf(dst, sizeof(dst), M0_MODEM_PARTS "/%s", parts[i]);
		in = open(src, O_RDONLY | O_CLOEXEC);
		if (in < 0) {
			note("mhi: open %s: errno %d", src, errno);
			continue;
		}
		out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (out < 0) {
			note("mhi: create %s: errno %d", dst, errno);
			close(in);
			continue;
		}
		tot = 0;
		while ((n = read(in, buf, sizeof(buf))) > 0) {
			w = write(out, buf, n);
			if (w != n)
				break;
			tot += n;
		}
		close(in);
		close(out);
		note("mhi: %s (%s) -> %s, %lld bytes", parts[i], src, dst, tot);
	}
	if (slurp("/sys/module/firmware_class/parameters/path", cur,
		  sizeof(cur) - 16) > 0 && !strstr(cur, "/dev/m0fw")) {
		chomp(cur);
		memcpy(cur + strlen(cur), ",/dev/m0fw", sizeof(",/dev/m0fw"));
		if (put("/sys/module/firmware_class/parameters/path", cur))
			note("mhi: cannot add /dev/m0fw to the firmware path");
	}
}

static void modem_rebind(void)
{
	char path[192], dir[128], v[32];
	struct dirent ent, *res;
	DIR *d;
	pid_t pid;

	if (mhi_channels_up()) {
		note("mhi: channels already up, no rebind");
		return;
	}
	if (access(M0_MODEM_SBL, R_OK)) {
		note("mhi: no %s, no rebind", M0_MODEM_SBL);
		return;
	}
	d = opendir("/sys/bus/pci/devices");
	if (!d) {
		note("mhi: no /sys/bus/pci/devices");
		return;
	}
	dir[0] = 0;
	while (!readdir_r(d, &ent, &res) && res) {
		if (ent.d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor",
			 ent.d_name);
		if (slurp(path, v, sizeof(v)) <= 0 || hexval(v) != 0x17cb)
			continue;
		snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/device",
			 ent.d_name);
		if (slurp(path, v, sizeof(v)) <= 0 || hexval(v) != 0x0306)
			continue;
		snprintf(dir, sizeof(dir), "/sys/bus/pci/devices/%s",
			 ent.d_name);
		break;
	}
	closedir(d);
	if (!dir[0]) {
		note("mhi: no 17cb:0306 on the PCI bus");
		return;
	}
	pid = fork();
	if (pid < 0) {
		note("mhi: rebind fork: errno %d", errno);
		return;
	}
	if (pid) {
		note("mhi: rebind of %s in the background", dir);
		return;
	}
	modem_parts_copy();
	snprintf(path, sizeof(path), "%s/remove", dir);
	if (put(path, "1"))
		note("mhi: %s/remove: errno %d", dir, errno);
	else
		note("mhi: %s removed", dir);
	if (put("/sys/bus/pci/rescan", "1"))
		note("mhi: rescan: errno %d", errno);
	else
		note("mhi: rescan triggered");
	exit(0);
}

static int set_ro(const char *name, int on)
{
	char dev[48];
	int fd, r;

	snprintf(dev, sizeof(dev), "/dev/%s", name);
	fd = open(dev, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	r = ioctl(fd, BLKROSET, &on) ? -errno : 0;
	close(fd);
	return r;
}

/* Returns 0 only if every check passed. Prints why otherwise. */
static int guard(void)
{
	int i, j, bad = 0, n_ro = 0, n_disk = 0, r;
	const char *const *k;
	struct blk *b, *m;
	char dev[48];

	if (blk_scan() <= 0) {
		out("guard: no block devices\n");
		return -1;
	}
	/* Kept partitions must exist exactly once (no slot suffix on A/B). */
	for (k = keep_rw; *k; k++) {
		int found = 0;

		for (i = 0; i < nblk; i++)
			if (!blks[i].is_disk && !strcmp(blks[i].part, *k)) {
				blks[i].keep = 1;
				found++;
				for (j = 0; j < nblk; j++)
					if (blks[j].is_disk &&
					    !strcmp(blks[j].name, blks[i].disk))
						blks[j].keep = 1;
			}
		if (found != 1) {
			out("guard: partition %s found %d times, want 1\n", *k, found);
			bad++;
		}
	}
	if (bad)
		return -1;

	for (i = 0; i < nblk; i++) {
		b = &blks[i];
		if (b->keep)
			continue;
		r = set_ro(b->name, 1);
		if (r) {
			out("guard: BLKROSET %s (%s): errno %d\n", b->name, b->part, -r);
			bad++;
		}
	}

	/* Read back what the kernel reports. */
	for (i = 0; i < nblk; i++) {
		b = &blks[i];
		blk_refresh_ro(b);
		if (b->keep && b->ro != 0) {
			out("guard: %s (%s) must stay writable, ro=%d\n",
			    b->name, b->is_disk ? "disk" : b->part, b->ro);
			bad++;
		} else if (!b->keep && b->ro != 1) {
			out("guard: %s (%s) not read-only, ro=%d\n",
			    b->name, b->is_disk ? "disk" : b->part, b->ro);
			bad++;
		}
		if (!b->keep)
			b->is_disk ? n_disk++ : n_ro++;
	}
	for (k = must_ro; *k; k++)
		if (!blk_by_part(*k)) {
			out("guard: no partition named %s\n", *k);
			bad++;
		}

	/* The lock must be active: undoing read-only and writing fail. */
	m = blk_by_part("misc");
	if (m) {
		r = set_ro(m->name, 0);
		blk_refresh_ro(m);
		if (!r || m->ro != 1) {
			out("guard: BLKROSET 0 on misc worked: blk_ro_lock is off\n");
			set_ro(m->name, 1);
			bad++;
		} else
			out("guard: BLKROSET 0 on misc refused (errno %d): lock on\n", -r);
		/*
		 * Opening a read-only bdev for write succeeds; write() is what
		 * fails (EPERM). Write back the bytes just read, so a failed
		 * check changes nothing on disk.
		 */
		snprintf(dev, sizeof(dev), "/dev/%s", m->name);
		r = open(dev, O_RDWR | O_CLOEXEC);
		if (r < 0)
			out("guard: misc open for write refused (errno %d)\n", errno);
		else {
			long got = read(r, big, 4096), put = -1;
			int err = 0;

			if (got != 4096) {
				out("guard: misc read failed (%ld, errno %d)\n", got, errno);
				bad++;
			} else if (lseek(r, 0, SEEK_SET) != 0) {
				out("guard: misc lseek failed (errno %d)\n", errno);
				bad++;
			} else {
				put = write(r, big, 4096);
				err = errno;
				if (put >= 0) {
					out("guard: write to misc went through (%ld)\n", put);
					bad++;
				} else
					out("guard: write to misc refused (errno %d)\n", err);
			}
			close(r);
		}
	}

	out("guard: %d partitions and %d disks read-only; writable:\n", n_ro, n_disk);
	for (i = 0; i < nblk; i++)
		if (blks[i].keep)
			blk_print(&blks[i]);
	note("guard: %d partitions, %d disks read-only, %d problems",
	     n_ro, n_disk, bad);
	if (bad)
		out("guard: FAILED (%d problems); run blk for the table\n", bad);
	else
		out("guard: ok\n");
	return bad ? -1 : 0;
}

/* ---- hand over to stock Android init ------------------------------- */

static int handed_off;

/* Our mount points, deepest first, from /proc/mounts. "/" is left alone. */
static int unmount_ours(int keep_proc)
{
	char *mp[64], *p, *e, *f;
	int n = 0, i, left = 0;
	ssize_t len = slurp("/proc/mounts", big, sizeof(big));

	if (len <= 0)
		return -1;
	for (p = big; p && *p && n < 64; p = e) {
		e = strchr(p, '\n');
		if (e)
			*e++ = 0;
		f = strchr(p, ' ');		/* device | mountpoint ... */
		if (!f)
			continue;
		p = f + 1;
		f = strchr(p, ' ');
		if (f)
			*f = 0;
		if (!strcmp(p, "/") || (keep_proc && !strcmp(p, "/proc")))
			continue;
		mp[n++] = p;
	}
	for (i = n - 1; i >= 0; i--) {
		if (umount2(mp[i], MNT_DETACH)) {
			note("handoff: umount %s: errno %d", mp[i], errno);
			left++;
		} else
			note("handoff: umount %s: ok", mp[i]);
	}
	return left;
}

/*
 * Copy kernel log records to the shell as they are written, forever. For
 * watching Android init die quickly. /dev/kmsg (still mounted in the shell's
 * own mount namespace) gives every reader its own position, so logd reading
 * the log too takes nothing away; SYSLOG_ACTION_READ is the fallback.
 */
static void follow_kmsg(void)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);

	if (fd >= 0) {
		for (;;) {
			ssize_t n = read(fd, big, sizeof(big));

			if (n > 0)
				wr(sh_out, big, n);
			else if (n < 0 && errno != EPIPE && errno != EINTR)
				break;	/* EPIPE: records were overwritten */
		}
		out("follow: /dev/kmsg: errno %d\n", errno);
		close(fd);
	}
	for (;;) {
		long n = my_syscall3(__NR_syslog, 2, big, sizeof(big));

		if (n < 0) {
			out("follow: errno %ld\n", -n);
			return;
		}
		wr(sh_out, big, n);
	}
}

static pid_t follow_pid;

/* Collect exited background children (kmsg follower, helper, abg). */
static void reap(void)
{
	int st;

	while (waitpid(-1, &st, WNOHANG) > 0)
		;
}

/*
 * Run a command with Android's /system/bin/sh inside the mount namespace of
 * PID 1 (Android init after the handoff), where /system, /vendor, /apex and
 * Android's /dev are. Output goes to the shell port. wait_s > 0: wait up to
 * that long, then kill it; 0: leave it running in the background.
 */
/*
 * The shell's own /proc. First-stage init empties the ramdisk and its mounts
 * can reach this namespace, so mount a fresh proc when it is gone.
 */
static void ensure_proc(void)
{
	if (!access("/proc/1/ns/mnt", F_OK))
		return;
	mkdir("/proc", 0555);
	if (mount("proc", "/proc", "proc", 0, NULL))
		note("shell: mount proc: errno %d", errno);
}

static int android_sh(const char *cmd, int wait_s)
{
	static char *envp[] = {
		"PATH=/system/bin:/system/xbin:/vendor/bin:/apex/com.android.runtime/bin",
		"ANDROID_ROOT=/system", "ANDROID_DATA=/data",
		"ANDROID_ART_ROOT=/apex/com.android.art",
		"ANDROID_I18N_ROOT=/apex/com.android.i18n",
		"ANDROID_TZDATA_ROOT=/apex/com.android.tzdata",
		"HOME=/", NULL
	};
	char *argv[] = { "/system/bin/sh", "-c", (char *)cmd, NULL };
	int st = 0, fd, i;
	pid_t pid;

	if (!handed_off) {
		out("asys: only after \"android\"\n");
		return -1;
	}
	pid = fork();
	if (pid < 0) {
		out("asys: fork: errno %d\n", errno);
		return -1;
	}
	if (pid == 0) {
		ensure_proc();
		/*
		 * Early in second-stage init, init moves to its bootstrap/default
		 * mount namespaces; while it does, /proc/1/ns/mnt can name one
		 * without /system/bin/sh (ENOENT). Re-join and retry for up to
		 * 20 s instead of losing the helper block.
		 */
		int self = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);

		for (i = 0; i < 200; i++) {
			if (i && self >= 0)
				setns(self, CLONE_NEWNS);	/* back to ours */
			fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
			if (fd < 0 || setns(fd, CLONE_NEWNS)) {
				out("asys: setns: errno %d\n", errno);
				exit(127);
			}
			close(fd);
			if (!access(argv[0], X_OK))
				break;
			usleep(100000);
		}
		if (i)
			out("asys: sh reachable after %d retries\n", i);
		chdir("/");
		fd = open("/dev/null", O_RDONLY);
		dup2(fd >= 0 ? fd : sh_out, 0);
		dup2(sh_out, 1);
		dup2(sh_out, 2);
		execve(argv[0], argv, envp);
		out("asys: exec %s: errno %d\n", argv[0], errno);
		exit(127);
	}
	if (!wait_s)
		return 0;
	for (i = 0; i < wait_s * 10; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			goto done;
		usleep(100000);
	}
	kill(pid, SIGKILL);
	waitpid(pid, &st, 0);
	out("asys: killed after %d s\n", wait_s);
done:
	if (st)
		out("asys: status 0x%x\n", st);
	return st;
}

/* ---- RAM-backed /data ------------------------------------------------ */

/*
 * userdata stays read-only (guard), and its metadata encryption needs
 * hardware-wrapped ICE keys this kernel can't do yet ("blk-crypto: no
 * support for wrapped keys"), so with the stock fstab /data never mounts
 * and vold's init_user0 failure reboots the phone. Android gets a RAM disk
 * instead: a sparse image on its own tmpfs, on loop device M0_LOOP. The
 * vendor fstab's /data lines are rewritten (that device, software FBE only,
 * no metadata encryption, no checkpoint, "formattable") into a copy that is
 * bind-mounted over the original, so init's "mount_all --late" formats the
 * empty image and mounts it, and vold reads the same entry. Done from a
 * helper in init's mount namespace as soon as second-stage init runs, before
 * "mount_all --early". Nothing is written to UFS; it is gone at reboot.
 */
#define M0_LOOP		250
#define M0_DATA_DIR	"/dev/m0data"
#define M0_DATA_DEV	"/dev/block/m0data"
#define M0_DATA_MB	2560UL

/* every fstab fs_mgr's ReadDefaultFstab may pick (fstab_suffix=default) */
static const char *const fstab_paths[] = {
	"/vendor/etc/fstab.qcom", "/vendor/etc/fstab.default",
	"/odm/etc/fstab.qcom", "/odm/etc/fstab.default",
};
static char fs_new[65536];
/* "ramdata" command, before "android": 0 off, 1 software FBE, 2 unencrypted */
static int ramdata_mode = 1;
static const char *const ramdata_names[] = { "off", "fbe", "plain" };

/* nolibc has no memchr */
static void *memchr(const void *s, int c, size_t n)
{
	const unsigned char *p = s;

	for (; n; n--, p++)
		if (*p == (unsigned char)c)
			return (void *)p;
	return NULL;
}

static dev_t mkdev(unsigned int maj, unsigned int min)
{
	return ((dev_t)(maj & 0xfff) << 8) | (min & 0xff) |
	       ((dev_t)(min & ~0xffU) << 12);
}

/* Append n bytes of s to fs_new at *o. */
static void fs_put(size_t *o, const char *s, size_t n)
{
	if (*o + n >= sizeof(fs_new))
		n = sizeof(fs_new) - 1 - *o;
	memcpy(fs_new + *o, s, n);
	*o += n;
	fs_new[*o] = 0;
}

static int has_prefix(const char *s, size_t n, const char *p)
{
	size_t l = strlen(p);

	return n >= l && !strncmp(s, p, l);
}

/*
 * Copy the comma list s[0..n) to fs_new, dropping and editing entries.
 * flags: 0 = mount options, 1 = fs_mgr flags.
 */
static void fs_list(size_t *o, const char *s, size_t n, int flags)
{
	static const char *const drop_flags[] = {
		"metadata_encryption=", "keydirectory=", "wrappedkey_v0",
		"checkpoint=", "sysfs_path=", "readahead_size_kb=", "zoned",
		"formattable", "fscompress", NULL
	};
	int plain = flags && ramdata_mode == 2;
	const char *end = s + n, *c;
	int first = 1, i, skip;
	size_t len;

	for (; s < end; s = c + 1) {
		c = memchr(s, ',', end - s);
		if (!c)
			c = end;
		len = c - s;
		skip = !len;
		/* no inline crypto on a loop device; keep the image simple */
		if (!flags && ((has_prefix(s, len, "inlinecrypt") && len == 11) ||
			       has_prefix(s, len, "compress_")))
			skip = 1;
		for (i = 0; flags && drop_flags[i]; i++)
			if (has_prefix(s, len, drop_flags[i]))
				skip = 1;
		if (plain && (has_prefix(s, len, "fileencryption=") ||
			      has_prefix(s, len, "encryptable=") ||
			      has_prefix(s, len, "forceencrypt=")))
			skip = 1;
		if (!skip) {
			if (!first)
				fs_put(o, ",", 1);
			first = 0;
			/* fileencryption=aes-256-xts:aes-256-cts:v2+inlinecrypt_optimized+wrappedkey_v0 */
			if (flags && has_prefix(s, len, "fileencryption=") &&
			    memchr(s, '+', len))
				len = (const char *)memchr(s, '+', len) - s;
			fs_put(o, s, len);
		}
	}
	if (flags)
		fs_put(o, first ? "formattable" : ",formattable", first ? 11 : 12);
}

/* Rewrite the /data lines of fstab text in big into fs_new. */
static int fs_rewrite(size_t len)
{
	char *p = big, *end = big + len, *nl, *f[5], *q;
	size_t o = 0, fl[5], start;
	int n, hits = 0;

	fs_new[0] = 0;
	for (; p < end; p = nl + 1) {
		nl = memchr(p, '\n', end - p);
		if (!nl)
			nl = end;
		for (q = p, n = 0; q < nl && n < 5; n++) {
			while (q < nl && isspace(*q))
				q++;
			if (q >= nl || *q == '#')
				break;
			f[n] = q;
			while (q < nl && !isspace(*q))
				q++;
			fl[n] = q - f[n];
		}
		if (n < 5 || fl[1] != 5 || strncmp(f[1], "/data", 5)) {
			fs_put(&o, p, nl - p);
			fs_put(&o, "\n", 1);
			continue;
		}
		hits++;
		fs_put(&o, "# m0: RAM /data, was: ", 22);
		fs_put(&o, p, nl - p);
		fs_put(&o, "\n", 1);
		start = o;
		fs_put(&o, M0_DATA_DEV " /data ", sizeof(M0_DATA_DEV) + 6);
		fs_put(&o, f[2], fl[2]);
		fs_put(&o, " ", 1);
		fs_list(&o, f[3], fl[3], 0);
		fs_put(&o, " ", 1);
		fs_list(&o, f[4], fl[4], 1);
		/*
		 * Safety: vold must never touch the real userdata or its key in
		 * the writable /metadata. Refuse (keep today's safe reboot) if
		 * any of it survived the rewrite.
		 */
		if (strstr(fs_new + start, "metadata_encryption") ||
		    strstr(fs_new + start, "keydirectory") ||
		    strstr(fs_new + start, "wrappedkey") ||
		    strstr(fs_new + start, "by-name") ||
		    strstr(fs_new + start, "userdata")) {
			note("ramdata: rewritten line still unsafe: %s", fs_new + start);
			return 0;
		}
		fs_put(&o, "\n", 1);
	}
	return hits;
}

/* Sparse image on its own tmpfs, attached to loop M0_LOOP as M0_DATA_DEV. */
static int data_loop(void)
{
	static const char img[] = M0_DATA_DIR "/data.img";
	struct loop_info64 li;
	unsigned int maj, min;
	char b[32], *c;
	int ctl, lfd, ffd, r;

	mkdir(M0_DATA_DIR, 0711);
	if (mount("tmpfs", M0_DATA_DIR, "tmpfs", MS_NOSUID | MS_NODEV,
		  "size=2700m,mode=0711"))
		return note("ramdata: tmpfs: errno %d", errno), -1;
	ffd = open(img, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (ffd < 0 || lseek(ffd, (off_t)(M0_DATA_MB << 20) - 1, SEEK_SET) < 0 ||
	    write(ffd, "", 1) != 1)
		return note("ramdata: image: errno %d", errno), -1;

	mknod("/dev/m0-loop-control", S_IFCHR | 0600, mkdev(10, 237));
	ctl = open("/dev/m0-loop-control", O_RDWR);
	if (ctl < 0)
		return note("ramdata: loop-control: errno %d", errno), -1;
	r = ioctl(ctl, LOOP_CTL_ADD, M0_LOOP);
	if (r < 0 && errno != EEXIST)
		return note("ramdata: LOOP_CTL_ADD: errno %d", errno), -1;
	close(ctl);
	if (slurp("/sys/block/loop250/dev", b, sizeof(b)) <= 0 || !(c = strchr(b, ':')))
		return note("ramdata: no /sys/block/loop250/dev"), -1;
	maj = atoi(b);
	min = atoi(c + 1);
	unlink(M0_DATA_DEV);
	if (mknod(M0_DATA_DEV, S_IFBLK | 0600, mkdev(maj, min)))
		return note("ramdata: mknod %u:%u: errno %d", maj, min, errno), -1;
	lfd = open(M0_DATA_DEV, O_RDWR);
	if (lfd < 0 || ioctl(lfd, LOOP_SET_FD, ffd))
		return note("ramdata: LOOP_SET_FD: errno %d", errno), -1;
	memset(&li, 0, sizeof(li));
	strncpy((char *)li.lo_file_name, img, LO_NAME_SIZE - 1);
	if (ioctl(lfd, LOOP_SET_STATUS64, &li))
		note("ramdata: LOOP_SET_STATUS64: errno %d", errno);
	close(lfd);
	close(ffd);
	note("ramdata: %lu MiB image on loop%d (%u:%u) as %s", M0_DATA_MB,
	     M0_LOOP, maj, min, M0_DATA_DEV);
	return 0;
}

static void data_shim(void)
{
	char b[64];
	ssize_t n;
	int i, f, fd, hits, loop_up;

	if (!ramdata_mode) {
		note("ramdata: off");
		exit(0);
	}
	for (i = 0; i < 600; i++) {	/* 30 s */
		ensure_proc();
		n = slurp("/proc/1/cmdline", b, sizeof(b));
		if (n > 0 && (size_t)n > strlen(b) + 1 &&
		    !strcmp(b + strlen(b) + 1, "second_stage"))
			break;
		usleep(50000);
	}
	if (i == 600) {
		note("ramdata: second-stage init not seen in 30 s");
		exit(0);
	}
	fd = open("/proc/1/ns/mnt", O_RDONLY | O_CLOEXEC);
	if (fd < 0 || setns(fd, CLONE_NEWNS)) {
		note("ramdata: setns: errno %d", errno);
		exit(0);
	}
	close(fd);
	chdir("/");
	for (f = 0, loop_up = 0; f < 4; f++) {
		const char *path = fstab_paths[f];

		if (access(path, F_OK))
			continue;
		n = slurp(path, big, 65536);
		if (n <= 0) {
			note("ramdata: read %s: %d", path, (int)n);
			continue;
		}
		hits = fs_rewrite(n);
		if (!hits) {
			note("ramdata: no /data line in %s", path);
			continue;
		}
		if (!loop_up) {
			if (data_loop())
				exit(0);
			loop_up = 1;
		}
		strcpy(b, M0_DATA_DIR "/fstab.0");
		b[strlen(b) - 1] = '0' + f;
		if (put(b, fs_new) || chmod(b, 0644) ||
		    mount(b, path, NULL, MS_BIND, NULL)) {
			note("ramdata: %s bind: errno %d", path, errno);
			continue;
		}
		note("ramdata: %s: %d /data line(s) now on %s (%s), %d ms after second stage",
		     path, hits, M0_DATA_DEV, ramdata_names[ramdata_mode], i * 50);
		file_to_kmsg("ramdata", path, 80);
	}
	if (!loop_up)
		note("ramdata: no fstab rewritten, /data left alone");
	exit(0);
}

/*
 * Background helper started at the handoff. As soon as Android's property
 * service is up, mark the critical services non-fatal
 * (init.svc_debug.no_fatal.<svc>, read by init before its "exited 4 times
 * before boot completed" reboot to the bootloader), so a crashing keystore2
 * leaves Android running for logcat instead of rebooting.
 */
static void android_helper(void)
{
	int i;

	for (i = 0; i < 1800; i++) {	/* 3 min */
		ensure_proc();
		if (!access("/proc/1/root/dev/socket/property_service", F_OK))
			break;
		usleep(100000);
	}
	if (i == 1800) {
		note("helper: no property service after 3 min");
		exit(0);
	}
	note("helper: property service up after %d.%d s", i / 10, i % 10);
	/*
	 * Android's sh may not run yet (its linker comes from the runtime APEX,
	 * mounted later): retry every second until the property reads back.
	 */
	for (i = 0; i < 240; i++) {
		if (!android_sh("for s in keystore2 vold servicemanager hwservicemanager "
				"vndservicemanager apexd ueventd zygote zygote64 "
				"surfaceflinger system_server logd lmkd; do "
				"setprop init.svc_debug.no_fatal.$s true; done; "
				/*
				 * vold's boot-complete checkpoint commit calls
				 * IBootControl::markBootSuccessful, a GPT write the
				 * guard refuses; the failure makes system_server
				 * reboot ("Checkpoint commit failed"). Skip the
				 * commit so nothing is written and Android stays up.
				 */
				"setprop persist.vold.dont_commit_checkpoint 1; "
				"[ \"$(getprop init.svc_debug.no_fatal.keystore2)\" = true ]",
				30))
			break;
		sleep(1);
	}
	note("helper: no_fatal %s after %d tries", i < 240 ? "set" : "NOT set", i + 1);
	out("m0-helper: no_fatal %s after %d tries\n", i < 240 ? "set" : "NOT set", i + 1);
	android_sh("grep -a -o 'init.svc_debug[a-z_.]*' /system/bin/init | sort -u | "
		   "sed 's/^/m0-helper: init has /'", 30);
	/*
	 * The OPLUS fingerprint HAL needs a /proc fp-type node this kernel
	 * lacks, so it never registers; with the feature declared,
	 * FingerprintService asks hwservicemanager for it every ~1.5 s, and
	 * each lazy-start request makes init and logd busy (setup wizard ANRs).
	 * Hide the feature from system_server: an empty permissions file
	 * bind-mounted over the odm one before zygote starts (RAM only).
	 */
	android_sh("F=/odm/etc/permissions/android.hardware.fingerprint.xml; "
		   "i=0; while [ ! -e $F ] && [ $i -lt 600 ]; do sleep 0.05; "
		   "i=$((i+1)); done; "
		   "echo '<permissions/>' > /dev/m0nofp.xml; chmod 644 /dev/m0nofp.xml; "
		   "mount -o bind /dev/m0nofp.xml $F; "
		   "echo \"m0-helper: fingerprint feature hidden rc=$? i=$i "
		   "zygote=$(getprop init.svc.zygote) $(head -c 20 $F)\" > /dev/kmsg", 0);
	/*
	 * Sensors: the RAM /data has none of the files the sensor services
	 * expect. Same steps as boards/common/dlkm-loader/service.sh: the kernel
	 * has its own qrtr name server, copy the vendor scripts, allow the
	 * discovery and start whatever stopped in the meantime.
	 */
	android_sh("L(){ echo \"m0-sns: $*\" > /dev/kmsg; }; "
		   "stop vendor.qrtr-ns; i=0; "
		   "while [ ! -d /data/vendor ] && [ $i -lt 600 ]; do "
		   "sleep 0.1; i=$((i+1)); done; "
		   "D=/data/vendor/sensors/scripts; mkdir -p $D; "
		   "cp -f /vendor/etc/sensors/scripts/* $D/; "
		   "chown -R system:system /data/vendor/sensors; "
		   "chmod 755 $D; chmod 660 $D/*; "
		   "setprop persist.vendor.sensors.allow_non_default_discovery true; "
		   "L \"$(ls $D | wc -l) scripts after $i polls\"; i=0; "
		   "while [ $i -lt 25 ]; do [ -e /dev/adsprpc-smd ] && "
		   "[ -e /dev/sdsprpc-smd ] && [ -e /dev/sensors ] && break; "
		   "sleep 1; i=$((i+1)); done; "
		   "L \"$(ls /dev/sensors /dev/*sprpc-smd 2>&1 | tr '\\n' ' ') after $i s\"; "
		   "for s in vendor.sensors vendor.sensors-hal-2-0-multihal; do "
		   "t=$(getprop init.svc.$s); L \"$s [$t]\"; "
		   "[ \"$t\" = stopped ] && setprop ctl.start $s; done", 0);
	/*
	 * WLAN (QCA6390, ath11k_pci): its probe at boot finds no firmware, as
	 * /vendor is not mounted yet. Once the SLPI block has added the modem
	 * partition to the search path, find the vendor (cnss) firmware, link
	 * it under the names ath11k asks for (/dev/m0fw/ath11k/QCA6390/
	 * hw2.0/{amss,m3,board,regdb}.bin), add /dev/m0fw to the path and
	 * bind the device. The BDF is re-picked from the board id the chip
	 * reports (cnss naming: bdwlan.eXX, bdwlan.elf for 0xff). Then copy
	 * the Wi-Fi lines of logcat to the kernel log.
	 */
	android_sh("L(){ echo \"m0-wifi: $*\" > /dev/kmsg; }; "
		   "P=/sys/module/firmware_class/parameters/path; i=0; "
		   "while [ ! -s $P ] && [ $i -lt 900 ]; do "
		   "sleep 0.2; i=$((i+1)); done; "
		   "L \"fw path [$(cat $P)] after $i polls\"; "
		   "S='/mnt/m0fw/image /vendor/firmware_mnt/image /vendor/firmware /odm/firmware "
		   "/odm/vendor/firmware /vendor/etc/wifi'; "
		   "find $S -maxdepth 3 2>/dev/null | grep -i -E "
		   "'/(amss[^/]*|m3[^/]*|bdwlan[^/]*|regdb[^/]*|wlanmdsp[^/]*)$' | "
		   "head -60 | while read f; do L \"has $f $(stat -L -c %s $f)\"; done; "
		   "pick(){ for n in \"$@\"; do "
		   "f=$(find $S -maxdepth 3 -name \"$n\" 2>/dev/null | head -1); "
		   "[ -n \"$f\" ] && { echo $f; return; }; done; }; "
		   "D=/dev/m0fw/ath11k/QCA6390/hw2.0; mkdir -p $D; "
		   "A=$(pick amss20.bin amss.bin 'amss*.bin'); M=$(pick m3.bin 'm3*.bin'); "
		   "B=$(pick bdwlan.elf 'bdwlan.e*' bdwlan.bin 'bdwlan*'); R=$(pick regdb.bin); "
		   "L \"pick amss=$A m3=$M bdf=$B regdb=$R\"; "
		   "[ -n \"$A\" ] && ln -sf $A $D/amss.bin; [ -n \"$M\" ] && ln -sf $M $D/m3.bin; "
		   "[ -n \"$B\" ] && ln -sf $B $D/board.bin; [ -n \"$R\" ] && ln -sf $R $D/regdb.bin; "
		   "grep -q m0fw $P || echo \"$(cat $P),/dev/m0fw\" > $P; "
		   "L \"fw path now [$(cat $P)]\"; W=; "
		   "for d in /sys/bus/pci/devices/*; do [ -e $d/vendor ] || continue; "
		   "k=$(readlink $d/driver); "
		   "L \"pci ${d##*/} $(cat $d/vendor):$(cat $d/device) drv=${k##*/}\"; "
		   "[ \"$(cat $d/vendor):$(cat $d/device)\" = 0x17cb:0x1101 ] && W=${d##*/}; done; "
		   "if [ -z \"$W\" ]; then L 'no QCA6390 on PCI'; "
		   "ls /sys/bus/platform/drivers/pwrseq-qcom-wcn "
		   "/sys/bus/platform/drivers/pci-pwrctrl-pwrseq 2>&1 | "
		   "while read l; do L \"drv $l\"; done; else "
		   "B0=/sys/bus/pci/drivers/ath11k_pci; "
		   "bnd(){ [ -e /sys/bus/pci/devices/$W/driver ] && echo $W > $B0/unbind; "
		   "echo $W > $B0/bind; L \"bind $W rc=$?\"; j=0; "
		   "while [ ! -e /sys/class/net/wlan0 ] && [ $j -lt 60 ]; do "
		   "sleep 0.5; j=$((j+1)); done; "
		   "L \"wlan0 $(ls /sys/class/net | tr '\\n' ' ') after $j\"; }; "
		   "bnd; id=$(dmesg | grep -o 'board_id 0x[0-9a-f]*' | tail -1 | cut -d' ' -f2); "
		   "L \"board_id=$id bdf=$(readlink $D/board.bin)\"; "
		   "if [ -n \"$id\" ]; then "
		   "if [ $((id)) -eq 255 ]; then e=bdwlan.elf; "
		   "elif [ $((id)) -lt 255 ]; then e=$(printf 'bdwlan.e%02x' $((id))); "
		   "else e=$(printf 'bdwlan%02x.e%02x' $((id>>8&255)) $((id&255))); fi; "
		   "F=$(pick $e); L \"board file for $id: $e -> ${F:-none}\"; "
		   "if [ -n \"$F\" ] && [ \"$F\" != \"$(readlink $D/board.bin)\" ]; then "
		   "ln -sf $F $D/board.bin; bnd; fi; fi; fi; "
		   "c=0; logcat -v brief 2>/dev/null | while read l; do case \"$l\" in "
		   /* logd mirrors kmsg into logcat: skip our own lines */
		   "*m0-wifi*) ;; "
		   "*[Ww]ifi*|*WIFI*|*[Ww]lan*|*upplicant*|*wificond*|*nl80211*|*ath11k*) "
		   "echo \"m0-wifilog: $l\" > /dev/kmsg; c=$((c+1)); "
		   "[ $c -gt 500 ] && break;; esac; done", 0);
	/*
	 * Test runs: no system suspend (it drops the serial gadget) and no
	 * screen timeout; log the touch irq count whenever it changes.
	 */
	android_sh("echo m0-test > /sys/power/wake_lock; "
		   "while [ \"$(getprop sys.boot_completed)\" != 1 ]; do sleep 1; done; "
		   "svc power stayon true; settings put system screen_off_timeout 1800000; "
		   "echo \"m0-helper: boot completed, stay-on set\" > /dev/kmsg; "
		   /* Nothing's log collector runs at ~150% CPU (RAM /data only) */
		   "pm disable-user --user 0 com.nothing.logkit >/dev/null 2>&1 && "
		   "echo 'm0-helper: com.nothing.logkit disabled' > /dev/kmsg; "
		   /* fresh RAM /data starts with Wi-Fi off; FRP needs it on */
		   "cmd wifi set-wifi-enabled enabled; "
		   "echo \"m0-helper: wifi $(cmd wifi status 2>&1 | head -1)\" > /dev/kmsg; o=; "
		   "mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null; "
		   "while :; do n=$(grep -i -E 'ft8719|ft5x06|edt' /proc/interrupts | "
		   "tr -s ' ' | cut -d' ' -f2-10)\" int:$(grep -m1 'gpio39 ' "
		   "/sys/kernel/debug/gpio | tr -s ' ' | cut -d' ' -f3-5)\"; "
		   "[ \"$n\" != \"$o\" ] && echo \"m0-touch: irq $n\" > /dev/kmsg; "
		   "o=$n; sleep 2; done", 0);
	/*
	 * Display freeze hunt: from SurfaceFlinger start, log the SDE core irq
	 * counters every 5 s for 10 min (frame-done/pp-done stopping while
	 * the TE counter runs shows the stall).
	 */
	android_sh("mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null; "
		   "while ! pidof surfaceflinger >/dev/null; do sleep 1; done; "
		   "F=$(find /sys/kernel/debug/dri -name core_irq | head -1); "
		   "echo \"m0-irq: surfaceflinger up, $F\" > /dev/kmsg; "
		   "sleep 2; cat $F | while read l; do echo \"m0-irqmap: $l\" > /dev/kmsg; done; c=0; "
		   "while [ $c -lt 120 ]; do "
		   "echo \"m0-irq: $(cut -d' ' -f1,2 $F | sed 's/idx://;s/irq://' | "
		   "tr '\\n' '|')\" > /dev/kmsg; c=$((c+1)); sleep 5; done", 0);
	/* Stream logcat for the rest of the boot (a reboot can't lose it). */
	android_sh("logcat -b all -v threadtime; while :; do sleep 2; "
		   "logcat -b all -v threadtime -T 1; done", 0);
	exit(0);
}

/*
 * "mods": load the out-of-tree modules the build put in /m0mod. Run it before
 * "android": the device nodes then exist when ueventd sets their modes, and
 * the camera and codec HALs find them. A command of its own, so that a module
 * that crashes can be left out of the next boot.
 */
static void cmd_mods(void)
{
	static const char *const mods[] = { "msm-vidc", "camera" };
	char path[64];
	int fd, i;

	if (handed_off) {
		out("mods: only before \"android\"\n");
		return;
	}
	for (i = 0; i < 2; i++) {
		snprintf(path, sizeof(path), "/m0mod/%s.ko", mods[i]);
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			out("mods: %s: errno %d\n", path, errno);
			continue;
		}
		note("mods: loading %s", mods[i]);
		if (syscall(__NR_finit_module, fd, "", 0) < 0) {
			note("mods: %s: errno %d", mods[i], errno);
			out("mods: %s: errno %d\n", mods[i], errno);
		} else {
			note("mods: %s loaded", mods[i]);
			out("mods: %s loaded\n", mods[i]);
		}
		close(fd);
	}
}

static void cmd_android(int dry, int follow)
{
	static char *argv[] = { "/init", NULL };
	static char *envp[] = { "PATH=/system/bin:/system/xbin", NULL };
	struct stat st;
	int p[2], left;
	pid_t pid;
	char c = 0;

	if (handed_off) {
		out("android: already handed over\n");
		return;
	}
	if (stat("/init", &st) || !S_ISREG(st.st_mode)) {
		out("android: no /init (boot image without the stock ramdisk?)\n");
		return;
	}
	if (guard()) {
		out("android: guard failed, not starting Android init\n");
		return;
	}
	if (dry) {
		out("android: dry run, stopping here (devices stay read-only)\n");
		return;
	}

	/*
	 * Child: own mount namespace, keeps the shell. Parent (PID 1): drops
	 * every mount (first-stage init moves all mounts under the new root and
	 * aborts if one fails), then becomes Android init. SELinux enforcing
	 * will most likely cut the child off once the policy loads.
	 */
	if (pipe(p)) {
		out("android: pipe: errno %d\n", errno);
		return;
	}
	pid = fork();
	if (pid < 0) {
		out("android: fork: errno %d\n", errno);
		close(p[0]);
		close(p[1]);
		return;
	}
	if (pid == 0) {
		close(p[0]);
		if (unshare(CLONE_NEWNS))
			note("handoff: shell unshare: errno %d (mounts go away)", errno);
		/* Keep PID 1's unmounts (it drops /proc before /init) out of here. */
		else if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
			note("handoff: shell mounts private: errno %d", errno);
		handed_off = 1;
		c = 1;
		write(p[1], &c, 1);
		close(p[1]);
		note("handoff: shell continues as pid %d", getpid());
		out("android: starting /init; this shell stays (until SELinux)\n");
		if (fork() == 0)
			data_shim();
		if (fork() == 0)
			android_helper();
		if (follow && follow_pid <= 0) {
			follow_pid = fork();
			if (follow_pid == 0) {
				follow_kmsg();
				exit(0);
			}
		}
		return;
	}
	close(p[1]);
	read(p[0], &c, 1);
	close(p[0]);

	if (sh_in >= 0)
		close(sh_in);
	sh_in = sh_out = -1;
	left = unmount_ours(1);
	if (slurp("/proc/mounts", big, 4096) > 0)
		note("handoff: mounts left: %s", big);
	if (umount2("/proc", MNT_DETACH))
		left++;
	note("handoff: %d mounts could not be removed; exec /init", left);
	execve(argv[0], argv, envp);
	note("handoff: exec /init: errno %d; PID 1 idles", errno);
	for (;;)
		sleep(3600);
}

static void cmd_help(void)
{
	out("commands:\n"
	    "  dmesg                  kernel log\n"
	    "  cat <file>             print a file\n"
	    "  ls [dir]               list a directory\n"
	    "  write <file> <text>    write text to a file (sysfs, configfs)\n"
	    "  mount                  show mounts\n"
	    "  mount <type> <dev> <dir> [ro]\n"
	    "  mkdir <dir>\n"
	    "  deferred               devices still waiting to probe\n"
	    "  parts                  /proc/partitions\n"
	    "  blk                    block devices with partition names, ro\n"
	    "  xd <file> <off> <len>  hex dump (len <= 4096; 0x.. or decimal)\n"
	    "  crc <file> <off> <len> crc32 (zlib) of a range\n"
	    "  pstore                 list /sys/fs/pstore\n"
	    "  uptime | sync | help\n"
	    "  reboot [bootloader|recovery|...]\n"
	    "  poweroff\n"
	    "  guard                  make all but metadata/super read-only,\n"
	    "                         check it (no undo until reboot)\n"
	    "  ramdata [off|fbe|plain] /data for android: RAM image (FBE or not) or none\n"
	    "  mods                   before android: load the video and camera\n"
	    "                         modules\n"
	    "  android [dry|follow]   guard, then hand PID 1 to the stock /init;\n"
	    "                         dry = guard and checks only, follow = the\n"
	    "                         shell then streams the kernel log\n"
	    "  asys <cmd line>        after android: run it with Android's sh in\n"
	    "                         init's mount namespace (300 s limit)\n"
	    "  abg <cmd line>         the same in the background\n"
	    "  follow                 stream the kernel log (no handoff)\n"
	    "  quiet                  stop the kernel log stream of \"follow\"\n"
	    "  exec <path> [args]     replace this init, no guard (don't use\n"
	    "                         for /init)\n");
}

static void cmd_exec(char **argv)
{
	static char *envp[] = { "PATH=/sbin:/system/bin:/bin", NULL };

	/* Stock Android init only through the guard. */
	if (!strcmp(argv[0], "/init") || !strncmp(argv[0], "/system/bin/init", 16)) {
		out("exec: use \"android\" for Android init\n");
		return;
	}
	note("exec %s", argv[0]);
	execve(argv[0], argv, envp);
	out("exec %s: errno %d\n", argv[0], errno);
}

static void run_cmd(char *line)
{
	char *argv[MAXARGS];
	int argc, err;

	reap();

	/* "asys/abg <command line>": the rest of the line goes to Android's sh. */
	if (!strncmp(line, "asys ", 5)) {
		android_sh(line + 5, 300);
		return;
	}
	if (!strncmp(line, "abg ", 4)) {
		android_sh(line + 4, 0);
		return;
	}
	/* "follow": stream the kernel log now, without the Android handoff. */
	if (!strcmp(line, "follow")) {
		if (follow_pid > 0) {
			out("follow: already running\n");
			return;
		}
		follow_pid = fork();
		if (follow_pid == 0) {
			follow_kmsg();
			exit(0);
		}
		return;
	}
	if (!strcmp(line, "quiet")) {
		if (follow_pid > 0 && !kill(follow_pid, SIGKILL))
			out("quiet: kernel log follower stopped\n");
		follow_pid = 0;
		return;
	}

	/* "write <file> <text>": keep the text, spaces included. */
	if (!strncmp(line, "write ", 6)) {
		char *f = line + 6, *t;

		while (*f == ' ')
			f++;
		t = strchr(f, ' ');
		if (!t) {
			out("usage: write <file> <text>\n");
			return;
		}
		*t++ = 0;
		err = put(f, t);
		if (err)
			out("write %s: errno %d\n", f, -err);
		return;
	}

	argc = split(line, argv);
	if (!argc)
		return;

	if (!strcmp(argv[0], "help") || !strcmp(argv[0], "?"))
		cmd_help();
	else if (!strcmp(argv[0], "dmesg"))
		cmd_dmesg();
	else if (!strcmp(argv[0], "cat") && argc > 1) {
		for (int i = 1; i < argc; i++)
			if ((err = cat_fd(sh_out, argv[i])))
				out("cat %s: errno %d\n", argv[i], -err);
	} else if (!strcmp(argv[0], "ls"))
		cmd_ls(argc > 1 ? argv[1] : ".");
	else if (!strcmp(argv[0], "mount") && argc == 1)
		cat_fd(sh_out, "/proc/mounts");
	else if (!strcmp(argv[0], "mount") && argc >= 4) {
		unsigned long fl = (argc > 4 && !strcmp(argv[4], "ro")) ? MS_RDONLY : 0;

		mkdir(argv[3], 0755);
		if (mount(argv[2], argv[3], argv[1], fl, NULL))
			out("mount: errno %d\n", errno);
	} else if (!strcmp(argv[0], "mkdir") && argc > 1) {
		if (mkdir(argv[1], 0755))
			out("mkdir: errno %d\n", errno);
	} else if (!strcmp(argv[0], "deferred"))
		cat_fd(sh_out, "/sys/kernel/debug/devices_deferred");
	else if (!strcmp(argv[0], "parts"))
		cat_fd(sh_out, "/proc/partitions");
	else if (!strcmp(argv[0], "blk"))
		cmd_blk();
	else if (!strcmp(argv[0], "xd") && argc == 4)
		cmd_xd(argv);
	else if (!strcmp(argv[0], "crc") && argc == 4)
		cmd_crc(argv);
	else if (!strcmp(argv[0], "guard"))
		guard();
	else if (!strcmp(argv[0], "mods"))
		cmd_mods();
	else if (!strcmp(argv[0], "ramdata") && argc <= 2) {
		for (err = 0; argc == 2 && err < 3; err++)
			if (!strcmp(argv[1], ramdata_names[err]))
				ramdata_mode = err;
		out("ramdata: %s\n", ramdata_names[ramdata_mode]);
	} else if (!strcmp(argv[0], "android") && argc == 1)
		cmd_android(0, 0);
	else if (!strcmp(argv[0], "android") && argc == 2 && !strcmp(argv[1], "dry"))
		cmd_android(1, 0);
	else if (!strcmp(argv[0], "android") && argc == 2 && !strcmp(argv[1], "follow"))
		cmd_android(0, 1);
	else if (!strcmp(argv[0], "pstore"))
		cmd_ls("/sys/fs/pstore");
	else if (!strcmp(argv[0], "uptime"))
		cat_fd(sh_out, "/proc/uptime");
	else if (!strcmp(argv[0], "sync"))
		do_sync();
	else if (!strcmp(argv[0], "reboot"))
		cmd_reboot(argc > 1 ? argv[1] : NULL);
	else if (!strcmp(argv[0], "poweroff")) {
		note("poweroff");
		do_sync();
		reboot(LINUX_REBOOT_CMD_POWER_OFF);
		out("poweroff: errno %d\n", errno);
	} else if (!strcmp(argv[0], "exec") && argc > 1)
		cmd_exec(argv + 1);
	else if (!strcmp(argv[0], "exit") && !pid1)
		exit(0);
	else
		out("%s: unknown or missing argument (try help)\n", argv[0]);
}

static void shell(const char *dev)
{
	char line[512];
	int fails = 0;

	for (;;) {
		if (dev) {
			sh_in = open(dev, O_RDWR | O_NOCTTY);
			if (sh_in < 0) {
				/* After the handoff: Android owns /dev and SELinux. */
				if (handed_off && ++fails >= 5) {
					note("shell: %s gone after handoff, exiting", dev);
					exit(0);
				}
				note("shell: open %s: errno %d, retry in 2 s", dev, errno);
				sleep(2);
				continue;
			}
			sh_out = sh_in;
		}
		lfill = 0;
		out("\nRMX3371 debug-init (kernel 6.18). Type help.\n");
		for (;;) {
			out("m0# ");
			if (!get_line(line, sizeof(line)))
				break;
			run_cmd(line);
		}
		/* EOF: cable unplugged (tty hangup) or stdin closed. */
		if (!dev)
			return;
		if (handed_off && ++fails >= 5) {
			note("shell: %s keeps failing after handoff, exiting", dev);
			exit(0);
		}
		close(sh_in);
		sh_in = sh_out = -1;
		sleep(1);
	}
}

/*
 * Pet the hardware watchdog (qcom-wdt, /dev/watchdog0).
 *
 * The bootloader arms the SoC WDT before handing over, and nothing in M0
 * opens the device, so the timer keeps running against its boot-time
 * timeout. Earlier RAM boots ended in a warm reset after roughly two
 * minutes with nothing in the logs, which fits that timer expiring.
 * Opening the device here and pinging it every few seconds keeps the
 * board alive while the shell is up; the shell runs on the console and
 * can block for a long time, so this lives in its own process.
 *
 * WDIOC_KEEPALIVE (= 0x80045705) is the standard watchdog core ioctl.
 * When there is no watchdog device this is a no-op.
 */
#define WDIOC_KEEPALIVE		0x80045705

static void wdt_keepalive(void)
{
	int fd, i, secs = 0;

	for (i = 0; i < 200; i++) {
		fd = open("/dev/watchdog", O_WRONLY | O_CLOEXEC);
		if (fd < 0)
			fd = open("/dev/watchdog0", O_WRONLY | O_CLOEXEC);
		if (fd >= 0)
			break;
		/* wdt probes after the shell starts: keep looking for ~40 s. */
		usleep(200000);
	}
	if (fd < 0) {
		note("wdt: no /dev/watchdog, not petted");
		exit(0);
	}
	note("wdt: opened, pinging every 5 s");
	for (;;) {
		if (ioctl(fd, WDIOC_KEEPALIVE, 0) < 0) {
			note("wdt: keepalive failed, errno %d", errno);
			exit(0);
		}
		if (secs % 300 == 0 && secs)
			note("wdt: alive %d s", secs);
		sleep(5);
		secs += 5;
	}
}

int main(void)
{
	struct utsname u;
	char tty[32], cmdline[512];
	int port, dev_err;

	pid1 = getpid() == 1;

	if (!pid1) {
		/* Test mode on a PC: shell on stdin/stdout, log to stderr. */
		kmsg = 2;
		sh_in = 0;
		sh_out = 1;
		shell(NULL);
		return 0;
	}

	/* devtmpfs first: /dev/kmsg and /dev/null live there. */
	mkdir("/dev", 0755);
	dev_err = mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) ? errno : 0;
	guard_fds();
	kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	note("start, pid 1");
	note("mount devtmpfs on /dev: %s %d", dev_err ? "errno" : "ok", dev_err);
	mount_all();
	/* USB first: the shell is the only debug channel, so nothing that can
	 * block (firmware mounts, remoteproc starts, MHI rebind) may run ahead
	 * of it. */
	port = setup_gadget();
	fw_bringup();
	modem_rebind();

	if (!uname(&u))
		note("kernel %s %s", u.release, u.version);
	if (slurp("/proc/cmdline", cmdline, sizeof(cmdline)) > 0)
		note("cmdline: %s", cmdline);

	file_to_kmsg("deferred", "/sys/kernel/debug/devices_deferred", 40);
	file_to_kmsg("partitions", "/proc/partitions", 40);
	note("pstore: see /sys/fs/pstore after the next warm reset");

	if (fork() == 0)
		wdt_keepalive();

	if (port >= 0) {
		snprintf(tty, sizeof(tty), "/dev/ttyGS%d", port);
		note("shell on %s", tty);
		shell(tty);
	}

	/* No USB serial: shell on the console (UART) if there is one. */
	note("no USB serial; shell on /dev/console");
	shell("/dev/console");

	for (;;)
		sleep(3600);
	return 0;
}
