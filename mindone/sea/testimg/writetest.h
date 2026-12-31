/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Can this kernel be trusted with writing to the phone's storage?
 *
 * Nothing it has done so far tells: it only ever read. So write to 8 MiB in the middle of
 * the partition for crash dumps, which nobody else uses, and put back what was there. The
 * kernel refuses every other write meanwhile, see sea_scratch in scsi_lib.c.
 *
 * Android's /data is encrypted by the storage controller itself. Let it write that way,
 * read what arrived there as it is, and decrypt that by software; and the reverse. Both
 * have to give what was written, or this kernel and the phone's own would not be able to
 * read each other's files.
 */
#define TEST_PART	"expdb"
#define TEST_LEN	(8 << 20)
#define TEST_CHUNK	(512 << 10)
#define TEST_RAM	3		/* the RAM disk for what software decrypts */

static unsigned char *test_was, *test_out, *test_in;

static void test_fill(unsigned long long seed)
{
	unsigned long long *p = (void *)test_out;
	unsigned int i;

	for (i = 0; i < TEST_LEN / 8; i++) {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		p[i] = seed;
	}
}

/* past every cache of the kernel, to or from the start of @node plus @from */
static int test_io(const char *node, unsigned char *buf, int wr, unsigned long long from)
{
	int fd = open(node, (wr ? O_WRONLY : O_RDONLY) | O_DIRECT), at, r = 0;

	if (fd < 0)
		return errno;
	for (at = 0; !r && at < TEST_LEN; at += TEST_CHUNK) {
		lseek(fd, from + at, SEEK_SET);
		if ((wr ? write(fd, buf + at, TEST_CHUNK) :
			  read(fd, buf + at, TEST_CHUNK)) != TEST_CHUNK)
			r = errno ? errno : EIO;
	}
	if (wr && fsync(fd) && !r)
		r = errno;
	close(fd);
	return r;
}

/* single blocks all over the place, the way a file system does it */
static int test_small(const char *node)
{
	int fd = open(node, O_WRONLY | O_DIRECT), i, at, r = 0;

	if (fd < 0)
		return errno;
	for (i = 0; !r && i < TEST_LEN / 4096; i++) {
		at = i * 1543 % (TEST_LEN / 4096) * 4096;
		lseek(fd, at, SEEK_SET);
		if (write(fd, test_out + at, 4096) != 4096 || (i % 64 == 63 && fsync(fd)))
			r = errno ? errno : EIO;
	}
	if (fsync(fd) && !r)
		r = errno;
	close(fd);
	return r;
}

static int test_result(const char *what, int err)
{
	if (!err)
		err = memcmp(test_out, test_in, TEST_LEN) ? EILSEQ : 0;
	say(err ? "RESULT FAIL storage:" : "RESULT OK   storage:", what, err);
	return err;
}

/* /@node encrypts with @key what goes to @start of the device @dev, or decrypts it */
static int test_crypt(const char *node, const char *key, const char *dev,
		      unsigned long long start)
{
	char params[256];

	snprintf(params, sizeof(params), "aes-xts-plain64 %s 0 %s %llu 2 sector_size:4096 "
		 "iv_large_sectors", key, dev, start);
	return dm_make("sea-crypt", 203, "default-key", TEST_LEN / 512, params) ||
	       dm_node(node, 203);
}

static unsigned long long test_number(const char *path)
{
	char val[24] = "";
	int fd = open(path, O_RDONLY);

	read(fd, val, sizeof(val) - 1);
	close(fd);
	return strtoull(val, NULL, 10);
}

