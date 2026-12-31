// SPDX-License-Identifier: GPL-2.0
/*
 * /dev/usip: the memory in which the audio HAL leaves the tuning of a phone call
 * (filters, gains and noise reduction for each network and device) for the modem.
 *
 * In MediaTek's modules this is a part of snd-soc-mtk-common, which then needs the
 * modem's driver to load and its own audio processor to build. This is only what the
 * HAL of the MT6781 uses; the interface is that of sound/soc/mediatek/common/mtk-usip.c.
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/uaccess.h>

#include "../include/mt-plat/mtk_ccci_common.h"

#define GET_USIP_EMI_SIZE	_IOWR('D', 0xF0, unsigned long long)
#define GET_USIP_ENH_CONFIG	_IOWR('D', 0xF1, unsigned long long)
#define SET_USIP_ENH_CONFIG	_IOWR('D', 0xF2, unsigned long long)
#define GET_USIP_HWIF		_IOWR('D', 0xF3, unsigned long long)

/* the HAL's share; the rest would be for the audio processor, unused on this phone */
#define PARAM_SIZE		0x30000

/* the modem's driver knows the address once the modem's image has been read */
static phys_addr_t find_memory(size_t *size)
{
	int len = 0;
	phys_addr_t addr = get_smem_phy_start_addr(0, SMEM_USER_RAW_USIP, &len);

	if (!addr || len < PARAM_SIZE) {
		pr_info_ratelimited("sea-usip: no speech memory from the modem (%d)\n", len);
		return 0;
	}
	*size = len;
	return addr;
}

static long usip_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int off = 0;
	long param = PARAM_SIZE;
	size_t size;

	switch (cmd) {
	case GET_USIP_EMI_SIZE:
		if (!find_memory(&size))
			return -ENODEV;
		return copy_to_user((void __user *)arg, &param, sizeof(param)) ? -EFAULT : 0;
	case GET_USIP_ENH_CONFIG:	/* the modem does it, not the audio processor */
	case GET_USIP_HWIF:
		return copy_to_user((void __user *)arg, &off, sizeof(off)) ? -EFAULT : 0;
	case SET_USIP_ENH_CONFIG:
		return copy_from_user(&off, (void __user *)arg, sizeof(off)) ? -EFAULT :
		       off ? -EOPNOTSUPP : 0;
	default:
		return -ENOTTY;
	}
}

static int usip_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start;
	size_t size;
	phys_addr_t addr = find_memory(&size);

	if (!addr)
		return -EBADFD;
	size = PAGE_ALIGN(size);
	if (vma->vm_pgoff > size >> PAGE_SHIFT ||
	    len > size - (vma->vm_pgoff << PAGE_SHIFT))
		return -EINVAL;
	/* as in MediaTek's driver, an offset is checked but does not count */
	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO);
	pr_info("sea-usip: %lu KiB of speech memory for %s\n", len >> 10, current->comm);
	return remap_pfn_range(vma, vma->vm_start, addr >> PAGE_SHIFT, len, vma->vm_page_prot);
}

static const struct file_operations usip_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = usip_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.mmap = usip_mmap,
};

static struct miscdevice usip_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "usip",
	.fops = &usip_fops,
};
module_misc_device(usip_dev);

MODULE_DESCRIPTION("Memory for the speech parameters of the MT6781's modem");
MODULE_LICENSE("GPL");
