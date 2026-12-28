/* SPDX-License-Identifier: GPL-2.0-only */
#ifdef CONFIG_BBG_THYME_DEVICE_ONLY
bool bbg_protected_device(dev_t dev);
#else
bool is_allowed_partition_dev_resolve(dev_t dev);
#endif
