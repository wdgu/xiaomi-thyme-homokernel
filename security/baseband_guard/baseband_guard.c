#include <linux/module.h>
#include <linux/init.h>
#include <linux/security.h>
#include <linux/fs.h>
#include <linux/binfmts.h>
#include <linux/namei.h>
#include <linux/blk_types.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/version.h>
#include <linux/cred.h>
#include <linux/dcache.h>
#include <linux/hashtable.h>
#include <linux/sched.h>
#include <linux/mm.h>
#include <linux/file.h>

#include "kernel_compat.h"
#include "baseband_guard.h"
#include "blkdev_helper.h"
#include "tracing/tracing.h"

#ifndef CONFIG_BBG_THYME_DEVICE_ONLY
struct device_hash_node { dev_t dev; struct hlist_node h; };
DEFINE_HASHTABLE(allowed_devs, 7);

static bool allow_has(dev_t dev)
{
	struct device_hash_node *p;

	hash_for_each_possible(allowed_devs, p, h, (u64)dev)
		if (p->dev == dev) return true;
	return false;
}

static void allow_add(dev_t dev)
{
	struct device_hash_node *n;
	if (!dev || allow_has(dev)) return;
	n = kmalloc(sizeof(*n), GFP_ATOMIC);
	if (!n) return;
	n->dev = dev;
	hash_add(allowed_devs, &n->h, (u64)dev);
	bb_pr("allow-cache dev %u:%u\n", MAJOR(dev), MINOR(dev));
}

static bool is_zram_device(dev_t dev)
{
	bool is_zram = bbg_is_named_device(dev, "zram");
	if (is_zram) {
		bb_pr("zram dev %u:%u identified, whitelisting\n",
				MAJOR(dev), MINOR(dev));
	}
	return is_zram;
}

/*
 * Device-mapper and loop devices are virtual: the dynamic partitions and the
 * DSU images live there, they carry no partition metadata of their own and
 * cannot be used to bypass the partition allowlist.
 */
static bool is_allowed_virtual_device(dev_t dev)
{
	return bbg_is_named_device(dev, "dm-") ||
	       bbg_is_named_device(dev, "loop");
}

static bool reverse_allow_match_and_cache(dev_t cur)
{
	if (!cur) return false;
	if (is_zram_device(cur)) {
		allow_add(cur);
		return true;
	}
	if (is_allowed_partition_dev_resolve(cur) ||
	    is_allowed_virtual_device(cur)) {
		allow_add(cur);
		return true;
	}
	return false;
}

static bool bbg_protected_device(dev_t dev)
{
	return !allow_has(dev) && !reverse_allow_match_and_cache(dev);
}
#endif

/* Only marked root-manager descendants accessing raw block nodes. */
static int bbg_check(struct inode *inode, const char *op, unsigned int cmd)
{
	dev_t dev;

	if (likely(!inode || !S_ISBLK(inode->i_mode)))
		return 0;
	if (current_process_trusted())
		return 0;
	dev = inode->i_rdev;
	if (!bbg_protected_device(dev))
		return 0;

	/* Never collect shell arguments, paths or calibration payloads. */
	bb_pr_rl("deny %s dev=%u:%u cmd=0x%x pid=%d comm=%s\n",
		 op, MAJOR(dev), MINOR(dev), cmd, current->pid, current->comm);
	return BB_ENFORCING ? -EPERM : 0;
}

static int bb_file_permission(struct file *file, int mask)
{
	if (!(mask & MAY_WRITE) || !file)
		return 0;
	return bbg_check(file_inode(file), "raw-write", 0);
}

#ifndef CONFIG_BBG_THYME_DEVICE_ONLY
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,9,0)
static int bb_inode_setattr(struct mnt_idmap *idmap, struct dentry *dentry, struct iattr *iattr)
#else
static int bb_inode_setattr(struct dentry *dentry, struct iattr *iattr)
#endif
{
	return bbg_check(d_inode(dentry), "setattr", 0);
}
#endif

static inline bool is_destructive_ioctl(unsigned int cmd)
{
	switch (cmd) {
	case BLKDISCARD:
	case BLKSECDISCARD:
	case BLKZEROOUT:
#ifdef BLKPG
	case BLKPG:
#endif
#ifdef BLKTRIM
	case BLKTRIM:
#endif
#ifndef CONFIG_BBG_THYME_DEVICE_ONLY
#ifdef BLKRRPART
	case BLKRRPART:
#endif
#ifdef BLKSETRO
	case BLKSETRO:
#endif
#ifdef BLKSETBADSECTORS
	case BLKSETBADSECTORS:
#endif
#endif
		return true;
	default:
		return false;
	}
}

static int bb_file_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (!file || !is_destructive_ioctl(cmd))
		return 0;
	return bbg_check(file_inode(file), "block-ioctl", cmd);
}

#ifdef BB_HAS_IOCTL_COMPAT
static int bb_file_ioctl_compat(struct file *file, unsigned int cmd, unsigned long arg)
{
	return bb_file_ioctl(file, cmd, arg);
}
#endif

extern int bb_bprm_set_creds(struct linux_binprm *bprm);
extern void bb_cred_transfer(struct cred *new, const struct cred *old);
extern int bb_cred_prepare(struct cred *new, const struct cred *old, gfp_t gfp);

static struct security_hook_list bb_hooks[] = {
	LSM_HOOK_INIT(file_permission, bb_file_permission),
	LSM_HOOK_INIT(file_ioctl, bb_file_ioctl),
#ifndef CONFIG_BBG_THYME_DEVICE_ONLY
	LSM_HOOK_INIT(inode_setattr, bb_inode_setattr),
#endif
	LSM_HOOK_INIT(bprm_set_creds, bb_bprm_set_creds),
	LSM_HOOK_INIT(cred_transfer, bb_cred_transfer),
	LSM_HOOK_INIT(cred_prepare, bb_cred_prepare),
#ifdef BB_HAS_IOCTL_COMPAT
	LSM_HOOK_INIT(file_ioctl_compat, bb_file_ioctl_compat),
#endif
};

static int __init bbg_init(void)
{
	security_add_hooks_compat(bb_hooks, ARRAY_SIZE(bb_hooks));
#ifdef CONFIG_BBG_THYME_DEVICE_ONLY
	pr_info("baseband_guard: thyme UFS NV/EFS and calibration guard active\n");
#else
	pr_info("baseband_guard: block-device write protection active\n");
#endif
	return 0;
}

extern struct lsm_blob_sizes bbg_blob_sizes;

#ifndef BBG_USE_DEFINE_LSM
/* 4.19 has no security_initcall(); this path is only a fallback. */
subsys_initcall(bbg_init);
#else
DEFINE_LSM(baseband_guard) = {
	.name = "baseband_guard",
	.init = bbg_init,
	.blobs = &bbg_blob_sizes,
};
#endif

MODULE_DESCRIPTION("Baseband Guard raw block write protection");
MODULE_AUTHOR("秋刀鱼 & https://t.me/qdykernel");
MODULE_LICENSE("GPL v2");
