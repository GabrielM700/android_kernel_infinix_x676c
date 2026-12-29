// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up /init: loads the board modules, logs to the kernel buffer (kept by
 * ramoops), then reboots. It never mounts or writes any block device.
 */
#ifndef WAIT_SECS
#define WAIT_SECS 10	/* let UFS finish its scan */
#endif
#ifndef SHOW_SECS
#define SHOW_SECS 300	/* time to copy LOG.TXT */
#endif

static void say(int fd, const char *a, const char *b, int n)
{
	char line[256];
	int len = snprintf(line, sizeof(line), "SEATEST: %s %s %d\n", a, b, n);

	write(fd, line, len);
}

static char buf[32768];

/* Print the lines of @path that contain @want (all of them if NULL). */
static int dump(int log, const char *path, const char *want, int quiet)
{
	char *s, *e;
	int fd = open(path, O_RDONLY), n, len = 0, hits = 0;

	if (fd < 0) {
		say(log, "cannot open", path, errno);
		return 0;
	}
	while (len < (int)sizeof(buf) - 1 &&
	       (n = read(fd, buf + len, sizeof(buf) - 1 - len)) > 0)
		len += n;
	close(fd);
	buf[len] = 0;
	for (s = buf; (e = strchr(s, '\n')); s = e + 1) {
		*e = 0;
		if (want && !strstr(s, want))
			continue;
		if (!quiet || hits < quiet)
			say(log, "|", s, 0);
		hits++;
	}
	return hits;
}

/* driver symlink present means the device was bound */
static void bound(int log, const char *what, const char *dev)
{
	char path[160];
	int r;

	snprintf(path, sizeof(path), "/sys/bus/platform/devices/%s/driver", dev);
	r = syscall(__NR_faccessat, AT_FDCWD, path, 0);
	say(log, r ? "RESULT FAIL" : "RESULT OK  ", what, 0);
}

/*
 * Export the kernel log to the PC as a read-only USB drive. log.img is a FAT
 * image holding one contiguous LOG.TXT; its data starts at LOG_OFFSET.
 */
#define IMG		"/sea/log.img"
#define GADGET		"/config/usb_gadget/g"
#define LOG_SIZE	(2 << 20)

static int put(int log, const char *path, const char *val)
{
	int fd = open(path, O_WRONLY), r = -1;

	if (fd >= 0) {
		r = write(fd, val, strlen(val));
		close(fd);
	}
	if (r < 0)
		say(log, "write failed", path, errno);
	return r < 0;
}

static void save_log(int log)
{
	char *mem = malloc(LOG_SIZE);
	int fd, n, off = 0, r = 0;

	fd = open(IMG, O_WRONLY);
	if (!mem || fd < 0) {
		say(log, "cannot save log", IMG, errno);
		return;
	}
	n = syscall(__NR_syslog, 3 /* READ_ALL */, mem, LOG_SIZE);
	lseek(fd, LOG_OFFSET, SEEK_SET);
	while (off < n && (r = write(fd, mem + off, n - off)) > 0)
		off += r;
	close(fd);
	free(mem);
	say(log, "log bytes saved", IMG, off);
}

static void udc_name(char *out, int size)
{
	char ents[1024];
	int fd = open("/sys/class/udc", O_RDONLY | O_DIRECTORY), n, i;

	out[0] = 0;
	if (fd < 0)
		return;
	n = getdents64(fd, (void *)ents, sizeof(ents));
	close(fd);
	for (i = 0; i < n;) {
		struct linux_dirent64 *d = (void *)(ents + i);

		if (d->d_name[0] != '.')
			strlcpy(out, d->d_name, size);
		i += d->d_reclen;
	}
}

/* one line per USB supply: is it on, and at what voltage */
static void rails(int log)
{
	char path[96], name[40], st[80];
	int i, fd, n;

	for (i = 0; i < 64; i++) {
		snprintf(path, sizeof(path), "/sys/class/regulator/regulator.%d/name", i);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, name, sizeof(name) - 1);
		close(fd);
		if (n <= 1)
			continue;
		name[n - 1] = 0;
		if (strcmp(name, "vusb") && strcmp(name, "va12") &&
		    strcmp(name, "vio18"))
			continue;
		snprintf(path, sizeof(path), "/sys/class/regulator/regulator.%d/state", i);
		fd = open(path, O_RDONLY);
		n = fd < 0 ? 0 : read(fd, st, sizeof(st) - 1);
		close(fd);
		st[n > 0 ? n - 1 : 0] = 0;
		say(log, name, st, 0);
	}
}

