// SPDX-License-Identifier: GPL-2.0
/*
 * Wrapper around the phone's own first stage init (renamed /init.real).
 *
 * 1. loads the 6.18 modules;
 * 2. fills two RAM disks: ram0 becomes /data, ram1 becomes /metadata;
 * 3. forks a log collector living in its own mount namespace;
 * 4. runs the real init.
 *
 * The collector replaces the vendor fstab with one that only uses RAM disks
 * for writable data, later exports dmesg + logcat as a USB drive, and from the
 * second export on also offers a root shell on a USB serial port. The
 * kernel (CONFIG_ARM64_SEA_BRINGUP) refuses every write to the storage.
 */
#include <linux/sched.h>
#include <linux/mount.h>

#define VFSTAB		"/vendor/etc/fstab.mt6781"
#define LOG_MAX		(16 << 20)
#define GIVE_UP		1800

static int klog = -1;
static char io[65536];

static void say(const char *a, const char *b, int n)
{
	char line[256];
	int len = snprintf(line, sizeof(line), "SEATEST: %s %s %d\n", a, b, n);

	write(klog, line, len);
}

static int now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static int put(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY), r = -1;

	if (fd >= 0) {
		r = write(fd, val, strlen(val));
		close(fd);
	}
	if (r < 0)
		say("write failed", path, errno);
	return r < 0;
}

static void copy_fd(int in, int out)
{
	int n;

	while ((n = read(in, io, sizeof(io))) > 0)
		write(out, io, n);
}

static void copy(const char *from, const char *to)
{
	int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT, 0644);

	if (in < 0 || out < 0)
		say("copy failed", from, errno);
	else
		copy_fd(in, out);
	close(in);
	close(out);
}

static void load_modules(void)
{
	static char list[4096];
	char path[160], *s, *e;
	int fd = open("/sea/modules.load", O_RDONLY), n, pid;

	n = fd < 0 ? 0 : read(fd, list, sizeof(list) - 1);
	close(fd);
	list[n > 0 ? n : 0] = 0;
	for (s = list; (e = strchr(s, '\n')); s = e + 1) {
		*e = 0;
		snprintf(path, sizeof(path), "/sea/%s", s);
		/* a module that hangs must not cost us the rest of the boot */
		pid = fork();
		if (!pid) {
			fd = open(path, O_RDONLY);
			n = syscall(__NR_finit_module, fd, "", 0);
			say("module", s, n < 0 ? errno : 0);
			exit(0);
		}
		for (n = 0; n < 1000 && waitpid(pid, NULL, WNOHANG) != pid; n++)
			usleep(20000);
		if (n == 1000)
			say("RESULT FAIL module hangs", s, n);
	}
}

/* Unpack <u32 block><4096 bytes>... onto RAM disk @minor. */
static void fill_ram(const char *pack, int minor)
{
	unsigned int blk;
	int in, out, count = 0;

	mknod("/sea/ram", S_IFBLK | 0600, makedev(1, minor));
	in = open(pack, O_RDONLY);
	out = open("/sea/ram", O_WRONLY);
	if (in < 0 || out < 0) {
		say("no ram disk for", pack, errno);
		return;
	}
	while (read(in, &blk, 4) == 4 && read(in, io, 4096) == 4096) {
		lseek(out, (off_t)blk * 4096, SEEK_SET);
		if (write(out, io, 4096) != 4096) {
			say("ram disk write failed", pack, errno);
			break;
		}
		count++;
	}
	fsync(out);
	close(in);
	close(out);
	unlink("/sea/ram");
	say("ram disk ready", pack, count);
}

/* ---- collector ---- */

static int enter_init_ns(void)
{
	int fd = open("/proc/1/ns/mnt", O_RDONLY);
	int r = syscall(__NR_setns, fd, CLONE_NEWNS);

	close(fd);
	return r;
}

static int fstab_replaced(void)
{
	char head[8] = "";
	int fd = open("/proc/1/root" VFSTAB, O_RDONLY);

	if (fd < 0)
		return -1;
	read(fd, head, 7);
	close(fd);
	return !strcmp(head, "#sea618");
}

