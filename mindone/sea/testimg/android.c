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
#include <linux/dm-ioctl.h>
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/loop.h>
#include <linux/mount.h>

#define VFSTAB		"/vendor/etc/fstab.mt6781"
#define LOG_MAX		(16 << 20)
#ifndef GIVE_UP
#define GIVE_UP		1800
#endif
#ifndef DATA_TIME
#define DATA_TIME	10800	/* the same with the phone's own data */
#endif
#define RESCUE_TIME	150

static int klog = -1;
static char io[65536];
static int real_data;	/* Android gets the phone's own data, see open_real_data() */
static int daily;	/* odm_dlkm is loaded by the vendor image, see like_daily() */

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

/*
 * Drivers that touch hardware another driver has to power or map first. These
 * load late, when the kernel no longer waits for missing suppliers by itself.
 */
static const struct { const char *module, *needs; } gate[] = {
	{ "mediatek-drm.ko", "/sys/bus/platform/drivers/mtk-iommu/14016000.iommu" },
	{ "ged.ko", "/sys/bus/platform/drivers/gpufreq/gpufreq" },
	{ "mali_kbase.ko", "/sys/bus/platform/drivers/ged/ged" },
	/* no codec, no sound: then leave the audio block alone too */
	{ "snd-soc-mt6781-afe.ko", "/sys/bus/platform/drivers/mt6358-sound/mt6358-sound" },
	{ "mt6781-mt6366.ko", "/sys/bus/platform/drivers/mt6781-audio/11210000.mt6781-afe-pcm" },
};

static int gate_closed(const char *module)
{
	unsigned int i;
	int n;

	/* what Android writes to a card would stay, unlike the data that belongs to it */
	if (real_data && !strcmp(module, "mtk-sd.ko"))
		return 1;
	for (i = 0; i < sizeof(gate) / sizeof(gate[0]); i++) {
		if (strcmp(gate[i].module, module))
			continue;
		for (n = 0; n < 500; n++) {
			if (!access(gate[i].needs, F_OK))
				return 0;
			usleep(20000);
		}
		say("RESULT FAIL not loaded, driver missing for", module, 0);
		return 1;
	}
	return 0;
}

