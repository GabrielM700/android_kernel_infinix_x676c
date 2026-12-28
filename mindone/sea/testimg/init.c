// SPDX-License-Identifier: GPL-2.0
/*
 * Bring-up /init: loads the board modules, logs to the kernel buffer (kept by
 * ramoops), then reboots. It never mounts or writes any block device.
 */
static void say(int fd, const char *a, const char *b, int n)
{
	char line[256];
	int len = snprintf(line, sizeof(line), "SEATEST: %s %s %d\n", a, b, n);

	write(fd, line, len);
}

static void dump(int log, const char *path)
{
	char buf[4096], *s, *e;
	int fd = open(path, O_RDONLY), n;

	if (fd < 0)
		return say(log, "cannot open", path, errno);
	say(log, "---", path, 0);
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;
	buf[n] = 0;
	for (s = buf; (e = strchr(s, '\n')); s = e + 1) {
		*e = 0;
		say(log, "|", s, 0);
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

	/* reboot before regulator_init_complete() (30 s) turns rails off */
	for (i = 0; i < 5; i++)
		sleep(1);
	dump(log, "/proc/partitions");
	dump(log, "/sys/kernel/debug/devices_deferred");
	say(log, "done", "rebooting", 0);
	sleep(2);
	reboot(LINUX_REBOOT_CMD_RESTART);
	return 0;
}