static void replace_fstab(void)
{
	int tree, pid, st, start = now();

	while (fstab_replaced() < 0) {
		if (now() - start > 60) {
			say("vendor never mounted,", VFSTAB, 0);
			return;
		}
		usleep(10000);
	}
	tree = syscall(__NR_open_tree, AT_FDCWD, "/fstab.sea", OPEN_TREE_CLONE);
	pid = fork();
	if (!pid) {
		int r = enter_init_ns();

		if (!r)
			r = syscall(__NR_move_mount, tree, "", AT_FDCWD, VFSTAB,
				    MOVE_MOUNT_F_EMPTY_PATH);
		exit(r ? errno : 0);
	}
	waitpid(pid, &st, 0);
	close(tree);
	say(fstab_replaced() == 1 ? "RESULT OK   vendor fstab replaced" :
	    "RESULT FAIL vendor fstab replaced", VFSTAB, st >> 8);
}

/*
 * The boot control HAL insists on writing to /misc, which holds the slot
 * data. Give it a RAM copy: ram2 is what fstab.sea calls /misc.
 */
static void copy_misc(void)
{
	char ents[4096], path[128], ev[512], *s;
	int fd, in, out, n, i, maj, min, total = 0, start = now();

	if (fork())
		return;
	mknod("/ram2", S_IFBLK | 0600, makedev(1, 2));
	for (; now() - start < 60; usleep(20000)) {
		fd = open("/sys/class/block", O_RDONLY | O_DIRECTORY);
		while ((n = getdents64(fd, (void *)ents, sizeof(ents))) > 0) {
			for (i = 0; i < n;) {
				struct linux_dirent64 *d = (void *)(ents + i);

				i += d->d_reclen;
				if (d->d_name[0] != 's')
					continue;
				snprintf(path, sizeof(path),
					 "/sys/class/block/%s/uevent", d->d_name);
				in = open(path, O_RDONLY);
				maj = read(in, ev, sizeof(ev) - 1);
				close(in);
				ev[maj > 0 ? maj : 0] = 0;
				if (!strstr(ev, "PARTNAME=misc\n"))
					continue;
				s = strstr(ev, "MAJOR=");
				maj = s ? atoi(s + 6) : 0;
				s = strstr(ev, "MINOR=");
				min = s ? atoi(s + 6) : 0;
				mknod("/misc", S_IFBLK | 0400, makedev(maj, min));
				in = open("/misc", O_RDONLY);
				out = open("/ram2", O_WRONLY);
				while ((n = read(in, io, sizeof(io))) > 0 &&
				       write(out, io, n) == n)
					total += n;
				fsync(out);
				say(total ? "RESULT OK   misc copied to RAM from" :
				    "RESULT FAIL misc copied to RAM from",
				    d->d_name, total);
				exit(0);
			}
		}
		close(fd);
	}
	say("RESULT FAIL no misc partition", "", 0);
	exit(1);
}

static void follow_kmsg(void)
{
	int in = open("/kmsg", O_RDONLY), out, n, total = 0;
	static char rec[8193], line[8300];

	if (fork())
		return;
	out = open("/kmsg.txt", O_WRONLY | O_CREAT, 0600);
	for (;;) {
		char *msg, *p;
		unsigned long long us = 0;
		int f = 0, len;

		n = read(in, rec, sizeof(rec) - 1);
		if (n < 0)
			continue;	/* EPIPE: records were overwritten */
		rec[n] = 0;
		msg = strchr(rec, ';');
		if (!msg || total > LOG_MAX / 2)
			continue;
		for (p = rec; p < msg; p++) {
			if (*p == ',')
				f++;
			else if (f == 2 && *p >= '0' && *p <= '9')
				us = us * 10 + (*p - '0');
		}
		/* keep the text line, drop the key=value lines after it */
		p = strchr(msg, '\n');
		if (p)
			p[1] = 0;
		len = snprintf(line, sizeof(line), "[%5d.%03d] %s",
			       (int)(us / 1000000), (int)(us / 1000 % 1000),
			       msg + 1);
		total += write(out, line, len);
	}
}

static const char script[] =
	"for p in /sys/fs/pstore/*; do echo \"### previous boot $p\"; cat $p; done;"
	"echo '### properties'; getprop | grep -viE 'serial|imei|mac|cpuid|chipid|meid';"
	"echo '### processes'; ps -A;"
	"echo '### mounts'; cat /proc/mounts;"
	"echo '### services'; timeout 5 service list;"
	"echo '### tombstones'; ls -l /data/tombstones;"
	"for t in /data/tombstones/tombstone_0[0-5]; do head -n 60 $t; done;"
	"echo '### logcat'; logcat -d -b all -v threadtime";