static void usb_drive(int log)
{
	static char udc[64], state[80];
	int i;

	udc_name(udc, sizeof(udc));
	say(log, udc[0] ? "RESULT OK   usb controller" :
	    "RESULT FAIL usb controller", udc, 0);
	rails(log);
	save_log(log);
	if (!udc[0])
		return;
	mkdir("/config", 0755);
	mount("configfs", "/config", "configfs", 0, 0);
	mkdir(GADGET, 0755);
	put(log, GADGET "/idVendor", "0x1d6b");
	put(log, GADGET "/idProduct", "0x0104");
	mkdir(GADGET "/strings/0x409", 0755);
	put(log, GADGET "/strings/0x409/manufacturer", "sea");
	put(log, GADGET "/strings/0x409/product", "sea 6.18 log");
	put(log, GADGET "/strings/0x409/serialnumber", "sea618");
	mkdir(GADGET "/functions/mass_storage.0", 0755);
	put(log, GADGET "/functions/mass_storage.0/lun.0/ro", "1");
	put(log, GADGET "/functions/mass_storage.0/lun.0/removable", "1");
	put(log, GADGET "/functions/mass_storage.0/lun.0/file", IMG);
	mkdir(GADGET "/configs/c.1", 0755);
	symlink(GADGET "/functions/mass_storage.0", GADGET "/configs/c.1/ms");
	if (put(log, GADGET "/UDC", udc))
		return;
	say(log, "USB drive exported, connect the PC", udc, 0);
	snprintf(state, sizeof(state), "/sys/class/udc/%s/state", udc);
	for (i = 0; i < 8; i++) {
		sleep(3);
		dump(log, state, NULL, 0);
	}
}

int main(void)
{
	static char list[2048];
	char path[160], *s, *e;
	int log, fd, n, i;

	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	/* GKI has no devtmpfs: create the one node we need */
	mount("tmpfs", "/dev", "tmpfs", 0, 0);
	mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
	mount("proc", "/proc", "proc", 0, 0);
	mount("sysfs", "/sys", "sysfs", 0, 0);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, 0);
	/* lift the /dev/kmsg rate limit, or most of our lines are dropped */
	fd = open("/proc/sys/kernel/printk_devkmsg", O_WRONLY);
	write(fd, "on\n", 3);
	close(fd);
	log = open("/dev/kmsg", O_WRONLY);
	say(log, "init", "started", 0);

	fd = open("/sea/modules.load", O_RDONLY);
	n = fd < 0 ? 0 : read(fd, list, sizeof(list) - 1);
	if (n < 0)
		n = 0;
	list[n] = 0;
	for (s = list; (e = strchr(s, '\n')); s = e + 1) {
		*e = 0;
		snprintf(path, sizeof(path), "/sea/%s", s);
		fd = open(path, O_RDONLY);
		if (fd < 0) {
			say(log, "missing", s, errno);
			continue;
		}
		say(log, "loading", s, 0);
		n = syscall(__NR_finit_module, fd, "", 0);
		say(log, "loaded", s, n < 0 ? errno : 0);
		close(fd);
		sleep(1);
	}

	for (i = 0; i < WAIT_SECS; i++)
		sleep(1);
	dump(log, "/sys/kernel/debug/devices_deferred", NULL, 12);
	say(log, "======", "summary", 0);
	bound(log, "clocks topckgen", "10000000.topckgen");
	bound(log, "clocks apmixed", "1000c000.apmixed");
	bound(log, "clocks infracfg", "10001000.infracfg_ao");
	bound(log, "pinctrl", "10005000.pinctrl");
	bound(log, "watchdog", "10007000.toprgu");
	bound(log, "pwrap", "1000d000.pwrap");
	bound(log, "pmic", "1000d000.pwrap:mt6358-pmic");
	bound(log, "ufs phy", "11cc0000.phy");
	bound(log, "ufs", "11270000.ufshci");
	n = dump(log, "/proc/partitions", " sd", 6);
	say(log, "RESULT", "sd* disks and partitions:", n);
	bound(log, "usb phy", "11ca0000.usb-phy");
	bound(log, "usb", "11200000.usb0");
	usb_drive(log);
	for (i = 0; i < SHOW_SECS; i++)
		sleep(1);
	say(log, "done", "rebooting", 0);
	sleep(2);
	reboot(LINUX_REBOOT_CMD_RESTART);
	return 0;
}