/* Load every module named in @dir/@list, reporting each as "@what name errno". */
static void load_modules(const char *dir, const char *list_name, const char *what)
{
	static char list[4096];
	char path[160], *s, *e;
	int fd, n, pid;

	snprintf(path, sizeof(path), "%s/%s", dir, list_name);
	fd = open(path, O_RDONLY);
	n = fd < 0 ? 0 : read(fd, list, sizeof(list) - 1);
	close(fd);
	list[n > 0 ? n : 0] = 0;
	for (s = list; (e = strchr(s, '\n')); s = e + 1) {
		*e = 0;
		if (gate_closed(s))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, s);
		/* a module that hangs must not cost us the rest of the boot */
		pid = fork();
		if (!pid) {
			fd = open(path, O_RDONLY);
			/* the touch chip needs a slow reset, do not wait for it */
			n = syscall(__NR_finit_module, fd,
				    !strcmp(s, "sea-touch.ko") ? "async_probe" : "", 0);
			/* two lists may name the same module */
			say(what, s, n < 0 && errno != EEXIST ? errno : 0);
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
		if (now() - start > 200) {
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

/* the SELinux label the ROM's policy expects on what this image brings */
static int label(const char *path, const char *type)
{
	char ctx[80];
	int n = snprintf(ctx, sizeof(ctx), "u:object_r:%s:s0", type);

	return syscall(__NR_setxattr, path, "security.selinux", ctx, n + 1, 0);
}

/* put our file @from over the vendor partition's @target, for init and all after it */
static int cover(const char *from, const char *target, const char *what)
{
	int tree = syscall(__NR_open_tree, AT_FDCWD, from, OPEN_TREE_CLONE);
	int pid = fork(), st = 0;

	if (!pid) {
		int r = enter_init_ns();

		if (!r)
			r = syscall(__NR_move_mount, tree, "", AT_FDCWD, target,
				    MOVE_MOUNT_F_EMPTY_PATH);
		exit(r ? errno : 0);
	}
	waitpid(pid, &st, 0);
	close(tree);
	say(st ? "RESULT FAIL replaced" : "RESULT OK   replaced", what, st >> 8);
	return st;
}

/*
 * The proximity sensor is ultrasound: its part of the sensor service asks the
 * audio service to start the sound. The library for that in this vendor image
 * looks for the AIDL audio service, but the image has the HIDL one, so nothing
 * ever starts. The library of the stock system knows HIDL. It is not ours to
 * publish; a build without it only lacks the sensor.
 */
#define NOTIFY_LIB "/vendor/lib64/libnotifyaudiohal.so"
static void replace_notify_lib(void)
{
	if (!access("/notify.so", R_OK))
		cover("/notify.so", NOTIFY_LIB, "proximity library");
}

/*
 * The vendor image declares two codec stores. "dolby" is never registered, as
 * the service in that image only knows the older HIDL interface, and everything
 * that plays sound waits for it forever. "default" holds the MediaTek video
 * codecs; without their drivers, when that stage is left out, it goes as well and
 * the software store of Android remains, which plays everything.
 */
#define C2_MANIFEST "/vendor/etc/vintf/manifest/manifest_media_c2_default.xml"
static void replace_codec_manifest(int hardware)
{
	static const char head[] = "<manifest version=\"1.0\" type=\"device\">\n",
		store[] = "<hal format=\"aidl\"><name>android.hardware.media.c2</name>"
			"<version>1</version><fqname>IComponentStore/default</fqname></hal>\n",
		tail[] = "</manifest>\n";
	int fd = open("/c2.xml", O_WRONLY | O_CREAT, 0644);

	write(fd, head, sizeof(head) - 1);
	if (hardware)
		write(fd, store, sizeof(store) - 1);
	write(fd, tail, sizeof(tail) - 1);
	close(fd);
	say(hardware ? "hardware video codecs offered" : "software video codecs only", "", 0);
	if (access("/proc/1/root" C2_MANIFEST, F_OK))
		say("no codec manifest", C2_MANIFEST, 0);
	else
		cover("/c2.xml", C2_MANIFEST, "codec manifest");
}

/*
 * The secure system's daemon keeps the storage of the lock screen and the
 * fingerprints shut until it hears that /data is decrypted. Nothing says so when
 * /data is a RAM disk: the ROM declares it encrypted, but not how. The vendor has
 * a property for such cases.
 */
#define TEE_RC "/vendor/etc/init/microtrust.rc"
static void open_tee_storage(void)
{
	/* where to restart to, noted before anything is stopped; see reboot-mode.c */
	static const char extra[] = "\non shutdown\n"
		"    write /sys/module/reboot_mode/parameters/early ${sys.powerctl}\n"
		"\non load_persist_props_action\n"
		"    setprop vendor.soter.teei.crypto.state unencrypted\n";
	int out;

	if (access("/proc/1/root" TEE_RC, R_OK)) {
		say("no secure system script", TEE_RC, 0);
		return;
	}
	copy("/proc/1/root" TEE_RC, "/tee.rc");
	out = open("/tee.rc", O_WRONLY | O_APPEND);
	write(out, extra, real_data ? strstr(extra, "\non load") - extra : (int)sizeof(extra) - 1);
	close(out);
	chmod("/tee.rc", 0644);
	cover("/tee.rc", TEE_RC, "secure system script");
}

/*
 * The record of the PIN is in memory that only the secure system can write, and a new
 * start does not bring back what was there. Trying to unlock the screen changes nothing
 * but a count of failures in it. Setting a PIN or deleting one would, while the files that
 * go with it are forgotten with the next start, and the phone's own PIN would not open the
 * phone any more. So as long as changes to /data are lost, the service gets a copy of its
 * program that answers these three with an error. Only then may anything be written there.
 */
#define PIN_SERVICE	"/vendor/bin/hw/android.hardware.gatekeeper-service.beanpod"
static int may_check_pin;
static void guard_pin(void)
{
	/* each time the call that passes the request on, and what follows it */
	static const struct { int at; unsigned int call, next; } change[] = {
		{ 0x4484, 0x94000173, 0x2a0003f4 },	/* enroll */
		{ 0x4624, 0x94000317, 0x2a0003f4 },	/* deleteUser */
		{ 0x46ac, 0x94000339, 0x2a0003f6 },	/* deleteAllUsers */
	};
	unsigned int code[2], fail = 0x12800000;	/* mov w0, #-1 */
	int fd, i;

	copy("/proc/1/root" PIN_SERVICE, "/pin.service");
	fd = open("/pin.service", O_RDWR);
	for (i = 0; i < 3; i++) {
		lseek(fd, change[i].at, SEEK_SET);
		if (read(fd, code, sizeof(code)) != sizeof(code) ||
		    code[0] != change[i].call || code[1] != change[i].next)
			break;
		lseek(fd, change[i].at, SEEK_SET);
		if (write(fd, &fail, sizeof(fail)) != sizeof(fail))
			break;
	}
	close(fd);
	if (i < 3) {
		say("RESULT FAIL not the PIN service this image knows, no PIN then", "", i);
		return;
	}
	chmod("/pin.service", 0755);
	may_check_pin = !cover("/pin.service", PIN_SERVICE, "PIN service, cannot set or delete one");
}

/* before the secure system looks for its memory */
static void open_pin_memory(void)
{
	if (may_check_pin)
		say(put("/sys/module/scsi_mod/parameters/sea_rpmb_write", "1") ||
		    put("/sys/module/sea_rpmb/parameters/allow_write", "1") ?
		    "RESULT FAIL the PIN cannot be checked" : "RESULT OK   the PIN can be checked",
		    "", 0);
}

/* Create @node for the partition called @name once the disk shows up. */
static int part_wait = 60;
static int find_part(const char *name, const char *node)
{
	char ents[4096], path[128], ev[512], want[64], *s;
	int fd, in, n, i, maj, min, start = now();

	snprintf(want, sizeof(want), "PARTNAME=%s\n", name);
	for (; now() - start < part_wait; usleep(20000)) {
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
				if (!strstr(ev, want))
					continue;
				s = strstr(ev, "MAJOR=");
				maj = s ? atoi(s + 6) : 0;
				s = strstr(ev, "MINOR=");
				min = s ? atoi(s + 6) : 0;
				close(fd);
				return mknod(node, S_IFBLK | 0400, makedev(maj, min));
			}
		}
		close(fd);
	}
	say("RESULT FAIL no such partition:", name, 0);
	return -1;
}

/* ---- the phone's own data, without ever writing to it ---- */

static int dm_call(int fd, unsigned long cmd, void *buf, int minor, const char *name,
		   unsigned int flags)
{
	struct dm_ioctl *dm = buf;

	dm->version[0] = DM_VERSION_MAJOR;
	dm->data_size = 1024;
	dm->data_start = sizeof(*dm);
	dm->flags = flags;
	if (cmd == DM_DEV_CREATE)
		dm->dev = minor;
	strlcpy(dm->name, name, sizeof(dm->name));
	return ioctl(fd, cmd, buf);
}

/* device @name, /dev/block/dm-@minor, of one target; what went wrong is in the log */
static int dm_make(const char *name, int minor, const char *type, unsigned long long sectors,
		   const char *params)
{
	static union {
		struct {
			struct dm_ioctl dm;
			struct dm_target_spec spec;
			char params[256];
		} t;
		char room[1024];
	} b;
	const char *what = "RESULT FAIL dm create";
	int ctl, r;

	mknod("/dmctl", S_IFCHR | 0600, makedev(10, 236));
	ctl = open("/dmctl", O_RDWR);
	memset(&b, 0, sizeof(b));
	r = dm_call(ctl, DM_DEV_CREATE, &b, minor, name, DM_PERSISTENT_DEV_FLAG);
	if (!r) {
		what = "RESULT FAIL dm table";
		memset(&b, 0, sizeof(b));
		b.t.dm.target_count = 1;
		b.t.spec.length = sectors;
		strlcpy(b.t.spec.target_type, type, sizeof(b.t.spec.target_type));
		strlcpy(b.t.params, params, sizeof(b.t.params));
		r = dm_call(ctl, DM_TABLE_LOAD, &b, 0, name, 0);
	}
	if (!r) {
		what = "RESULT FAIL dm resume";
		memset(&b, 0, sizeof(b));
		r = dm_call(ctl, DM_DEV_SUSPEND, &b, 0, name, 0);	/* that is, resume */
	}
	if (r)
		say(what, name, errno);
	memset(&b, 0, sizeof(b));	/* a table may hold a key */
	close(ctl);
	return r ? -1 : 0;
}

static void dm_drop(const char *name)
{
	char room[1024] = { 0 };
	int ctl = open("/dmctl", O_RDWR);

	if (dm_call(ctl, DM_DEV_REMOVE, room, 0, name, 0))
		say("dm remove", name, errno);
	close(ctl);
}

/* the major number of these devices is not a fixed one */
static int dm_node(const char *node, int minor)
{
	char path[40], val[16] = "";
	int fd;

	snprintf(path, sizeof(path), "/sys/block/dm-%d/dev", minor);
	fd = open(path, O_RDONLY);
	read(fd, val, sizeof(val) - 1);
	close(fd);
	unlink(node);
	return mknod(node, S_IFBLK | 0600, makedev(atoi(val), minor));
}

/*
 * /dev/block/dm-@minor shows partition @part, and keeps everything written to it
 * in RAM disk @ram. The partition is opened for reading only, and the kernel
 * refuses writes to the storage whatever happens here.
 */
static int snapshot(const char *part, int minor, int ram)
{
	unsigned long long bytes = 0;
	char name[32], node[32], params[64];
	struct stat st;
	int fd;

	snprintf(name, sizeof(name), "sea-%s", part);
	snprintf(node, sizeof(node), "/%s.ro", part);
	unlink(node);
	if (find_part(part, node))
		return -1;
	fd = open(node, O_RDONLY);
	if (fd < 0 || ioctl(fd, BLKGETSIZE64, &bytes) || !bytes || fstat(fd, &st)) {
		say("RESULT FAIL no size of", part, errno);
		return -1;
	}
	close(fd);
	snprintf(params, sizeof(params), "%d:%d 1:%d N 8", (int)major(st.st_rdev),
		 (int)minor(st.st_rdev), ram);
	if (dm_make(name, minor, "snapshot", bytes / 512, params))
		return -1;
	say("snapshot ready", part, (int)(bytes >> 20));
	return 0;
}

#include "writetest.h"

/*
 * Started from a boot image made with --real-data, Android finds the phone's own
 * accounts, apps and files. What it changes is gone with the next restart, so
 * nothing may arrive meanwhile: a message fetched now would be lost. Hence no
 * network for apps, see keep_apps_offline(), no SD card, and a log without what
 * apps write. Calls work; a text message received in that time is lost.
 */
static int open_real_data(void)
{
	if (snapshot("metadata", 200, 1) || snapshot("userdata", 201, 0))
		return -1;
	unlink("/fstab.sea");
	copy("/fstab.data", "/fstab.sea");
	say("RESULT OK   the phone's own data, changes go to RAM", "", 0);
	return 0;
}

static int copy_part(const char *from, const char *to, int flags)
{
	int in = open(from, O_RDONLY), out = open(to, O_WRONLY | flags, 0600);
	int n, total = 0;

	while ((n = read(in, io, sizeof(io))) > 0 && write(out, io, n) == n)
		total += n;
	fsync(out);
	close(in);
	close(out);
	return total;
}

/*
 * The boot control HAL insists on writing to /misc, which holds the slot
 * data. Give it a RAM copy: ram2 is what fstab.sea calls /misc.
 */
static void copy_misc(void)
{
	int total;

	if (fork())
		return;
	mknod("/ram2", S_IFBLK | 0600, makedev(1, 2));
	if (find_part("misc", "/misc"))
		exit(1);
	total = copy_part("/misc", "/ram2", 0);
	say(total ? "RESULT OK   misc copied to RAM" :
	    "RESULT FAIL misc copied to RAM", "", total);
	exit(0);
}

/*
 * Calibration of this phone (radio, Wi-Fi, sensors, camera), which the modem and
 * several services look for. The partitions are mounted read-only without
 * replaying their journal; a RAM layer on top takes what Android writes.
 */
static void mount_calibration(void)
{
	static const struct { const char *part, *dir; } cal[] = {
		{ "nvdata", "nvdata" }, { "nvcfg", "nvcfg" }, { "persist", "persist" },
		{ "protect1", "protect_f" }, { "protect2", "protect_s" },
	};
	char dev[48], low[48], up[48], work[48], all[48], opt[192], to[64];
	struct stat st;
	int i, r, tree, pid;

	mkdir("/nv", 0755);
	for (i = 0; i < (int)(sizeof(cal) / sizeof(cal[0])); i++) {
		snprintf(all, sizeof(all), "/nv/%s", cal[i].dir);
		snprintf(dev, sizeof(dev), "%s.dev", all);
		snprintf(low, sizeof(low), "%s.low", all);
		snprintf(up, sizeof(up), "%s.up", all);
		snprintf(work, sizeof(work), "%s.work", all);
		snprintf(to, sizeof(to), "/mnt/vendor/%s", cal[i].dir);
		if (find_part(cal[i].part, dev))
			continue;
		part_wait = 2;	/* the disk is there, so are its other partitions */
		mkdir(all, 0755);
		mkdir(low, 0755);
		mkdir(up, 0755);
		mkdir(work, 0755);
		r = mount(dev, low, "ext4", MS_RDONLY, "noload") ? errno : 0;
		if (!r) {
			stat(low, &st);
			chown(up, st.st_uid, st.st_gid);
			chmod(up, st.st_mode & 07777);
			snprintf(opt, sizeof(opt), "lowerdir=%s,upperdir=%s,workdir=%s",
				 low, up, work);
			/*
			 * Not "overlay" as the source: init hands every mount
			 * in /proc/mounts whose line starts like that to
			 * overlay_remounter, which only knows those of "adb
			 * remount" and stops the boot over any other.
			 */
			r = mount("seacal", all, "overlay", 0, opt) ? errno : 0;
		}
		if (r) {
			say("RESULT FAIL calibration", cal[i].part, r);
			continue;
		}
		tree = syscall(__NR_open_tree, AT_FDCWD, all, OPEN_TREE_CLONE);
		pid = fork();
		if (!pid) {
			r = enter_init_ns();
			mkdir("/mnt/vendor", 0755);
			mkdir(to, 0771);
			if (!r)
				r = syscall(__NR_move_mount, tree, "", AT_FDCWD, to,
					    MOVE_MOUNT_F_EMPTY_PATH);
			exit(r ? errno : 0);
		}
		waitpid(pid, &r, 0);
		close(tree);
		say(r ? "RESULT FAIL calibration" : "RESULT OK   calibration",
		    to, r >> 8);
	}
}

/*
 * system_server refuses to boot unless PersistentDataBlockService can write to
 * the factory reset protection partition. Let it write to a copy in RAM, content
 * unchanged. A loop device keeps the size of the original (RAM disks are 3 GB).
 */
#define FRP		"/dev/block/by-name/frp"
#define FRP_COPY	"/dev/block/frp_ram"

static void copy_frp(void)
{
	struct loop_config cfg = {};
	char dev[32] = "", to[64], *s;
	int ctl, fd, total, n, pid, linked = 0, until = now() + 300;

	if (fork())
		return;
	if (find_part("frp", "/frp"))
		exit(1);
	total = copy_part("/frp", "/frp.img", O_CREAT);
	mknod("/loop-control", S_IFCHR | 0600, makedev(10, 237));
	ctl = open("/loop-control", O_RDWR);
	/* far from the numbers apexd hands out */
	n = ioctl(ctl, LOOP_CTL_ADD, 100);
	fd = open("/sys/class/block/loop100/dev", O_RDONLY);
	read(fd, dev, sizeof(dev) - 1);
	close(fd);
	s = strchr(dev, ':');
	if (n < 0 || !s) {
		say("RESULT FAIL loop device for", "frp", errno);
		exit(1);
	}
	mknod("/loop100", S_IFBLK | 0600, makedev(atoi(dev), atoi(s + 1)));
	cfg.fd = open("/frp.img", O_RDWR);
	fd = open("/loop100", O_RDWR);
	if (ioctl(fd, LOOP_CONFIGURE, &cfg)) {
		say("RESULT FAIL loop setup for", "frp", errno);
		exit(1);
	}
	/*
	 * ueventd may still be creating links, so look again for a while. Enter
	 * init's namespace anew each time: its root changes during the boot.
	 */
	for (; now() < until; usleep(100000)) {
		n = syscall(__NR_readlinkat, AT_FDCWD, "/proc/1/root" FRP,
			    to, sizeof(to) - 1);
		to[n > 0 ? n : 0] = 0;
		if (n <= 0 || !strcmp(to, FRP_COPY))
			continue;
		pid = fork();
		if (!pid) {
			if (enter_init_ns())
				exit(1);
			mknod(FRP_COPY, S_IFBLK | 0660,
			      makedev(atoi(dev), atoi(s + 1)));
			label(FRP_COPY, "frp_block_device");
			chmod(FRP_COPY, 0660);
			chown(FRP_COPY, 1000, 1000);
			unlink(FRP ".new");
			symlink(FRP_COPY, FRP ".new");
			exit(syscall(__NR_renameat2, AT_FDCWD, FRP ".new",
				     AT_FDCWD, FRP, 0) ? errno : 0);
		}
		waitpid(pid, &n, 0);
		if (!linked++ || n)
			say(n ? "RESULT FAIL frp in RAM" : "RESULT OK   frp in RAM",
			    to, n ? n >> 8 : total);
		until = now() + 60;
	}
	if (!linked)
		say("RESULT FAIL frp link never appeared", "", 0);
	exit(0);
}

/*
 * The Bluetooth part of the audio HAL waits 51 s for the connectivity chip and
 * AudioService holds up system_server meanwhile. Without a driver, or if the chip
 * did not start within a minute, claim it is ready so that opening it fails at
 * once; the Wi-Fi modules that this property would load are taken away first.
 *
 * Likewise com.android.phone waits for the radio HAL and is killed for it every
 * 5 s. Normally the modem driver starts that service (vendor.ril.mtk); try it
 * without a modem.
 */
static void claim_connsys(void)
{
	static char *argv[] = { "sh", "-c",
		"[ \"$(getprop vendor.connsys.driver.ready)\" = yes ] ||"
		" { [ -e /vendor_dlkm/lib/modules/vendor.list ] &&"
		" { [ $T -lt 20 ] || { [ -e /dev/wmtdetect ] && [ $T -lt 60 ]; }; }; } ||"
		" { umount -l /vendor_dlkm/lib/modules; setprop vendor.connsys.driver.ready yes; };"
		/* the audio HAL retries this every second and fills the log */
		"d=/data/vendor/audiohal; [ ! -d /data/vendor ] || [ -d $d ] ||"
		" { mkdir -p $d/audio_param; chown -R 1041:1005 $d; };"
		/* without their drivers these two end at once and init starts them again */
		"for s in v3avpud fuelgauged; do"
		" [ \"$(getprop init.svc.$s)\" != restarting ] || setprop ctl.stop $s; done;"
		"[ \"$(getprop init.svc.zygote)\" != running ] ||"
		" [ -e /dev/ccci_monitor ] || [ -n \"$(getprop vendor.ril.mtk)\" ] || setprop vendor.ril.mtk 1", NULL };
	static char t[16], *envp[] = { "PATH=/system/bin", t, NULL };
	int pid, start = now();

	if (fork())
		return;
	/* wmt_loader sets it to "no" when it starts */
	for (; now() < 300; sleep(now() < 90 ? 1 : 5)) {
		if (now() < 8)
			continue;
		snprintf(t, sizeof(t), "T=%d", now() - start);
		pid = fork();
		if (!pid) {
			if (enter_init_ns())
				exit(1);
			execve("/system/bin/sh", argv, envp);
			exit(1);
		}
		waitpid(pid, NULL, 0);
	}
	exit(0);
}

/*
 * One driver or service complaining in a loop must not push everything else out of
 * the log. Lines that only differ in numbers count as the same: the first ones are
 * all kept, then one every 20 s with the count so far.
 */
#define SAME_KEPT	60
#define SAME_PAUSE	20
static int repeated(const char *msg, int *count)
{
	static struct { unsigned int hash; int count, last; } seen[8192], *e;
	unsigned int hash = 5381, i;
	const char *s = msg;
	int n = 0;

	/* our own lines, and the ones that explain a crash */
	if (!strncmp(msg, "SEATEST", 7) || !strncmp(msg, "sea", 3) || strstr(msg, "Call trace") ||
	    strstr(msg, "Unable to handle") || strstr(msg, "WARNING"))
		return 0;
	/* encrypted, so only the name in front says anything: "[TZ_LOG] name  | ..." */
	if (!strncmp(msg, "[TZ_LOG]", 8))
		n = 18;
	for (; *s && (!n || s - msg < n); s++) {
		if (*s >= '0' && *s <= '9')
			continue;
		if (((*s | 32) >= 'a' && (*s | 32) <= 'f') && s > msg &&
		    ((s[-1] >= '0' && s[-1] <= '9') || (s[1] >= '0' && s[1] <= '9')))
			continue;
		hash = hash * 33 + *s;
	}
	hash |= !hash;
	for (i = 0; i < 64; i++) {
		e = &seen[(hash + i) % 8192];
		if (!e->hash || e->hash == hash)
			break;
	}
	if (i == 64)
		return 0;
	e->hash = hash;
	*count = ++e->count;
	if (e->count > SAME_KEPT && now() - e->last < SAME_PAUSE)
		return 1;
	e->last = now();
	return 0;
}

/*
 * The start of the kernel log stays, of the rest the newest part: KMSG_HEAD bytes
 * in the first file, then two others that take turns.
 */
#define KMSG_HEAD	(5 << 20)
#define KMSG_TAIL	(5 << 18)
static const char *const kmsg_file[] = { "/kmsg.txt", "/kmsg.a", "/kmsg.b" };
static void follow_kmsg(void)
{
	int in = open("/kmsg", O_RDONLY), out, n, total = 0, which = 0;
	static char rec[8193], line[8400];

	if (fork())
		return;
	out = open(kmsg_file[0], O_WRONLY | O_CREAT, 0600);
	for (;;) {
		char *msg, *p;
		unsigned long long us = 0;
		int f = 0, len, count = 0;

		n = read(in, rec, sizeof(rec) - 1);
		if (n < 0)
			continue;	/* EPIPE: records were overwritten */
		rec[n] = 0;
		msg = strchr(rec, ';');
		if (!msg)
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
			*p = 0;
		if (repeated(msg + 1, &count))
			continue;
		len = snprintf(line, sizeof(line), "[%5d.%03d] %s",
			       (int)(us / 1000000), (int)(us / 1000 % 1000),
			       msg + 1);
		if (count > SAME_KEPT)
			len += snprintf(line + len, sizeof(line) - len, " [%d of these so far]",
					count);
		line[len++] = '\n';
		if (total + len > (which ? KMSG_TAIL : KMSG_HEAD)) {
			close(out);
			which = which == 1 ? 2 : 1;
			out = open(kmsg_file[which], O_WRONLY | O_CREAT | O_TRUNC, 0600);
			total = 0;
		}
		total += write(out, line, len);
	}
}

/*
 * Android's own log is a ring that a few minutes of use push the interesting part
 * out of. Keep the lines about the things under test as they come.
 */
static void follow_logcat(void)
{
	static char *argv[] = { "sh", "-c",
		"until [ \"$(getprop init.svc.logd)\" = running ]; do sleep 1; done;"
		"logcat -G 16M; logcat -v threadtime -b main,system,crash,events |"
		" grep --line-buffered -iE 'LockSettings|SyntheticP|gatekeeper|keymint|keystore2.*Error|"
		"libTEE|TEEC|SaveChosenLock|SaveAndFinish|FATAL EX|am_crash|am_anr|ShutdownThread|"
		"UsbPortManager|UsbDeviceManager|UsbHostManager|BatteryService|ThermalManager|PowerHal|"
		"SpeechPhoneCall|SpeechDriver|SpeechMess|SpeechExtMem|SpeechParser|AudioPcmControl|"
		"pcm_(start|open|prepare)|StorageManager|VolumeBase|PublicVolume|vold *:|suspend_control|"
		"c2\\.mtk|CCodec|v3avpud|MtkOmx|vdec|venc' | grep --line-buffered -v 'avc:' |"
		" head -c 3500000", NULL };
	/* with the phone's own data only what the system's own parts say */
	static char *data_argv[] = { "sh", "-c",
		"until [ \"$(getprop init.svc.logd)\" = running ]; do sleep 1; done;"
		"logcat -v threadtime -b main,system -s BatteryService AudioALSASpeechPhoneCallController"
		" SpeechDriverNormal SpeechDriverFactory SpeechMessengerNormal SpeechExtMemUSIP"
		" SpeechParserGen93 SpeechParserGen95 SpeechParserGen97 AudioPcmControl AudioALSAHardware:W"
		" suspend_control SystemSuspend vold UsbPortManager UsbHostManager ShutdownThread"
		" gatekeeperd LockSettingsService LockSettingsStorage SyntheticPasswordManager"
		" SyntheticPasswordCrypto beanpod_gatekeeper microgatekeeper libTEEC keystore2:W"
		" modprobe init.sea618 Watchdog:W | head -c 3500000", NULL };
	static char *envp[] = { "PATH=/system/bin", NULL };
	int out;

	if (fork())
		return;
	out = open("/follow.txt", O_WRONLY | O_CREAT, 0600);
	while (now() < 25)
		sleep(1);
	if (enter_init_ns())
		exit(1);
	dup2(out, 1);
	dup2(out, 2);
	/* who has the real data on the disks was settled long before 25 s */
	execve("/system/bin/sh", access("/proc/1/root/dev/block/dm-201", F_OK) ? argv : data_argv,
	       envp);
	exit(1);
}

static const char script[] =
	/* once Android is up, keep the screen on for the rest of the test */
	"timeout 4 settings put system screen_off_timeout 1800000;"
	"timeout 4 input keyevent WAKEUP;"
	/* the log drive has the USB port; adb would go on asking for it */
	"stop adbd;"
	"echo '### lock screen'; getprop | grep -iE 'teei|ro.crypto|vold.post_fs'; settings get global secure_frp_mode;"
	" ls -lR /data/vendor/thh /mnt/vendor/persist/rpmb /data/system_de/0/spblob 2>&1 | grep -v '^total' | grep . | head -n 80;"
	" timeout 5 dumpsys lock_settings | grep -viE 'handle|salt|key' | head -n 60;"
	/*
	 * Sets a PIN and takes it away again, once: the error that Android only calls
	 * "the lock was already changed" comes back in full here. /data is a RAM disk.
	 */
	"L=/data/local/tmp/sea.lock; [ ! -e /dev/rpmb0 ] || L=$L.rpmb;"
	"if [ \"$(getprop sys.boot_completed)\" = 1 ] && [ ! -e $L ]; then : > $L;"
	" echo '-- lock test'; if timeout 10 cmd lock_settings verify 2>&1 | grep -q success; then"
	" timeout 30 cmd lock_settings set-pin 1379 2>&1 | head -n 60; timeout 10 cmd lock_settings verify --old 1379 2>&1 | head -n 5;"
	" timeout 30 cmd lock_settings clear --old 1379 2>&1 | head -n 40; else echo 'a lock is set already'; fi;"
	" ls -lR /data/vendor/thh /mnt/vendor/persist/rpmb 2>&1 | grep -E ' [0-9:]+ [a-zA-Z_0-9.]+$' | grep -v '^d' | head -n 40;"
	" logcat -d -b main,system,crash -v threadtime | grep -iE 'LockSettings|SyntheticP|gatekeeper|keymint|keystore2|From ree' |"
	" grep -v 'avc:' | tail -n 200; fi;"
	"echo '### power supplies'; for p in /sys/class/power_supply/*; do echo \"-- $p\"; cat $p/uevent; done; timeout 5 dumpsys battery;"
	"echo '### usb port'; for p in /sys/class/typec/port0 /sys/class/typec/port0-partner /sys/class/usb_role/*; do"
	" echo \"-- $p\"; for f in data_role power_role power_operation_mode supports_usb_power_delivery role usb_type; do"
	" [ ! -e $p/$f ] || echo \"$f: $(cat $p/$f)\"; done; done; cat /sys/bus/usb/devices/*/product; sm list-volumes all; sm list-disks;"
	"echo '### clock ramp'; for p in /sys/devices/system/cpu/cpufreq/policy*; do for f in scaling_governor scaling_min_freq scaling_max_freq cpuinfo_max_freq; do"
	" echo \"$p/$f: $(cat $p/$f)\"; done; done; for p in /sys/class/thermal/cooling_device*; do echo \"$p: $(cat $p/type $p/cur_state $p/max_state | tr '\\n' ' ')\"; done;"
	" for m in 0f c0; do echo \"-- load on cpus $m\"; cd /sys/devices/system/cpu/cpufreq; (timeout 1 taskset $m sh -c 'while :; do :; done') &"
	" n=0; while [ $n -lt 30 ]; do read t x < /proc/uptime; read a < policy0/scaling_cur_freq; read b < policy6/scaling_cur_freq; echo \"$t $a $b\"; n=$((n+1)); [ $n -lt 15 ] || sleep 0.05; done; wait; done; cd /;"
	"echo '### idle states'; for p in /sys/devices/system/cpu/cpu[06]/cpuidle/state*; do"
	" echo \"$p: $(cat $p/name $p/usage $p/rejected $p/time | tr '\\n' ' ') s2idle $(cat $p/s2idle/usage $p/s2idle/time 2>/dev/null | tr '\\n' ' ')\"; done;"
	"echo '### speed'; for p in /proc/gpufreqv2/*; do echo \"-- $p\"; head -n 40 $p; done;"
	"for p in /sys/kernel/ged/hal/*freq* /sys/kernel/ged/hal/gpu_utilization /sys/kernel/ged/hal/gpu_fps"
	" /sys/devices/system/cpu/cpufreq/policy*/*_freq"
	" /sys/class/thermal/thermal_zone*/type /sys/class/thermal/thermal_zone*/temp; do echo \"$p: $(head -n 3 $p | tr '\\n' ' ')\"; done;"
	"cat /sys/devices/system/cpu/cpufreq/policy*/stats/time_in_state;"
	"timeout 5 dumpsys thermalservice | head -n 60; tail -n 3 /proc/cpuinfo;"
	"timeout 5 dumpsys gfxinfo com.android.systemui | grep -E '^(Total|Janky|[0-9]+th|Number)' | head -n 20;"
	"echo '### video codecs'; ls -lZ /dev/vcu /dev/video*; getprop | grep -E 'svc.(v3avpud|android-hardware-media-c2)';"
	/* records the screen once: the shortest way through the hardware encoder */
	"if [ -e /dev/vcu ] && [ ! -e /data/local/tmp/sea.mp4 ]; then : > /data/local/tmp/sea.mp4;"
	" timeout 20 screenrecord --verbose --time-limit 3 /data/local/tmp/sea.mp4 2>&1 | head -n 40; fi;"
	"ls -l /data/local/tmp/sea.mp4; timeout 5 dumpsys media.metrics | grep -aiE 'c2\\.[a-z]+' | tail -n 30;"
	"for p in /sys/fs/pstore/*; do echo \"### previous boot $p\"; tail -c 700000 $p; done;"
	"echo '### properties'; getprop | grep -viE 'serial|imei|mac|cpuid|chipid|meid';"
	"echo '### processes'; ps -A;"
	"echo '### device nodes'; ls -lR /dev/dri /dev/dma_heap; ls -l /dev/mali* /dev/ion /dev/graphics /dev/teei* /dev/isee* /dev/ut_*;"
	"ls -l /sys/class/drm /sys/class/leds /proc/ged /proc/gpufreq*;"
	"echo '### surfaceflinger'; timeout 10 dumpsys SurfaceFlinger | head -n 400;"
	"echo '### windows'; timeout 5 dumpsys window displays | grep -iE 'focus|rotation|init=';"
	"echo '### power'; timeout 5 dumpsys power | head -n 60;"
	"echo '### input'; timeout 5 dumpsys input | head -n 120; cat /proc/bus/input/devices;"
	"echo '### sound'; cat /proc/asound/cards /proc/asound/pcm;"
	"logcat -d -b main,system -v threadtime | grep -iE 'audio|alsa' | grep -v utilMkdir | head -n 500;"
	"echo '### connectivity'; ls /sys/class/net /dev/stp* /dev/wmt*; cut -d ' ' -f 1-4 /proc/modules;"
	"timeout 5 dumpsys wifi | head -n 40 | grep -viE 'mac|address|ssid'; rfkill 2>/dev/null;"
	"echo '### location'; timeout 5 dumpsys location | grep -vE 'Location\\[|last location' |"
	" grep -iE 'gnss|gps|satell|TTFF|CN0|fix' | head -n 60;"
	"echo '### storage'; timeout 5 dumpsys mount | head -n 60; cat /proc/partitions | grep mmc;"
	"echo '### cameras'; timeout 5 dumpsys media.camera | head -n 80; ls -l /dev | grep -iE 'cam|isp|flash|lens|af$';"
	"logcat -d -b main,system,crash -v threadtime | grep -iE 'mtkcam|imgsensor|CamDev|CameraProv|vidhance|Camera3|3A|flashlight' |"
	" grep -E ' [EWF] |vidhance' | grep -viE 'location|latitude' | tail -n 500;"
	"echo '### fingerprint'; timeout 5 dumpsys fingerprint | head -n 40;"
	"echo '### sensors'; timeout 5 dumpsys sensorservice | head -n 70;"
	"echo '### proximity'; ls -l /dev/elliptic* /vendor/lib64/libnotifyaudiohal.so;"
	" timeout 5 dumpsys sensorservice | grep -iE -A 6 'prox|ellip' | head -n 60;"
	" logcat -d -b main,system -v threadtime | grep -iE 'ELUS|Elliptic|ultrasound|mScpUltra' | tail -n 200;"
	"echo '### calls'; ls -lZ /dev/usip /dev/ccci_aud /dev/ccci_raw_audio; getprop | grep -iE 'ims|volte|vowifi|wfc|asr_count' | grep -viE 'imsi|msisdn|iccid|sip:|tel:|imei';"
	" timeout 5 dumpsys telephony.registry | grep -iE 'mCallState|mServiceState|ImsReg|PreciseCall|CallQuality' |"
	" grep -oE '(mCallState|mVoiceRegState|mDataRegState|getRilVoiceRadioTechnology|getRilDataRadioTechnology|accessNetworkTechnology|availableServices|registrationState|DisconnectCause|mImsCallDisconnectCause)[^ ,}]*' | sort | uniq -c;"
	" logcat -d -b main,system -v threadtime | grep -E 'SpeechPhoneCall|SpeechDriver|SpeechMess|SpeechExtMem|AudioPcmControl' | tail -n 1500;"
	"echo '### calls over wifi'; logcat -d -b radio,main -v threadtime |"
	" grep -iE 'wfca|wfo|MwiS|MwiR|epdg|iwlan|QualifiedNetw' | grep -viE 'imsi|msisdn|iccid|sip:|tel:|imei' |"
	" tail -n 300;"
	"echo '### vibrator'; timeout 5 dumpsys vibrator_manager | head -n 60; cat /proc/interrupts;"
	"echo '### anr'; ls -t /data/anr | head;"
	"f=$(ls -t /data/anr/anr_* | head -n 1); [ -z \"$f\" ] || grep -A 60 '\"main\"' $f | head -n 80;"
	"echo '### mounts'; cat /proc/mounts;"
	"echo '### services'; timeout 5 service list;"
	"echo '### tombstones'; ls -l /data/tombstones;"
	"for t in /data/tombstones/tombstone_0[0-5]; do head -n 60 $t; done;"
	"echo '### bootloader log'; timeout 10 strings -n 10 /dev/block/by-name/expdb |"
	" grep -viE 'serial|imei|mac|cpuid|chipid|meid' | tail -n 6000;"
	"echo '### logcat'; logcat -d -b all -v threadtime | grep -vE 'Mapper error: 7|avc: ' | tail -c 5000000";

/* with the phone's own data: only what tells whether the system works */
static const char data_script[] =
	"timeout 4 input keyevent WAKEUP;"
	"for p in /sys/fs/pstore/*; do echo \"### previous boot $p\"; cat $p; done;"
	"echo '### properties'; getprop | grep -iE 'crypto|vold|boot|build.(id|version|fingerprint)|init.svc' |"
	" grep -viE 'serial|imei|mac|cpuid|chipid|meid';"
	"echo '### mounts'; grep -E ' /(data|metadata) ' /proc/mounts; df -h /data /metadata;"
	"cat /sys/block/dm-201/stat;"
	"for p in /sys/class/power_supply/*; do echo \"-- $p\"; cat $p/uevent; done;"
	"echo '### idle states'; for p in /sys/devices/system/cpu/cpu[06]/cpuidle/state*; do"
	" echo \"$p: $(cat $p/name $p/usage $p/rejected $p/time | tr '\\n' ' ') s2idle $(cat $p/s2idle/usage $p/s2idle/time 2>/dev/null | tr '\\n' ' ')\"; done;"
	"echo '### sleep'; for f in /sys/power/suspend_stats/*; do echo \"$f: $(cat $f)\"; done;"
	" timeout 5 dumpsys suspend_control_internal | head -n 60; timeout 5 dumpsys power | grep -E 'WAKE_LOCK|mWakefulness' | head -n 40;"
	"echo '### calls'; ls -lZ /dev/usip /dev/ccci_aud /dev/ccci_raw_audio; getprop | grep -iE 'ims|volte|vowifi|wfc|asr_count' | grep -viE 'imsi|msisdn|iccid|sip:|tel:|imei';"
	" timeout 5 dumpsys telephony.registry | grep -iE 'mCallState|mServiceState|ImsReg|PreciseCall|CallQuality' |"
	" grep -oE '(mCallState|mVoiceRegState|mDataRegState|getRilVoiceRadioTechnology|getRilDataRadioTechnology|accessNetworkTechnology|availableServices|registrationState|DisconnectCause|mImsCallDisconnectCause)[^ ,}]*' | sort | uniq -c;"
	" logcat -d -b main,system -v threadtime | grep -E 'SpeechPhoneCall|SpeechDriver|SpeechMess|SpeechExtMem|AudioPcmControl' | tail -n 1500;"
	"echo '### system processes'; ps -A -o PID,USER,NAME | grep -vE ' u[0-9]+_';"
	"echo '### battery'; timeout 5 dumpsys battery;"
	"echo '### memory'; head -n 12 /proc/meminfo;"
	"echo '### system log'; logcat -d -b main,system -v threadtime -s vold:V fscrypt:V keystore2:V fsck:V"
	" fs_mgr:V init:V gatekeeperd:V LockSettingsService:V SyntheticPasswordManager:V"
	" SyntheticPasswordCrypto:V StorageManagerService:V installd:W"
	" SystemServerTiming:W Watchdog:W | tail -n 3000;"
	"echo '### crashes'; logcat -d -b crash -v threadtime | grep -E 'Process: (system|android|com.android)|"
	">>> /(system|vendor|apex)|signal [0-9]+ ' | head -n 200;"
	"ls -l /data/tombstones | wc -l;"
	/* an image for daily use leaves no log behind, but Android keeps notes of its own */
	"echo '### left by earlier boots'; ls -la /data/misc/gatekeeper /data/system_de/0/spblob"
	" /data/vendor/thh /data/vendor/thh/tee_log /mnt/vendor/persist/rpmb 2>&1 | head -n 90;"
	"ls -lt /data/system/dropbox | grep -E 'SYSTEM_|system_server' | head -n 40;"
	"for f in $(ls -t /data/system/dropbox/* |"
	" grep -E 'SYSTEM_(BOOT|RESTART|LAST_KMSG|TOMBSTONE)|system_server_(crash|watchdog)' |"
	" head -n 12); do echo \"-- $f\"; case $f in *.gz) zcat $f ;; *) cat $f ;; esac |"
	" head -n 500; done;";

#define DUMP_TIME	120
static void run_android_dump(void)
{
	int out = open("/android.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	int pid = fork(), st = 0, i;

	if (!pid) {
		char *argv[] = { "sh", "-c", (char *)(real_data ? data_script : script), NULL };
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
	for (i = 0; i < DUMP_TIME; i++) {
		if (waitpid(pid, &st, WNOHANG) == pid)
			break;
		sleep(1);
	}
	if (i == DUMP_TIME)
		kill(pid, SIGKILL);
	close(out);
	say("android dump finished, status", i == DUMP_TIME ? "timeout" : "", st >> 8);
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

static const char *const debug[] = {
	"/debug/devices_deferred",
	"/debug/device_component/14016000.iommu",
	"/debug/device_component/14000000.dispsys_config",
	"/debug/dri/0/state",
	"/debug/pm_genpd/pm_genpd_summary",
	"/debug/regulator/regulator_summary",
	"/debug/clk/clk_summary",
	/* the sound of a call, and where it goes */
	"/debug/asoc/mt6781-mt6366/Hostless_Speech/state",
	"/debug/usb/tcpm-9-004e",
	"/proc/interrupts",
	"/proc/modules",
};

/*
 * These files take driver locks. Read them in a child that can be left behind,
 * or one stuck driver would cost us the log that explains it.
 */
static void append_debug(int out, const char *path, int *left)
{
	int len = snprintf(io, 200, "\n### %s\n", path), pid, n, limit = 256 << 10;

	write(out, io, len);
	*left -= len;
	unlink("/debug.txt");
	pid = fork();
	if (!pid) {
		n = open("/debug.txt", O_WRONLY | O_CREAT, 0600);
		append(n, path, &limit);
		exit(0);
	}
	for (n = 0; n < 250 && waitpid(pid, NULL, WNOHANG) != pid; n++)
		usleep(20000);
	if (n == 250)
		say("RESULT FAIL reading hangs", path, 0);
	append(out, "/debug.txt", left);
}

static void build_image(void)
{
	int out = open("/log.img", O_RDWR | O_CREAT | O_TRUNC, 0600), in, i;
	int left = LOG_MAX;

	in = open("/fat.hdr", O_RDONLY);
	copy_fd(in, out);
	close(in);
	struct stat a, b;

	append(out, kmsg_file[0], &left);
	/* the older one of the two first */
	i = !stat(kmsg_file[1], &a) && !stat(kmsg_file[2], &b) && a.st_mtime > b.st_mtime;
	append(out, kmsg_file[1 + i], &left);
	append(out, kmsg_file[2 - i], &left);
	for (i = 0; i < (int)(sizeof(debug) / sizeof(debug[0])); i++)
		append_debug(out, debug[i], &left);
	i = snprintf(io, sizeof(io), "\n### followed in Android's log\n");
	write(out, io, i);
	left -= i;
	append(out, "/follow.txt", &left);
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
#define PLAN	{ 50, FIRST }, { 150, REFRESH }, { 300, SERIAL }, \
		{ 600, REFRESH }, { 900, REFRESH }, { 1200, REFRESH }
#endif
static const struct { int when, step; } plan[] = { PLAN };	/* seconds */

/* Android brings its own gadget; ours goes first while testing */
static int bind_udc(const char *udc)
{
	int n;

	for (n = 0; n < 200; n++) {
		if (!put(G "/UDC", udc))
			return 0;
		/* no pause in between, or init could take the port back */
		put("/config/usb_gadget/g1/UDC", "\n");
		if (!put(G "/UDC", udc))
			return 0;
		usleep(20000);
	}
	return -1;
}

/* a stick or a mouse hangs on the port */
static int port_is_host(void)
{
	char role[16] = "";
	int fd = open("/sys/class/usb_role/11200000.usb0-role-switch/role", O_RDONLY);

	read(fd, role, sizeof(role) - 1);
	close(fd);
	return !strncmp(role, "host", 4);
}

static void export_log(int step)
{
	static char udc[64];

	/* without the serial port then */
	if (step == SERIAL && port_is_host())
		step = REFRESH;
	udc_name(udc, sizeof(udc));
	if (step != FIRST)
		put(G "/functions/mass_storage.0/lun.0/forced_eject", "1");
	build_image();
	if (step == SERIAL)
		put(G "/UDC", "\n");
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
		else if (!real_data)	/* no open door to it */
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
	say(bind_udc(udc) ? "RESULT FAIL USB drive" :
	    "RESULT OK   USB drive exported, copy LOG.TXT", udc, 0);
}

/*
 * Drivers come in stages, so that a boot that fails tells which ones did it. If the
 * phone stops before Android has finished starting, the watchdog resets it and the
 * next boot of the same build finds in pstore which stage came last. It leaves that
 * one out, and so do the boots after it until the phone is switched off. Stages 2
 * and 3 are what everything else needs; without them no later stage runs.
 */
enum {
	STAGE_DISPLAY = 2,	/* display and GPU, before init like in the stock boot */
	STAGE_BASE,		/* keys, battery, sound */
	STAGE_VENDOR,		/* modules the ROM's own scripts load */
	STAGE_SENSORS,		/* and headset detection */
	STAGE_MODEM,
	STAGE_SLOTS,		/* SD card, fingerprint sensor */
	STAGE_THERMAL,
	STAGE_CAMERA,
	STAGE_PROXIMITY,	/* loads together with STAGE_BASE */
	STAGE_DATA,		/* the phone's own data */
	STAGE_CPU,		/* CPU frequency */
	STAGE_VIDEO,		/* hardware video codecs */
	STAGE_TYPEC,		/* Type-C port: USB PD, devices on the phone */
	STAGE_CLOCKS,		/* switches off what nobody has asked for */
	STAGES
};
#define ANDROID_UP	"RESULT OK   Android finished starting"
static unsigned int skip;	/* stages left out, one bit each */

/*
 * Tells this build from others, whose failures say nothing about this one. Two images may
 * well have the same kernel and differ in this program only.
 */
static int build_tag(void)
{
	static int tag;
	static const char built[] = __DATE__ __TIME__;
	struct utsname u;
	const char *s;

	if (!tag && !uname(&u)) {
		for (s = u.version; *s; s++)
			tag = (tag * 31 + *s) % 1000003;
		for (s = built; *s; s++)
			tag = (tag * 31 + *s) % 1000003;
	}
	/* nor does the same kernel with other data */
	return tag + (access("/fstab.data", F_OK) ? 0 : 5000000);
}

static const char *stage_mark(int stage)
{
	static char mark[48];

	snprintf(mark, sizeof(mark), "SEATEST: stage%d begin %d", stage, build_tag());
	return mark;
}

static const char *skip_mark(int stage)
{
	static char mark[64];

	snprintf(mark, sizeof(mark), "SEATEST: leaving out stage%d %d", stage, build_tag());
	return mark;
}

#define CHARGING	"phone is off and charging"
static int hung_before;	/* the last boot ended in hang_test() */
static const char *hang_mark(void)
{
	static char mark[48];

	snprintf(mark, sizeof(mark), "SEATEST: hang test begin %d", build_tag());
	return mark;
}
static int may_sleep = 1;	/* unless the last boot ended in the sleep test */

/* decide from the last boot's log what to leave out */
static void look_back(void)
{
	static char old[1 << 20];
	char *last = NULL, *s, mark[64];
	int fd, n = 0, r, blame = 0;

	mkdir("/pstore", 0755);
	mount("pstore", "/pstore", "pstore", 0, NULL);
	fd = open("/pstore/console-ramoops-0", O_RDONLY);
	while (fd >= 0 && n < (int)sizeof(old) - 1 &&
	       (r = read(fd, old + n, sizeof(old) - 1 - n)) > 0)
		n += r;
	close(fd);
	for (r = 0; r < n; r++)
		if (!old[r])
			old[r] = ' ';
	old[n] = 0;
	snprintf(mark, sizeof(mark), "SEATEST: sleep test begin %d", build_tag());
	for (s = old, r = 0; (s = strstr(s, mark)); s++)
		last = s;
	snprintf(mark, sizeof(mark), "SEATEST: sleep test end %d", build_tag());
	if (last && !strstr(last, mark))
		may_sleep = 0;
	last = NULL;
	snprintf(mark, sizeof(mark), "SEATEST: leaving out sleep, build %d", build_tag());
	if (strstr(old, mark))
		may_sleep = 0;
	hung_before = !!strstr(old, hang_mark());
	if (hung_before)
		say("RESULT OK   the chip restarted the phone when its kernel hung", "", 0);
	if (!may_sleep)
		say("leaving out sleep,", "build", build_tag());
	for (n = STAGE_DISPLAY; n < STAGES; n++) {
		if (strstr(old, skip_mark(n)))
			skip |= 1u << n;
		s = strstr(old, stage_mark(n));
		if (s && s > last) {
			last = s;
			blame = n;
		}
	}
	if (blame && !strstr(old, "SEATEST: " ANDROID_UP) && !strstr(old, "SEATEST: " CHARGING)) {
		say("RESULT FAIL the previous boot did not get past", stage_mark(blame) + 9, blame);
		skip |= 1u << blame;
	}
	for (n = STAGE_DISPLAY; n < STAGES; n++)
		if (skip & 1u << n)
			say(skip_mark(n) + 9, "", 0);
}

static int newest;	/* the last stage begun, repeated in the log while Android starts */

/* load modules.stage@stage unless a boot failed there */
static int run_stage(int stage)
{
	char list[24], what[24];

	if (skip & 1u << stage)
		return 0;
	if (daily && stage != STAGE_DISPLAY && stage != STAGE_BASE && stage != STAGE_PROXIMITY &&
	    stage != STAGE_DATA)
		return 0;	/* not ours then */
	newest = stage;
	snprintf(what, sizeof(what), "stage%d", stage);
	say(what, "begin", build_tag());
	snprintf(list, sizeof(list), "modules.stage%d", stage);
	snprintf(what, sizeof(what), "stage%d module", stage);
	if (!access("/stage2", F_OK) && stage != STAGE_VENDOR && stage != STAGE_DATA)
		load_modules("/stage2", list, what);
	return 1;
}

/* what init needs in place; returns the newest stage begun */
static int early_stages(void)
{
	/* as early as with kernel 6.6: the secure system may ask for it only once */
	load_modules("/stage2", "modules.early", "early module");
	if (!run_stage(STAGE_DISPLAY) || !run_stage(STAGE_BASE))
		return newest;
	/*
	 * The proximity sensor adds a stream and controls to the sound card,
	 * which Android's audio service only looks at when it starts.
	 */
	run_stage(STAGE_PROXIMITY);
	load_modules("/stage2", "modules.card", "sound card module");
	return newest;
}

/*
 * Put our modules where the ROM's scripts look for them. The vendor_dlkm
 * partition stays as it is, with the modules of the 6.6 kernel.
 */
#define VMODULES "/vendor_dlkm/lib/modules"
static void replace_vendor_modules(void)
{
	int tree, pid, st = 0, n;

	for (n = 0; n < 500 && access("/proc/1/root" VMODULES "/modules.load", F_OK); n++)
		usleep(20000);
	tree = syscall(__NR_open_tree, AT_FDCWD, "/vmod", OPEN_TREE_CLONE);
	run_stage(STAGE_VENDOR);
	pid = fork();
	if (!pid) {
		int r = enter_init_ns();

		if (!r)
			r = syscall(__NR_move_mount, tree, "", AT_FDCWD, VMODULES,
				    MOVE_MOUNT_F_EMPTY_PATH);
		exit(r ? errno : 0);
	}
	waitpid(pid, &st, 0);
	close(tree);
	say(access("/proc/1/root" VMODULES "/vendor.list", F_OK) ?
	    "RESULT FAIL vendor modules" : "RESULT OK   vendor modules", VMODULES, st >> 8);
}

/*
 * Images made with --daily leave everything that the images for daily use have in odm_dlkm
 * to the vendor image, which loads it from there with init.sea618.sh. The PIN was right in
 * the test images and wrong in the daily ones, and this is where they differ.
 */
#define OMODULES "/odm_dlkm/lib/modules"
static void like_daily(void)
{
	char line[64] = "";
	int fd, n;

	for (n = 0; n < 500 && access("/proc/1/root" OMODULES "/modules.load", F_OK); n++)
		usleep(20000);
	fd = open("/proc/1/root" OMODULES "/modules.load", O_RDONLY);
	read(fd, line, sizeof(line) - 1);
	close(fd);
	if (strchr(line, '\n'))
		*strchr(line, '\n') = 0;
	say(line[0] ? "RESULT OK   odm_dlkm is there, first module" :
	    "RESULT FAIL nothing in odm_dlkm", line, n);
	/* what Android writes to a card would stay */
	close(open("/empty.ko", O_WRONLY | O_CREAT, 0644));
	if (!access("/proc/1/root" OMODULES "/mtk-sd.ko", F_OK))
		cover("/empty.ko", OMODULES "/mtk-sd.ko", "SD card driver, by nothing");
}

/* which modules of odm_dlkm are not loaded */
static void report_daily(void)
{
	static char list[16384], live[65536];
	char name[64], *s, *e, *c;
	int fd, n, r, count = 0, lost = 0;

	fd = open("/proc/1/root" OMODULES "/modules.load", O_RDONLY);
	n = read(fd, list, sizeof(list) - 1);
	close(fd);
	list[n > 0 ? n : 0] = 0;
	fd = open("/proc/modules", O_RDONLY);
	live[0] = '\n';
	for (n = 1; n < (int)sizeof(live) - 1 &&
	     (r = read(fd, live + n, sizeof(live) - 1 - n)) > 0; n += r)
		;
	close(fd);
	live[n] = 0;
	for (s = list; (e = strstr(s, ".ko\n")); s = e + 4) {
		*e = 0;
		snprintf(name, sizeof(name), "\n%s ", s);
		for (c = name; *c; c++)
			if (*c == '-')
				*c = '_';
		count++;
		if (!strstr(live, name)) {
			lost++;
			say("module of odm_dlkm not loaded:", s, 0);
		}
	}
	say(lost ? "modules of odm_dlkm missing, of" : "RESULT OK   all modules of odm_dlkm, of",
	    "", count);
}

/* when the memory for the PIN is there, and for whom */
static void watch_pin_memory(void)
{
	static const char *const node[] = { "/proc/1/root/dev/rpmb0", "/proc/1/root/dev/isee_tee0",
					    "/proc/1/root/dev/tz_vfs" };
	unsigned int was[3] = { 0 }, is;
	char who[80];
	struct stat st;
	int i;

	if (fork())
		return;
	for (; now() < 200; usleep(20000)) {
		for (i = 0; i < 3; i++) {
			is = stat(node[i], &st) ? 0 :
			     1u << 31 | (st.st_mode & 0777) << 20 | (st.st_uid & 1023) << 10 |
			     (st.st_gid & 1023);
			if (is == was[i])
				continue;
			was[i] = is;
			snprintf(who, sizeof(who), "%s: mode %x user %d group %d,", node[i] + 12,
				 is ? st.st_mode & 0777 : 0, is ? (int)st.st_uid : -1,
				 is ? (int)st.st_gid : -1);
			say(who, "second", now());
		}
	}
	exit(0);
}

/* devices still waiting for a supplier, for the kernel log */
static void report_deferred(void)
{
	static char old[4096];
	int fd = open("/debug/devices_deferred", O_RDONLY), n, r;

	n = fd < 0 ? 0 : read(fd, old, sizeof(old) - 1);
	close(fd);
	old[n > 0 ? n : 0] = 0;
	for (r = 0, n = 0; old[r]; r++) {
		if (old[r] != '\n')
			continue;
		old[r] = 0;
		say("waiting:", old + n, 0);
		n = r + 1;
	}
}

/* copy the files named in /sea/@name from @src to @dst, with the list itself */
static void copy_list(const char *name, const char *src, const char *dst)
{
	static char list[4096];
	char from[160], to[160], *s, *e;
	int fd, n;

	snprintf(from, sizeof(from), "/sea/%s", name);
	snprintf(to, sizeof(to), "%s/%s", dst, name);
	mkdir(dst, 0755);
	copy(from, to);
	fd = open(from, O_RDONLY);

	n = fd < 0 ? 0 : read(fd, list, sizeof(list) - 1);
	close(fd);
	list[n > 0 ? n : 0] = 0;
	for (s = list; (e = strchr(s, '\n')); s = e + 1) {
		*e = 0;
		snprintf(from, sizeof(from), "%s/%s", src, s);
		snprintf(to, sizeof(to), "%s/%s", dst, s);
		copy(from, to);
	}
}

static void restart(const char *mode)
{
	syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		LINUX_REBOOT_CMD_RESTART2, mode);
	reboot(LINUX_REBOOT_CMD_RESTART);
}

/* READ(10) or WRITE(10) of 4 KiB at @lba, past the cache of the block layer */
static int scsi_4k(int fd, int op, unsigned int lba, int block, void *buf)
{
	struct {
		int id, dir;
		unsigned char cdb_len, sense_len;
		unsigned short iovecs;
		unsigned int len;
		void *data;
		unsigned char *cdb;
		void *sense;
		unsigned int timeout, flags;
		int pack_id;
		void *usr;
		unsigned char status, masked, msg, sense_out;
		unsigned short host, driver;
		int resid;
		unsigned int duration, info;
	} io = { 0 };
	unsigned char cdb[10] = { op, 0, lba >> 24, lba >> 16, lba >> 8, lba,
				  0, 0, 4096 / block, 0 };
	unsigned char sense[32];

	io.id = 'S';
	io.dir = op == 0x2a ? -2 : -3;
	io.cdb_len = sizeof(cdb);
	io.sense_len = sizeof(sense);
	io.len = 4096;
	io.data = buf;
	io.cdb = cdb;
	io.sense = sense;
	io.timeout = 10000;
	if (ioctl(fd, 0x2285 /* SG_IO */, &io))
		return -errno;
	return io.status || io.host || io.driver || io.resid ? -EIO : 0;
}

/*
 * A command for the boot loader stays in misc until recovery removes it, which
 * the storage lock does not let it do, so the phone would go there on every
 * start. Zero the 2 KiB of the command like recovery does and keep the slot data
 * behind them. The kernel lets exactly this write pass.
 */
static void clear_boot_command(void)
{
	static unsigned char a[4096], b[4096], c[4096] __attribute__((aligned(4096)));
	static const char arm[] = "/sys/module/scsi_mod/parameters/sea_misc_write";
	char path[96], val[64], link[256], *s;
	struct stat st;
	long long start = -1;
	int fd, disk, n, i, r, block = 0, lun = -1;

	fd = open("/misc", O_RDONLY);
	n = read(fd, a, sizeof(a));
	fstat(fd, &st);
	close(fd);
	if (n != sizeof(a) || memcmp(a, "boot-", 5)) {
		say("no command in misc, nothing to clear", "", n);
		return;
	}
	/* .../host0/target0:0:0/0:0:0:2/block/sdc/sdc1 */
	snprintf(path, sizeof(path), "/sys/dev/block/%d:%d", major(st.st_rdev),
		 minor(st.st_rdev));
	n = syscall(__NR_readlinkat, AT_FDCWD, path, link, sizeof(link) - 1);
	link[n > 0 ? n : 0] = 0;
	s = strstr(link, "/block/");
	if (s) {
		*s = 0;
		s = strrchr(link, ':');
		lun = s ? atoi(s + 1) : -1;
	}
	strlcat(path, "/start", sizeof(path));
	fd = open(path, O_RDONLY);
	n = read(fd, val, sizeof(val) - 1);
	close(fd);
	if (n > 0) {
		val[n] = 0;
		start = atoi(val);
	}
	/* the whole disk of that partition */
	snprintf(path, sizeof(path), "/sys/dev/block/%d:%d/../dev",
		 major(st.st_rdev), minor(st.st_rdev));
	fd = open(path, O_RDONLY);
	n = read(fd, val, sizeof(val) - 1);
	close(fd);
	val[n > 0 ? n : 0] = 0;
	s = strchr(val, ':');
	if (!s || lun < 0 || start <= 0) {
		say("RESULT FAIL misc not located", link, lun);
		return;
	}
	mknod("/miscdisk", S_IFBLK | 0400, makedev(atoi(val), atoi(s + 1)));
	disk = open("/miscdisk", O_RDONLY);
	ioctl(disk, 0x1268 /* BLKSSZGET */, &block);
	if (disk < 0 || block < 512 || block > 4096 || start * 512 % block) {
		say("RESULT FAIL misc disk", "", block);
		return;
	}
	start = start * 512 / block;
	/* the block address must lead to the very same data */
	r = scsi_4k(disk, 0x28, start, block, b);
	if (r || memcmp(a, b, sizeof(a))) {
		say("RESULT FAIL misc reads differ, not touched", "", r);
		return;
	}
	memset(b, 0, 2048);
	for (i = 0; i < 3; i++) {
		snprintf(val, sizeof(val), "%d %d", lun, (int)start);
		put(arm, val);
		r = scsi_4k(disk, 0x2a, start, block, b);
		scsi_4k(disk, 0x28, start, block, c);
		if (!r && !memcmp(b, c, sizeof(b)))
			break;
	}
	fsync(disk);
	close(disk);
	say(i < 3 ? "RESULT OK   boot command removed from misc, block" :
	    "RESULT FAIL boot command still in misc", "", i < 3 ? (int)start : r);
}

/*
 * Started for recovery: a loop there means that neither Android nor recovery of
 * the installed system works. Do not start either. Repair the clock (done by the
 * RTC driver), hand out the log of the boot that failed and go to fastboot.
 */
static void rescue_boot(void)
{
	static const char *const old[] = { "console-ramoops-0", "console-ramoops",
					   "dmesg-ramoops-0", "dmesg-ramoops-1",
					   "pmsg-ramoops-0" };
	static char bcb[2049];
	char path[64];
	int fd, out, i, n;

	say("RECOVERY BOOT", "cancelled, clock repair and log only", 0);
	say("no recovery in this image,", "it is in the phone's own vendor_boot", 0);
	fd = open("/stage2/modules.rescue", O_WRONLY | O_CREAT, 0600);
	write(fd, "rtc-mt6397.ko\n", 14);
	close(fd);
	load_modules("/stage2", "modules.rescue", "rescue module");

	mkdir("/pstore", 0755);
	mount("pstore", "/pstore", "pstore", 0, NULL);
	out = open("/android.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
	for (i = 0; i < (int)(sizeof(old) / sizeof(old[0])); i++) {
		snprintf(path, sizeof(path), "/pstore/%s", old[i]);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		say("previous boot, found", old[i], 0);
		write(out, "### previous boot ", 18);
		write(out, old[i], strlen(old[i]));
		write(out, "\n", 1);
		copy_fd(fd, out);
		close(fd);
	}
	close(out);

	/* what sent the phone here: command, status and arguments */
	if (!find_part("misc", "/misc")) {
		fd = open("/misc", O_RDONLY);
		n = read(fd, bcb, sizeof(bcb) - 1);
		close(fd);
		for (i = 0; i < n; i++)
			if (bcb[i] == '\n')
				bcb[i] = ' ';
		bcb[31] = bcb[63] = bcb[831] = 0;
		say("misc command:", bcb, n);
		say("misc status:", bcb + 32, 0);
		say("misc arguments:", bcb + 64, 0);
		clear_boot_command();
	}
	while (now() < 50)
		sleep(1);
	export_log(FIRST);
	for (; now() < RESCUE_TIME; sleep(10))
		say("RECOVERY BOOT copy LOG.TXT now, fastboot in",
		    "(seconds)", RESCUE_TIME - now());
	say("restart to", "fastboot", 0);
	sleep(1);
	restart("bootloader");
	exit(0);
}

/* which of the device files Android's camera and sensor parts open exist */
static void report_nodes(void)
{
	static const char *const want[] = {
		"kd_camera_hw", "seninf", "seninf_n3d", "camera-isp", "camera-dip",
		"camera-mfb", "camera-rsc", "camera-fdvt", "camera-mem", "MAINAF",
		"camera_eeprom0", "flashlight", "mtk_mdp", "elliptic0", "elliptic1",
	};
	char path[300], ev[256], *s, *e;
	unsigned int i, seen = 0;
	struct dirent ent, *d;
	DIR *dir = opendir("/sys/dev/char");
	int fd, n;

	while (dir && !readdir_r(dir, &ent, &d) && d) {
		snprintf(path, sizeof(path), "/sys/dev/char/%s/uevent", d->d_name);
		fd = open(path, O_RDONLY);
		n = fd < 0 ? 0 : read(fd, ev, sizeof(ev) - 1);
		close(fd);
		ev[n > 0 ? n : 0] = 0;
		s = strstr(ev, "DEVNAME=");
		if (!s)
			continue;
		s += 8;
		e = strchr(s, '\n');
		if (e)
			*e = 0;
		for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
			if (!strcmp(s, want[i]))
				seen |= 1u << i;
	}
	if (dir)
		closedir(dir);
	for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		say(seen & (1u << i) ? "device there" : "device MISSING", want[i], 0);
}

/*
 * Repeat the newest stage until Android has finished starting. If it never gets
 * there, the next boot finds that line at the end of this one's log and leaves the
 * stage out.
 */
#define UP	"/android.up"
static void watch_android(void)
{
	static char *argv[] = { "sh", "-c",
		"logcat -G 16M; [ \"$(getprop sys.boot_completed)\" = 1 ]", NULL };
	static char *envp[] = { "PATH=/system/bin", NULL };
	int pid, st;

	if (fork())
		return;
	for (; now() < GIVE_UP; sleep(5)) {
		if (now() >= 50)
			say("alive", stage_mark(newest), now());
		pid = fork();
		if (!pid) {
			if (!enter_init_ns())
				execve("/system/bin/sh", argv, envp);
			exit(1);
		}
		st = 1;
		if (waitpid(pid, &st, 0) == pid && !st) {
			close(open(UP, O_WRONLY | O_CREAT, 0600));
			put("/sys/module/reboot/parameters/sea_allow", "1");
			say(ANDROID_UP, "", now());
			exit(0);
		}
	}
	exit(0);
}

static void android_sh(char *cmd)
{
	char *argv[] = { "sh", "-c", cmd, NULL };
	char *envp[] = { "PATH=/system/bin", "ANDROID_ROOT=/system", "ANDROID_DATA=/data", NULL };
	int pid = fork();

	if (!pid) {
		if (!enter_init_ns())
			execve("/system/bin/sh", argv, envp);
		exit(1);
	}
	waitpid(pid, NULL, 0);
}

static int charging;	/* the phone is off and charging, see charging_only() */

static void go_enforcing(const char *enforce)
{
	/* one thing at a time: first the screen and the key have to work there */
	if (charging)
		return;
	say(put(enforce, "1") ? "RESULT FAIL SELinux enforcing" :
	    "RESULT OK   SELinux enforcing from now on", "", now());
}

/*
 * What this image put in place of the ROM's files gets the labels the originals had, or
 * SELinux would refuse it to the services that need it. The files can have theirs once
 * the policy is loaded. The block devices only when ueventd has made them, which is some
 * time later, but still before /data is mounted; and ueventd may label them again.
 *
 * Once those of /data and misc have theirs, SELinux refuses instead of only reporting. The
 * log of the twenty-fourth image, which waited for Android, had no refusal left that was
 * about this image.
 */
#define TYPEC	"/sys/devices/platform/11019000.i2c9/i2c-9/9-004e/typec/port0"
static void label_ours(void)
{
	static const struct { const char *path, *type; } mine[] = {
		{ "/fstab.sea", "vendor_configs_file" }, { "/c2.xml", "vendor_configs_file" },
		{ "/tee.rc", "vendor_configs_file" }, { "/notify.so", "vendor_file" },
		{ "/pin.service", "hal_gatekeeper_default_exec" },
		{ "/vmod", "vendor_file" }, { "/empty.ko", "vendor_file" },
	}, nodes[] = {
		{ "/dev/block/ram0", "userdata_block_device" },
		{ "/dev/block/ram1", "metadata_block_device" },
		{ "/dev/block/ram2", "misc_block_device" },
		{ "/dev/block/dm-200", "metadata_block_device" },
		{ "/dev/block/dm-201", "userdata_block_device" },
		/* the policy knows the port below another device; the USB service and
		 * the one that identifies chargers work with it
		 */
		{ TYPEC, "sysfs_usb_nonplat" }, { TYPEC "/data_role", "sysfs_usb_nonplat" },
		{ TYPEC "/power_role", "sysfs_usb_nonplat" },
	};
	const int data = real_data ? 1 << 4 : 1 << 0, misc = 1 << 2;
	char ents[4096], path[300], who[80];
	int fd, n, i, until, seen = 0, done = 0;

	if (fork())
		return;
	/* the policy is loaded once init has a domain of its own, in its second stage */
	for (n = 0; n < 1000; n++, usleep(20000)) {
		fd = open("/proc/1/attr/current", O_RDONLY);
		i = read(fd, who, sizeof(who) - 1);
		close(fd);
		who[i > 0 ? i : 0] = 0;
		if (strstr(who, ":init:"))
			break;
	}
	for (i = 0; i < (int)(sizeof(mine) / sizeof(mine[0])); i++)
		if (label(mine[i].path, mine[i].type) && errno != ENOENT)
			say("RESULT FAIL label of", mine[i].path, errno);
	fd = open("/vmod", O_RDONLY | O_DIRECTORY);
	while (fd >= 0 && (n = getdents64(fd, (void *)ents, sizeof(ents))) > 0) {
		for (i = 0; i < n;) {
			struct linux_dirent64 *d = (void *)(ents + i);

			i += d->d_reclen;
			if (d->d_name[0] == '.')
				continue;
			snprintf(path, sizeof(path), "/vmod/%s", d->d_name);
			label(path, "vendor_file");
		}
	}
	close(fd);
	if (enter_init_ns())
		exit(1);
	for (until = now() + 90; now() < until; usleep(20000)) {
		for (i = 0; i < (int)(sizeof(nodes) / sizeof(nodes[0])); i++) {
			n = syscall(__NR_getxattr, nodes[i].path, "security.selinux", who,
				    sizeof(who) - 1);
			if (n <= 0)
				continue;
			who[n] = 0;
			if (strstr(who, nodes[i].type)) {
				seen |= 1 << i;
				continue;
			}
			if (label(nodes[i].path, nodes[i].type)) {
				say("RESULT FAIL label of", nodes[i].path, errno);
				exit(1);
			}
			if (!(seen & 1 << i))
				say("RESULT OK   label of", nodes[i].path, now());
			seen |= 1 << i;
		}
		if (!done && (seen & data) && (seen & misc)) {
			done = 1;
			go_enforcing("/sys/fs/selinux/enforce");
		}
	}
	exit(0);
}

/*
 * What apps fetched now would be gone from the servers and, after the restart, from
 * the phone as well. So only the system has a network: calls, their registration and
 * the modem. Android's own rules come later and clear the list, hence again and again.
 */
#define APPS_OFFLINE	"/apps.offline"
static void keep_apps_offline(void)
{
	static char *argv[] = { "sh", "-c",
		"for i in iptables ip6tables; do"
		" $i -w 2 -C OUTPUT ! -o lo -m owner --uid-owner 10000-4294967294 -j REJECT 2>/dev/null ||"
		" $i -w 2 -I OUTPUT 1 ! -o lo -m owner --uid-owner 10000-4294967294 -j REJECT || exit 1; done", NULL };
	static char *envp[] = { "PATH=/system/bin", NULL };
	int pid, st, ok = 0, failed = 0;

	if (fork())
		return;
	for (;; sleep(ok && now() > 120 ? 10 : 1)) {
		pid = fork();
		if (!pid) {
			int null = open("/null", O_WRONLY | O_CREAT, 0600);

			dup2(null, 2);
			if (!enter_init_ns())
				execve("/system/bin/sh", argv, envp);
			exit(1);
		}
		st = 1;
		waitpid(pid, &st, 0);
		if (!st && !ok++) {
			close(open(APPS_OFFLINE, O_WRONLY | O_CREAT, 0600));
			say("RESULT OK   apps have no network", "", now());
		}
		if (!st)
			failed = 0;
		/* better no network at all than one that empties the mail box */
		else if (now() > 60 && ++failed == 10) {
			unlink(APPS_OFFLINE);
			say("RESULT FAIL apps would have a network, radio goes off", "", now());
			android_sh("svc wifi disable; svc data disable; cmd connectivity airplane-mode enable");
			ok = 0;
			failed = -120;	/* seconds until the next look at it */
		}
	}
}

/* gives each @file of each device below @dir the label @type; how many there were */
static int label_class(const char *dir, const char *const *file, int files, const char *type)
{
	char ents[4096], path[160];
	int fd = open(dir, O_RDONLY | O_DIRECTORY), n, i, k, count = 0;

	while (fd >= 0 && (n = getdents64(fd, (void *)ents, sizeof(ents))) > 0) {
		for (i = 0; i < n;) {
			struct linux_dirent64 *d = (void *)(ents + i);

			i += d->d_reclen;
			if (d->d_name[0] == '.')
				continue;
			for (k = 0; k < files; k++) {
				snprintf(path, sizeof(path), "%s/%s%s", dir, d->d_name, file[k]);
				count += !label(path, type);
			}
		}
	}
	close(fd);
	return count;
}

/*
 * Android's sleep service reads who kept the phone awake from below each device, and the
 * health service what kind each power supply is. The policy names the places of the 6.6
 * kernel's drivers; here some are elsewhere. New ones come with each device that is plugged
 * in, or whenever a program wants one.
 */
static void label_wakeups(void)
{
	static const char *const wakeup[] = {
		"", "/name", "/active_count", "/event_count", "/wakeup_count", "/expire_count",
		"/active_time_ms", "/total_time_ms", "/max_time_ms", "/last_change_ms",
		"/prevent_suspend_time_ms",
	};
	static const char *const supply[] = { "", "/type", "/online" };
	static int was;
	int count = label_class("/sys/class/wakeup", wakeup, 11, "sysfs_wakeup") +
		    label_class("/sys/class/power_supply", supply, 3, "sysfs_batteryinfo");

	if (count != was)
		say("labels for the sleep and health services:", "", count);
	was = count;
}

/*
 * Sleep, step by step, as the phone may not come back from it. First the modules that let
 * the firmware switch off the processors; it refuses every try without them, awake or
 * asleep. Then stop all devices, then get everything ready, two seconds each, without
 * really going to sleep. Then once for real, with the clock to end it. The kernel log tells
 * which driver does not manage. If all of that worked, Android may from then on put the
 * phone to sleep whenever it likes.
 *
 * As soon as the screen has been off for a while, which is when Android would do it; after
 * SUSPEND_AT it is switched off for that.
 */
#ifndef SLEEP_FROM
#define SLEEP_FROM	110
#endif
#ifndef SUSPEND_AT
#define SUSPEND_AT	1200
#endif
#define SLEEP_TIME	20
#define RTC		"/sys/class/rtc/rtc0/"

static int number(const char *path)
{
	char val[24] = "";
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return -1;
	read(fd, val, sizeof(val) - 1);
	close(fd);
	return atoi(val);
}

/* how often each state of the first small and the first big core was entered, and refused */
static int idle_counts(const char *when)
{
	static const int core[] = { 0, 6 };
	char path[96], text[160], *t = text;
	int c, i, used, all = 0;

	for (c = 0; c < 2; c++)
		for (i = 1; i < 5; i++) {
			snprintf(path, sizeof(path),
				 "/sys/devices/system/cpu/cpu%d/cpuidle/state%d/usage", core[c], i);
			used = number(path);
			all += used > 0 ? used : 0;
			strcpy(strrchr(path, '/'), "/rejected");
			t += snprintf(t, text + sizeof(text) - t, " %d-%d", used, number(path));
		}
	say(when, text, all);
	return all;
}

/* a boot that ends between these two leaves the test out next time */
static void sleep_mark(int begin, const char *what)
{
	char mark[48];

	snprintf(mark, sizeof(mark), "sleep test %s %d", begin ? "begin" : "end", build_tag());
	say(mark, what, now());
}

/* the module that tells the firmware it may switch off processors */
static void let_processors_off(void)
{
	int n;

	sleep_mark(1, "processors");
	idle_counts("processors off, before (used-refused):");
	load_modules("/stage2", "modules.sleep", "sleep module");
	/* it waits for the power firmware first */
	for (n = 0; n < 20; n++) {
		sleep(1);
		if (number("/sys/devices/system/cpu/cpu0/cpuidle/state1/usage") > 0)
			break;
	}
	n = idle_counts("processors off, after (used-refused):");
	say(n ? "RESULT OK   processors are switched off when idle" :
		"RESULT FAIL the firmware still refuses to switch processors off", "", n);
	sleep_mark(0, "processors");
}

static int screen_off(void)
{
	return number("/sys/class/leds/lcd-backlight/brightness") <= 0;
}

/*
 * One step of putting the phone to sleep. 0: it works, 1: a driver or something else
 * refused, 2: the screen came on, which says nothing.
 */
static int sleep_step(const char *step)
{
	const int real = !strcmp(step, "none");
	char alarm[16], why[64];
	int start, slept, fd, n, failed;

	sleep_mark(1, real ? "real sleep" : step);
	/* show which driver it stops at; the kernel restarts if one takes 25 s */
	put("/sys/module/printk/parameters/console_suspend", "N");
	put("/sys/module/pm/parameters/dpm_watchdog_enabled", "Y");
	put("/sys/module/suspend/parameters/pm_test_delay", "2");
	put("/sys/power/pm_print_times", "1");
	put("/sys/power/pm_test", step);
	start = number(RTC "since_epoch");
	if (real) {
		put("/sys/module/suspend/parameters/sea_allow", "1");
		put(RTC "wakealarm", "0");
		snprintf(alarm, sizeof(alarm), "+%d", SLEEP_TIME);
		if (put(RTC "wakealarm", alarm))
			say("no alarm to wake up,", "the power key has to", errno);
	}
	failed = put("/sys/power/state", "mem") ? 1 : 0;
	n = errno;
	slept = number(RTC "since_epoch") - start;
	put("/sys/power/pm_test", "none");
	put("/sys/power/pm_print_times", "0");
	if (real)
		put(RTC "wakealarm", "0");
	if (failed && !screen_off())
		failed = 2;
	say(!failed ? "RESULT OK   suspend test" : failed == 1 ? "RESULT FAIL suspend test" :
	    "the screen came on, once more later: suspend test",
	    real ? "real sleep, seconds on the clock:" : step, real ? slept : failed ? n : 0);
	if (failed == 1) {
		fd = open("/sys/power/suspend_stats/last_failed_dev", O_RDONLY);
		n = read(fd, why, sizeof(why) - 1);
		close(fd);
		why[n > 0 ? n - 1 : 0] = 0;
		say("last device that refused:", why, n);
	}
	sleep_mark(0, step);
	return failed;
}

/* a call must not be cut off by the test above */
#define CALL_STATE	"/debug/asoc/mt6781-mt6366/Hostless_Speech/state"
static int in_call(void)
{
	char val[1024] = "";
	int fd = open(CALL_STATE, O_RDONLY);

	if (fd < 0)
		return 0;
	read(fd, val, sizeof(val) - 1);
	close(fd);
	return !!strstr(val, "State: start");
}

/*
 * Someone who plugs the phone into a computer wants the log as it is now, not as it
 * was at the last step of the plan: the interesting things happen in between.
 */
static void fresh_log_on_plug(void)
{
	static int was = 1, last;
	int on = number("/sys/class/power_supply/usb/online");

	if (on == 1 && was == 0 && now() - last > 30) {
		last = now();
		say("cable plugged in, log up to now", "", last);
		export_log(REFRESH);
	}
	was = on;
}

/*
 * Should a refusal keep Android from starting, better a run that only reports than none.
 * And if it could not be made to refuse early, then when Android is up.
 */
#ifndef PATIENCE
#define PATIENCE	140
#endif
#define ENFORCE	"/proc/1/root/sys/fs/selinux/enforce"
static void watch_enforcing(void)
{
	static int over;

	if (over)
		return;
	if (!access(UP, F_OK)) {
		over = 1;
		if (number(ENFORCE) == 0)
			go_enforcing(ENFORCE);
	} else if (now() > PATIENCE && number(ENFORCE) == 1) {
		over = 1;
		say(put(ENFORCE, "0") ? "RESULT FAIL SELinux still refuses" :
		    "RESULT FAIL Android does not start, SELinux only reports from now on",
		    "", now());
	}
}

/*
 * Each time the screen has been off for a while: the next step, and the ones after it as
 * long as they work and the screen stays off. Someone who picks up the phone in between
 * only delays that. Once it has slept and woken up, Android may do it.
 */
static void sleep_test_when_idle(void)
{
	static const char *const step[] = { "devices", "platform", "none" };
	const int steps = sizeof(step) / sizeof(step[0]);
	static int over, off, next, refused, wait, forced;
	int ret = 0;

	if (over || now() < SLEEP_FROM || access(UP, F_OK))
		return;
	if (!may_sleep) {
		say("the last boot ended in the sleep test,", "left out this time", 0);
		over = 1;
		return;
	}
	if (!next) {
		next = 1;
		let_processors_off();
	}
	off = screen_off() ? off + 1 : 0;
	if (now() < wait || in_call())
		return;
#ifndef ANY_CABLE
	if (number("/sys/class/power_supply/usb/online") == 1 || port_is_host())
		return;
#endif
	if (off < 6) {
		if (now() < SUSPEND_AT || forced)
			return;
		forced = 1;
		android_sh("timeout 5 input keyevent SLEEP");
		sleep(4);
	}
	while (next <= steps && !(ret = sleep_step(step[next - 1]))) {
		next++;
		sleep(1);
		if (next <= steps && !screen_off())
			return;
	}
	if (ret) {
		put("/sys/module/suspend/parameters/sea_allow", "0");
		/* something may just be busy, a message from the modem for example */
		wait = now() + (ret == 1 && ++refused > 5 ? 60 : 4);
		if (ret == 1)
			export_log(REFRESH);
		return;
	}
	over = 1;
	idle_counts("processors off, at the end (used-refused):");
	put("/sys/power/wake_unlock", "sealog");
	say("RESULT OK   Android may put the phone to sleep now", "", now());
	if (forced)
		android_sh("timeout 5 input keyevent WAKEUP");
	export_log(REFRESH);
}

/* in a process of its own, should a write never come back */
static void write_test_once(void)
{
	static int done;

	if (done || charging || access(UP, F_OK))
		return;
	done = 1;
	if (!fork())
		exit(write_test());
}

/*
 * Does the chip restart a phone whose kernel does nothing any more? Once, half an hour after
 * the start, and only with Android running: the next boot tells from what is left of the log.
 */
#ifndef HANG_AT
#define HANG_AT		1800
#endif
static void hang_test(void)
{
	static int over;

	if (over || !daily || hung_before || charging || now() < HANG_AT || access(UP, F_OK) ||
	    in_call())
		return;
	over = 1;
	export_log(REFRESH);
	say(hang_mark() + 9, "", now());
	sleep(2);
	put("/sys/module/reboot/parameters/sea_hang", "1");
	say("RESULT FAIL the kernel did not hang when told to", "", now());
}

static void pause_a_second(void)
{
	static int labels;

	sleep(1);
	watch_enforcing();
	if (access(G, F_OK))
		return;
	fresh_log_on_plug();
	if (!access(UP, F_OK) && now() >= labels) {
		labels = now() + 60;
		label_wakeups();
	}
	write_test_once();
	sleep_test_when_idle();
	hang_test();
}

/*
 * The vendor's gauge program keeps the battery's charge cycles in this file: 65 numbers,
 * the third is its size and the twelfth the cycles.
 */
static void battery_cycles(void)
{
	/* the one with a 0 belongs to the vendor of today, the other to an older one */
	int old[65] = { 0 }, fd = open("/nv/nvcfg/fg/old_fg_data0", O_RDONLY), n;
	char val[12];

	n = read(fd, old, sizeof(old));
	close(fd);
	if (n != sizeof(old) || old[2] != n || old[11] < 0 || old[11] > 5000) {
		say("no charge cycles of the battery known,", "bytes in the file:", n);
		return;
	}
	snprintf(val, sizeof(val), "%d", old[11]);
	say(put("/sys/module/sea_battery/parameters/cycles", val) ?
	    "RESULT FAIL charge cycles" : "RESULT OK   charge cycles", val, 0);
}

/*
 * The phone was off and a cable was plugged in: the boot loader starts Android only as far
 * as the program that shows the battery. That one restarts or switches off the phone.
 */
static int charging_only(void)
{
	unsigned char tag[16] = { 0 };	/* size, tag, mode, type; little endian */
	static char args[8192];
	int fd = open("/proc/device-tree/chosen/atag,boot", O_RDONLY), n;

	read(fd, tag, sizeof(tag));
	close(fd);
	fd = open("/proc/cmdline", O_RDONLY);
	n = read(fd, args, sizeof(args) - 1);
	close(fd);
	args[n > 0 ? n : 0] = 0;
	return tag[8] == 8 || tag[8] == 9 || !!strstr(args, "androidboot.mode=charger");
}

/* the kernel keeps init around when it dies, see do_exit() */
static int init_died(void)
{
	char buf[512], *s;
	unsigned int flags = 0;
	int fd = open("/proc/1/stat", O_RDONLY), n = read(fd, buf, sizeof(buf) - 1);

	close(fd);
	buf[n > 0 ? n : 0] = 0;
	s = strrchr(buf, ')');		/* then state, 5 numbers and the flags */
	for (n = 0; s && n < 7; n++)
		s = strchr(s + 1, ' ');
	if (s)
		flags = strtoul(s + 1, NULL, 10);
	return !!(flags & 0x4);		/* PF_EXITING */
}

static void collector(int ready, int rescue)
{
	int n, pid, st = 0, late, dead = 0, until = GIVE_UP;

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
	mkdir("/h/debug", 0755);
	mount("debugfs", "/h/debug", "debugfs", 0, NULL);
	mknod("/h/kmsg", S_IFCHR | 0600, makedev(1, 11));
	copy("/sea/fstab.sea", "/h/fstab.sea");
	if (!access("/sea/fstab.data", R_OK))
		copy("/sea/fstab.data", "/h/fstab.data");
	copy("/sea/fat.hdr", "/h/fat.hdr");
	daily = !access("/sea/daily", F_OK);
	if (!access("/sea/notify.so", R_OK)) {
		copy("/sea/notify.so", "/h/notify.so");
		chmod("/h/notify.so", 0644);
	}
	for (n = STAGE_DISPLAY; n < STAGES; n++) {
		char list[24];

		snprintf(list, sizeof(list), "modules.stage%d", n);
		if (n != STAGE_VENDOR && n != STAGE_DATA)
			copy_list(list, "/sea", "/h/stage2");
	}
	copy_list("modules.early", "/sea", "/h/stage2");
	copy_list("modules.card", "/sea", "/h/stage2");
	copy_list("modules.sleep", "/sea", "/h/stage2");
	if (!daily)
		copy_list("vendor.list", "/sea/vendor", "/h/vmod");
	/* own root, so init emptying the ramdisk cannot affect us */
	chdir("/h");
	mount(".", "/", NULL, MS_MOVE, NULL);
	chroot(".");
	put("/proc/sys/kernel/printk_devkmsg", "on\n");
	put("/proc/self/oom_score_adj", "-1000");
	/* the kernel refuses to suspend; this keeps Android from asking for it */
	put("/sys/power/wake_lock", "sealog");
	follow_kmsg();
	if (!rescue)
		follow_logcat();
	if (rescue)
		rescue_boot();
	look_back();
	pid = fork();
	if (!pid)
		exit(early_stages());
	for (n = 0; n < 2000 && waitpid(pid, &st, WNOHANG) != pid; n++)
		usleep(20000);
	newest = n == 2000 ? STAGE_BASE : st >> 8;
	if (n == 2000)
		say("RESULT FAIL display drivers hang, starting Android anyway", "", 0);
	/* the sensors, the modem and the rest hang on the first two */
	late = n < 2000 && !(skip & (1u << STAGE_DISPLAY | 1u << STAGE_BASE));
	charging = charging_only();
	if (charging) {
		say(CHARGING, "", 0);
		put("/sys/module/reboot/parameters/sea_allow", "1");
	}
	if (!access("/fstab.data", R_OK) && late && !charging && run_stage(STAGE_DATA))
		real_data = !open_real_data();
	write(ready, real_data ? "D" : "1", 1);
	close(ready);

	copy_misc();
	copy_frp();
	replace_fstab();
	if (daily)
		like_daily();
	replace_notify_lib();
	if (!daily)
		replace_codec_manifest(late &&
				       !(skip & (1u << STAGE_CAMERA | 1u << STAGE_VIDEO)) &&
				       !access("/stage2/mtk-vcu.ko", R_OK));
	open_tee_storage();
	if (real_data)
		guard_pin();
	if (daily) {
		open_pin_memory();
		watch_pin_memory();
	}
	if (late && !(skip & 1u << STAGE_VENDOR) &&
	    !access("/vmod/vendor.list", F_OK))
		replace_vendor_modules();
	label_ours();
	mount_calibration();
	if (late && !daily) {
		run_stage(STAGE_SENSORS);
		open_pin_memory();
		run_stage(STAGE_MODEM);
		run_stage(STAGE_SLOTS);
		run_stage(STAGE_TYPEC);
		run_stage(STAGE_THERMAL);
		run_stage(STAGE_CAMERA);
		/* its secure memory calls and clocks are in a module of the cameras */
		if (!(skip & 1u << STAGE_CAMERA))
			run_stage(STAGE_VIDEO);
		/* last, as it touches what the whole system runs on */
		run_stage(STAGE_CPU);
		/* The boot loader leaves clocks on, and any one of them keeps the phone from
		 * sleeping deeply. After the drivers have taken theirs, and with the screen on:
		 * those of the display cannot be reached when it is off.
		 */
		if (!charging)
			run_stage(STAGE_CLOCKS);
		report_nodes();
	}
	if (!daily)
		battery_cycles();
	if (charging)
		until = 24 * 3600;
	if (real_data) {
		until = DATA_TIME;
		keep_apps_offline();
	}
	claim_connsys();
	watch_android();
	for (n = 0; n < (int)(sizeof(plan) / sizeof(plan[0])); n++) {
		while (now() < plan[n].when) {
			pause_a_second();
			/* repeats the stage, the first mention may scroll away */
			if (!dead && init_died()) {
				dead = 1;
				until = now() + 300;
				say("RESULT FAIL Android's init died,",
				    "log drive follows, fastboot in 5 minutes", 0);
			}
			if (dead && !n)
				break;
			if (!n && newest && !charging)
				say("alive", stage_mark(newest), now());
			if (now() > until)
				restart("bootloader");
		}
		if (access(UP, F_OK) && now() > 100 && !charging) {
			say("Android is not up yet, blocked tasks:", "", now());
			put("/proc/sysrq-trigger", "w");
		}
		run_android_dump();
		export_log(plan[n].step);
		if (!n && newest) {
			report_deferred();
			if (daily) {
				report_nodes();
				report_daily();
			}
			say("stage2", "end", 0);
		}
	}
	while (now() < until)
		pause_a_second();
	restart("bootloader");
	exit(0);
}

/* the boot loader adds this option unless it starts the phone for recovery */
static int recovery_boot(void)
{
	static char cmd[8192];
	int fd, n = 0, r;

	mkdir("/sea/proc", 0755);
	mount("proc", "/sea/proc", "proc", 0, NULL);
	fd = open("/sea/proc/cmdline", O_RDONLY);
	while (n < (int)sizeof(cmd) - 1 &&
	       (r = read(fd, cmd + n, sizeof(cmd) - 1 - n)) > 0)
		n += r;
	close(fd);
	umount2("/sea/proc", 2 /* MNT_DETACH */);
	cmd[n] = 0;
	return n > 0 && !strstr(cmd, "androidboot.force_normal_boot=1");
}

int main(void)
{
	char *argv[] = { "/init", NULL }, *envp[] = { NULL };
	int p[2], rescue;
	char c;

	mknod("/sea/kmsg", S_IFCHR | 0600, makedev(1, 11));
	klog = open("/sea/kmsg", O_WRONLY | O_CLOEXEC);
	say("android wrapper", "started", 0);
	rescue = recovery_boot();
	load_modules("/sea", "modules.load", "module");
	if (!rescue) {
		fill_ram("/sea/data.pk", 0);
		fill_ram("/sea/metadata.pk", 1);
	}
	pipe(p);
	if (!fork()) {
		close(p[0]);
		collector(p[1], rescue);
	}
	while (rescue)
		if (waitpid(-1, NULL, 0) < 0)
			sleep(1);
	close(p[1]);
	c = 0;
	read(p[0], &c, 1);
	close(p[0]);
	if (c == 'D') {		/* the collector swapped the disks */
		static const char *const f[] = { "/first_stage_ramdisk/fstab.mt6781",
						 "/first_stage_ramdisk/fstab.emmc" };

		for (rescue = 0; rescue < 2; rescue++) {
			unlink(f[rescue]);
			copy("/sea/fstab.data", f[rescue]);
		}
	}
	say("starting", "/init.real", 0);
	execve("/init.real", argv, environ ? environ : envp);
	say("exec failed", "/init.real", errno);
	for (;;)
		sleep(60);
}