static void run_android_dump(void)
{
	int out = open("/android.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	int pid = fork(), st = 0, i;

	if (!pid) {
		char *argv[] = { "sh", "-c", (char *)script, NULL };
		char *envp[] = { "PATH=/system/bin:/vendor/bin",
				 "ANDROID_ROOT=/system", "ANDROID_DATA=/data",
				 NULL };

		if (enter_init_ns())
			exit(120);
		chdir("/");
		dup2(out, 1);
		dup2(out, 2);
		execve("/system/bin/sh", argv, envp);
		exit(121);
	}
	for (i = 0; i < 45; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			break;
		sleep(1);
	}
	if (i == 45)
		kill(pid, SIGKILL);
	close(out);
	say("android dump finished, status", i == 45 ? "timeout" : "", st >> 8);
}

static void append(int out, const char *path, int *left)
{
	int in = open(path, O_RDONLY), n;

	while (*left > 0 && (n = read(in, io, sizeof(io))) > 0) {
		if (n > *left)
			n = *left;
		write(out, io, n);
		*left -= n;
	}
	close(in);
}

static void build_image(void)
{
	int out = open("/log.img", O_RDWR | O_CREAT | O_TRUNC, 0600), in, i;
	int left = LOG_MAX;

	in = open("/fat.hdr", O_RDONLY);
	copy_fd(in, out);
	close(in);
	append(out, "/kmsg.txt", &left);
	append(out, "/android.txt", &left);
	for (i = 0; i < (int)sizeof(io); i++)
		io[i] = '\n';
	while (left > 0) {
		i = left > (int)sizeof(io) ? (int)sizeof(io) : left;
		write(out, io, i);
		left -= i;
	}
	syscall(__NR_ftruncate, out, (long)IMG_SIZE);
	fsync(out);
	close(out);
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

#define G "/config/usb_gadget/sealog"

/* a root shell on the USB serial port, respawned when the PC closes it */
static void serial_shell(void)
{
	char dev[16] = "", *c;
	int fd, pid;

	if (fork())
		return;
	fd = open("/sys/class/tty/ttyGS0/dev", O_RDONLY);
	read(fd, dev, sizeof(dev) - 1);
	close(fd);
	c = strchr(dev, ':');
	if (!c) {
		say("RESULT FAIL serial port", "ttyGS0", 0);
		exit(1);
	}
	mknod("/ttyGS0", S_IFCHR | 0600, makedev(atoi(dev), atoi(c + 1)));
	for (;; sleep(1)) {
		pid = fork();
		if (!pid) {
			char *argv[] = { "-sh", NULL };
			char *envp[] = { "PATH=/system/bin:/vendor/bin:/system/xbin",
					 "ANDROID_ROOT=/system",
					 "ANDROID_DATA=/data", "HOME=/data/local/tmp",
					 "TERM=vt100", NULL };

			setsid();
			fd = open("/ttyGS0", O_RDWR);
			if (fd < 0 || enter_init_ns())
				exit(1);
			ioctl(fd, 0x540e /* TIOCSCTTY */, 0);
			chdir("/");
			dup2(fd, 0);
			dup2(fd, 1);
			dup2(fd, 2);
			if (fd > 2)
				close(fd);
			execve("/system/bin/sh", argv, envp);
			exit(1);
		}
		waitpid(pid, NULL, 0);
	}
}

/*
 * FIRST: drive only. SERIAL: drive again plus the serial port (new product id,
 * so that Windows does not reuse the driver of the first one). REFRESH: new
 * file contents without dropping the USB connection.
 */
enum { FIRST, SERIAL, REFRESH };

/* a refresh cuts off a copy in progress, so leave long gaps after the start */
#ifndef PLAN
#define PLAN	{ 50, FIRST }, { 120, REFRESH }, { 300, SERIAL }, \
		{ 600, REFRESH }, { 900, REFRESH }, { 1200, REFRESH }
#endif
static const struct { int when, step; } plan[] = { PLAN };	/* seconds */

static void export_log(int step)
{
	static char udc[64];

	udc_name(udc, sizeof(udc));
	if (step == SERIAL)
		put(G "/UDC", "\n");
	if (step != FIRST)
		put(G "/functions/mass_storage.0/lun.0/forced_eject", "1");
	build_image();
	if (step == REFRESH) {
		put(G "/functions/mass_storage.0/lun.0/file", "/log.img");
		return;
	}
	if (step == SERIAL) {
		put(G "/idProduct", "0x0105");
		put(G "/bDeviceClass", "0xef");
		put(G "/bDeviceSubClass", "2");
		put(G "/bDeviceProtocol", "1");
		if (mkdir(G "/functions/acm.0", 0755) ||
		    symlink(G "/functions/acm.0", G "/configs/c.1/acm"))
			say("RESULT FAIL serial function", "", errno);
		else
			serial_shell();
	}
	if (step == FIRST) {
		mkdir(G, 0755);
		put(G "/idVendor", "0x1d6b");
		put(G "/idProduct", "0x0104");
		mkdir(G "/strings/0x409", 0755);
		put(G "/strings/0x409/manufacturer", "sea");
		put(G "/strings/0x409/product", "sea 6.18 log");
		put(G "/strings/0x409/serialnumber", "sea618");
		mkdir(G "/functions/mass_storage.0", 0755);
		put(G "/functions/mass_storage.0/lun.0/ro", "1");
		put(G "/functions/mass_storage.0/lun.0/removable", "1");
		mkdir(G "/configs/c.1", 0755);
		symlink(G "/functions/mass_storage.0", G "/configs/c.1/ms");
	}
	put(G "/functions/mass_storage.0/lun.0/file", "/log.img");
	say(put(G "/UDC", udc) ? "RESULT FAIL USB drive" :
	    "RESULT OK   USB drive exported, copy LOG.TXT", udc, 0);
}

static void collector(int ready)
{
	int n;

	syscall(__NR_prctl, 15 /* PR_SET_NAME */, "sealog", 0, 0, 0);
	setsid();
	syscall(__NR_unshare, CLONE_NEWNS);
	mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
	mkdir("/h", 0755);
	mount("tmpfs", "/h", "tmpfs", 0, "size=256m");
	mkdir("/h/proc", 0755);
	mkdir("/h/sys", 0755);
	mkdir("/h/config", 0755);
	mount("proc", "/h/proc", "proc", 0, NULL);
	mount("sysfs", "/h/sys", "sysfs", 0, NULL);
	mount("configfs", "/h/config", "configfs", 0, NULL);
	mknod("/h/kmsg", S_IFCHR | 0600, makedev(1, 11));
	copy("/sea/fstab.sea", "/h/fstab.sea");
	copy("/sea/fat.hdr", "/h/fat.hdr");
	/* own root, so init emptying the ramdisk cannot affect us */
	chdir("/h");
	mount(".", "/", NULL, MS_MOVE, NULL);
	chroot(".");
	put("/proc/sys/kernel/printk_devkmsg", "on\n");
	put("/proc/self/oom_score_adj", "-1000");
	follow_kmsg();
	write(ready, "1", 1);
	close(ready);

	copy_misc();
	replace_fstab();
	for (n = 0; n < (int)(sizeof(plan) / sizeof(plan[0])); n++) {
		while (now() < plan[n].when)
			sleep(1);
		run_android_dump();
		export_log(plan[n].step);
	}
	while (now() < GIVE_UP)
		sleep(1);
	reboot(LINUX_REBOOT_CMD_RESTART);
	exit(0);
}

int main(void)
{
	char *argv[] = { "/init", NULL }, *envp[] = { NULL };
	int p[2];
	char c;

	mknod("/sea/kmsg", S_IFCHR | 0600, makedev(1, 11));
	klog = open("/sea/kmsg", O_WRONLY | O_CLOEXEC);
	say("android wrapper", "started", 0);
	load_modules();
	fill_ram("/sea/data.pk", 0);
	fill_ram("/sea/metadata.pk", 1);
	pipe(p);
	if (!fork()) {
		close(p[0]);
		collector(p[1]);
	}
	close(p[1]);
	read(p[0], &c, 1);
	close(p[0]);
	say("starting", "/init.real", 0);
	execve("/init.real", argv, environ ? environ : envp);
	say("exec failed", "/init.real", errno);
	for (;;)
		sleep(60);
}