static int test_steps(const char *raw, const char *dev, unsigned long long start)
{
	unsigned char bits[64];
	char key[129], ram[16];
	struct timespec a, b;
	int fd, i, r, ms;

	test_fill(0x5ea6186181ULL);
	clock_gettime(CLOCK_MONOTONIC, &a);
	r = test_io("/w.plain", test_out, 1, 0);
	clock_gettime(CLOCK_MONOTONIC, &b);
	ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
	say("storage: MB/s written:", "", TEST_LEN / 1000 / (ms ? ms : 1));
	if (test_result("large writes", r ? r : test_io(raw, test_in, 0, start * 512)))
		return -1;
	test_fill(0x5ea6186182ULL);
	r = test_small("/w.plain");
	if (test_result("small writes", r ? r : test_io(raw, test_in, 0, start * 512)))
		return -1;

	fd = open("/urandom", O_RDONLY);
	r = read(fd, bits, sizeof(bits));
	close(fd);
	if (r != sizeof(bits))
		return -1;
	for (i = 0; i < 128; i++)
		key[i] = "0123456789abcdef"[bits[i / 2] >> 4 * (i & 1) & 15];
	key[i] = 0;
	snprintf(ram, sizeof(ram), "1:%d", TEST_RAM);

	/* the controller encrypts, software decrypts what is on the storage */
	test_fill(0x5ea6186183ULL);
	r = test_crypt("/w.hard", key, dev, start);
	r = r ? EINVAL : test_small("/w.hard");
	dm_drop("sea-crypt");
	r = r ? r : test_io(raw, test_in, 0, start * 512);
	if (!r && !memcmp(test_in, test_out, TEST_LEN))
		r = ENOKEY;		/* nothing has encrypted it */
	r = r ? r : test_io("/w.ram", test_in, 1, 0);
	r = r ? r : test_crypt("/w.soft", key, ram, 0) ? EINVAL :
		    test_io("/w.soft", test_in, 0, 0);
	if (test_result("written encrypted, decrypted by software", r))
		return -1;

	/* software encrypts, the controller decrypts */
	test_fill(0x5ea6186184ULL);
	r = test_io("/w.soft", test_out, 1, 0);
	dm_drop("sea-crypt");
	r = r ? r : test_io("/w.ram", test_in, 0, 0);
	r = r ? r : test_io("/w.plain", test_in, 1, 0);
	r = r ? r : test_crypt("/w.hard", key, dev, start) ? EINVAL :
		    test_io("/w.hard", test_in, 0, 0);
	dm_drop("sea-crypt");
	return test_result("encrypted by software, read decrypted", r);
}

/* 0 if the storage can be written to like that */
static int write_test(void)
{
	static const char allow[] = "/sys/module/scsi_mod/parameters/sea_scratch";
	unsigned long long start, size;
	char dev[24], path[96], way[256] = "", val[64], *s;
	struct stat st;
	int r = -1, n;

	if (find_part(TEST_PART, "/w.raw") || stat("/w.raw", &st))
		return -1;
	snprintf(dev, sizeof(dev), "%d:%d", (int)major(st.st_rdev), (int)minor(st.st_rdev));
	snprintf(path, sizeof(path), "/sys/dev/block/%s/size", dev);
	size = test_number(path);
	snprintf(path, sizeof(path), "/sys/dev/block/%s", dev);
	n = syscall(__NR_readlinkat, AT_FDCWD, path, way, sizeof(way) - 1);
	way[n > 0 ? n : 0] = 0;
	s = strstr(way, "/block/");		/* ".../0:0:0:2/block/sdc/sdc7" */
	while (s && s > way && s[-1] != ':')
		s--;
	if (!s || size < 5 * (TEST_LEN / 1024)) {	/* some room at both ends */
		say("RESULT FAIL storage: no room for a test in", TEST_PART, (int)(size >> 11));
		return -1;
	}
	n = atoi(s);				/* the logical unit */
	start = size / 2 & ~2047ULL;
	snprintf(path, sizeof(path), "/sys/dev/block/%s/start", dev);

	test_was = mmap(NULL, 3 * TEST_LEN, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (test_was == MAP_FAILED)
		return -1;
	test_out = test_was + TEST_LEN;
	test_in = test_out + TEST_LEN;
	mknod("/urandom", S_IFCHR | 0400, makedev(1, 9));
	mknod("/w.ram", S_IFBLK | 0600, makedev(1, TEST_RAM));
	if (test_io("/w.raw", test_was, 0, start * 512)) {
		say("RESULT FAIL storage: cannot read", TEST_PART, errno);
		return -1;
	}
	say("storage: test in the middle of " TEST_PART ", MiB:", "", (int)(size >> 11));
	snprintf(val, sizeof(val), "%d %llu %d", n, (test_number(path) + start) / 8,
		 TEST_LEN / 4096);
	if (put(allow, val))
		return -1;
	snprintf(val, sizeof(val), "%s %llu", dev, start);
	if (!dm_make("sea-plain", 202, "linear", TEST_LEN / 512, val) &&
	    !dm_node("/w.plain", 202)) {
		r = test_steps("/w.raw", dev, start);
		memcpy(test_out, test_was, TEST_LEN);
		n = test_io("/w.plain", test_out, 1, 0);
		n = n ? n : test_io("/w.raw", test_in, 0, start * 512);
		if (test_result("put back what was there", n))
			r = -1;
	}
	dm_drop("sea-plain");
	put(allow, "0 0 0");
	return r;
}
