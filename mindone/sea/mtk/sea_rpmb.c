// SPDX-License-Identifier: GPL-2.0
/*
 * /dev/rpmb0 for the secure system (Microtrust) of the Redmi Note 12S.
 *
 * It keeps the lock screen's records in the replay protected memory of the UFS
 * storage. Its daemon carries the signed 512-byte frames between the two, over the
 * interface of MediaTek's drivers/char/rpmb/rpmb-mtk.c. Nothing is signed or checked
 * here: the key is known to the storage and to the secure system only.
 *
 * No writing before reading has worked in this boot. A bring-up kernel only reads until
 * allow_write is set, and has a lock of its own (see scsi_lib.c). The key is never set.
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <scsi/scsi_cmnd.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include <scsi/scsi_proto.h>
#include <ufs/ufshcd.h>

/* as in the module of the phone's 6.6 kernel; the 4.19 kernel had 5 to 9 */
#define SOTER_WRITE		0x55
#define SOTER_READ		0x56
#define SOTER_COUNTER		0x57
#define SOTER_MAX_FRAMES	0x58	/* how many go in one write */
#define SOTER_SET_KEY		0x59

#define RPMB_LUN		0xc144
#define RPMB_PROTOCOL		0xec
#define MAX_FRAMES		64

enum { REQ_KEY = 1, REQ_COUNTER, REQ_WRITE, REQ_READ, REQ_RESULT, ANSWER = 0x100 };

struct frame {
	u8 stuff[196], mac[32], data[256], nonce[16];
	__be32 counter;
	__be16 address, blocks, result, type;
} __packed;
static_assert(sizeof(struct frame) == 512);

static bool allow_write = !IS_ENABLED(CONFIG_ARM64_SEA_BRINGUP);
module_param(allow_write, bool, 0600);
static bool read_works;
module_param(read_works, bool, 0400);

static DEFINE_MUTEX(lock);	/* a request and its answer are two commands */

/*
 * After a reset the storage answers the first command for each of its parts with "unit
 * attention" and does not carry it out. MediaTek's driver repeats it, and so does this one:
 * the secure system takes an error here for a broken record, and refuses the PIN.
 */
static int transfer(struct scsi_device *sdev, bool out, struct frame *f, int n)
{
	struct scsi_sense_hdr sense = {};
	const struct scsi_exec_args args = { .sshdr = &sense };
	u8 cdb[12] = { out ? SECURITY_PROTOCOL_OUT : SECURITY_PROTOCOL_IN, RPMB_PROTOCOL };
	int ret, left = 10;

	put_unaligned_be16(1, &cdb[2]);
	put_unaligned_be32(n * sizeof(*f), &cdb[6]);
	do {
		ret = scsi_execute_cmd(sdev, cdb, out ? REQ_OP_DRV_OUT : REQ_OP_DRV_IN, f,
				       n * sizeof(*f), 30 * HZ, 3, &args);
	} while (ret > 0 && scsi_sense_valid(&sense) && sense.sense_key == UNIT_ATTENTION &&
		 --left);
	if (ret || left < 10)
		pr_info("sea-rpmb: %s: %#x, sense %x/%02x/%02x, %d repeats\n",
			out ? "out" : "in", ret, sense.sense_key, sense.asc, sense.ascq,
			10 - left);
	return ret > 0 ? -EIO : ret;
}

