/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BASEBAND_GUARD_H
#define _BASEBAND_GUARD_H

#define BB_ENFORCING 1

#ifdef CONFIG_BBG_DEBUG
#define BB_DEBUG 1
#else
#define BB_DEBUG 0
#endif

#define bb_pr(fmt, ...)    pr_debug("baseband_guard: " fmt, ##__VA_ARGS__)
#define bb_pr_rl(fmt, ...) pr_info_ratelimited("baseband_guard: " fmt, ##__VA_ARGS__)

#ifdef CONFIG_BBG_THYME_DEVICE_ONLY
/* Hardware labels from thyme, not userspace paths or firmware slots. */
static inline bool bbg_device_data_name(const char *name, size_t size)
{
	static const char * const labels[] = {
		"modemst1", "modemst2", "fsg", "fsc",
		"mdm1m9kefs1", "mdm1m9kefs2", "mdm1m9kefs3", "mdm1m9kefsc",
		"persist", "persistbak",
	};
	size_t i;

	if (!name || !size || strnlen(name, size) == size)
		return false;
	for (i = 0; i < ARRAY_SIZE(labels); i++)
		if (!strcmp(name, labels[i]))
			return true;
	return false;
}
#else

/*
 * Allowlist, not a blacklist: anything not named here is refused for an
 * untrusted process.  Trusted processes (everything not spawned from a root
 * manager) bypass the check entirely, see current_process_trusted().
 *
 * The list keeps in-system flashing possible: boot/dtbo/vendor_boot/vbmeta
 * are writable so a kernel or an OTA can be installed from Android, and
 * "super" is listed for the same reason.  The dynamic partitions are listed
 * too because a vendor tool may address them by name before they are mapped.
 */
static const char * const allowlist_names[] = {
#ifndef CONFIG_BBG_BLOCK_BOOT
	"boot", "init_boot",
	"vendor_boot", "vendor_kernel_boot",
#endif
	"dtbo",
	"userdata", "cache", "metadata", "misc",
	"vbmeta", "vbmeta_system", "vbmeta_vendor",
	"super",
	"system", "vendor", "product", "system_ext", "odm",
#ifndef CONFIG_BBG_BLOCK_RECOVERY
	"recovery"
#endif
};
static const size_t allowlist_cnt = ARRAY_SIZE(allowlist_names);

#endif /* CONFIG_BBG_THYME_DEVICE_ONLY */
#endif /* _BASEBAND_GUARD_H */