/* @f holds the request and gets the answer */
static int request(struct frame *f, int n)
{
	int type = be16_to_cpu(f->type), ret;
	struct Scsi_Host *host = scsi_host_lookup(0);
	struct scsi_device *sdev;
	struct frame *r;

	if (!host)
		return -ENODEV;
	sdev = scsi_device_lookup(host, 0, 0, RPMB_LUN);
	scsi_host_put(host);
	if (!sdev)
		return -ENODEV;
	r = kzalloc(sizeof(*r), GFP_KERNEL);
	if (!r) {
		scsi_device_put(sdev);
		return -ENOMEM;
	}
	mutex_lock(&lock);
	/* awake, and not going to sleep between a request and its answer */
	ret = scsi_autopm_get_device(sdev);
	if (ret)
		goto out;
	if (type == REQ_WRITE) {
		ret = transfer(sdev, true, f, n);
		r->type = cpu_to_be16(REQ_RESULT);
		if (!ret)
			ret = transfer(sdev, true, r, 1);
		if (!ret)
			ret = transfer(sdev, false, r, 1);
		if (!ret)
			*f = *r;
	} else {
		*r = *f;
		if (type == REQ_READ)
			r->blocks = cpu_to_be16(n);
		ret = transfer(sdev, true, r, 1);
		if (!ret)
			ret = transfer(sdev, false, f, n);
	}
	scsi_autopm_put_device(sdev);
out:
	mutex_unlock(&lock);
	if (!ret && type == REQ_READ && f->type == cpu_to_be16(REQ_READ * ANSWER) && !f->result)
		read_works = true;
	if (ret || f->result || IS_ENABLED(CONFIG_ARM64_SEA_BRINGUP))
		pr_info("sea-rpmb: request %d for block %u, %d blocks: %d, answer %04x result %u\n",
			type, be16_to_cpu(r->address), n, ret, be16_to_cpu(f->type),
			be16_to_cpu(f->result));
	kfree_sensitive(r);
	scsi_device_put(sdev);
	return ret;
}

static int write_counter(u32 *count)
{
	struct frame *f = kzalloc(sizeof(*f), GFP_KERNEL);
	int ret;

	if (!f)
		return -ENOMEM;
	f->type = cpu_to_be16(REQ_COUNTER);
	get_random_bytes(f->nonce, sizeof(f->nonce));
	ret = request(f, 1);
	*count = be32_to_cpu(f->counter);
	if (!ret && f->result)
		ret = -EIO;
	kfree(f);
	return ret;
}

static u32 max_frames(void)
{
	struct Scsi_Host *host = scsi_host_lookup(0);
	u8 n = 0;

	if (host) {
		ufshcd_read_desc_param(shost_priv(host), QUERY_DESC_IDN_GEOMETRY, 0,
				       GEOMETRY_DESC_PARAM_RPMB_RW_SIZE, &n, 1);
		scsi_host_put(host);
	}
	return clamp_t(u32, n, 1, MAX_FRAMES);
}

static long rpmb_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u32 __user *user = (u32 __user *)arg;
	struct frame *f;
	u32 val = 0;
	int ret, want, i;

	switch (cmd) {
	case SOTER_COUNTER:
		ret = write_counter(&val);
		return ret ?: put_user(val, user);
	case SOTER_MAX_FRAMES:
		return put_user(max_frames(), user);
	case SOTER_WRITE:
	case SOTER_READ:
		break;
	case SOTER_SET_KEY:
		pr_warn("sea-rpmb: request to set the key refused\n");
		return -EPERM;
	default:
		return -ENOTTY;
	}

	if (get_user(val, user))
		return -EFAULT;
	if (!val || val % sizeof(*f) || val > MAX_FRAMES * sizeof(*f))
		return -EINVAL;
	f = memdup_user(user + 1, val);
	if (IS_ERR(f))
		return PTR_ERR(f);
	want = cmd == SOTER_WRITE ? REQ_WRITE : REQ_READ;
	ret = -EINVAL;
	for (i = 0; i < val / sizeof(*f); i++)
		if (be16_to_cpu(f[i].type) != want && (want == REQ_WRITE || !i))
			goto out;
	ret = -EROFS;
	if (want == REQ_WRITE && (!allow_write || !read_works)) {
		pr_info("sea-rpmb: write of %zu blocks at %u refused\n", val / sizeof(*f),
			be16_to_cpu(f->address));
		goto out;
	}
	ret = request(f, val / sizeof(*f));
	if (!ret && copy_to_user(user + 1, f, val))
		ret = -EFAULT;
out:
	kfree_sensitive(f);
	return ret;
}

static const struct file_operations rpmb_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = rpmb_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice rpmb_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "rpmb0",
	.fops = &rpmb_fops,
};
module_misc_device(rpmb_dev);

MODULE_DESCRIPTION("Replay protected memory of the storage for the secure system");
MODULE_LICENSE("GPL");
