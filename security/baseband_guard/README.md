# Baseband Guard（thyme / Linux 4.19）

源自 [vc-teahouse/Baseband-guard](https://github.com/vc-teahouse/Baseband-guard)。

## 小米 10S 默认策略

`CONFIG_BBG=y` 与 `CONFIG_BBG_THYME_DEVICE_ONLY=y` 同时启用时，仅针对已标记的 Root 管理器派生进程，按内置高通 UFS 控制器及 GPT 分区全名判定：

- 基带 NV / EFS：`modemst1`、`modemst2`、`fsg`、`fsc`、`mdm1m9kefs1`、`mdm1m9kefs2`、`mdm1m9kefs3`、`mdm1m9kefsc`。
- 校准区：`persist`、`persistbak`。

BBG 拒绝上述原始分区的直接写入、丢弃、清零等操作；保护也覆盖含有这些分区的整块原始 UFS 逻辑单元。不会因此拦截同一逻辑单元内单独寻址的其他分区。通用固件（包括 `modem_a/b`）不属于这份清单。未知标签不推断为设备专属数据。

普通文件、节点属性操作、只读操作不在此策略范围。`/mnt/vendor/persist` 上的传感器、相机等校准文件仍由文件系统权限和 SELinux 管理。系统正常启动的 HAL、CIT、基带服务沿用系统权限，不按进程名称或 UID 添加特权。由 Root 管理器运行的原始分区恢复工具仍会受限。此策略不提供文件级防删、数据备份或通用防变砖保证。

普通进程标记只用调试级日志，拒绝记录限速且不记录命令行。构建脚本核对 Kconfig 结果；启动时的标识是 `baseband_guard: thyme UFS NV/EFS and calibration guard active`。

## 其他配置

未选用设备专属策略的构建保留原先的通用分区白名单，`CONFIG_BBG_BLOCK_BOOT` 和 `CONFIG_BBG_BLOCK_RECOVERY` 只适用于该模式。

## 4.19 适配要点

- 用 `DEFINE_LSM(baseband_guard)` 注册（4.19 的 LSM 框架支持 `lsm_blob_sizes`），因此 **必须把 `baseband_guard` 写进 `CONFIG_LSM`**，否则内核会禁用它。构建脚本里由 `BBG=1` 自动追加。
- thyme 专属策略要求 `DEFINE_LSM` 与凭据存储支持；不允许静默降级。
- 只使用公开 security API（`security_secctx_to_secid` / `security_cred_getsecid`）取 SID，不依赖 SELinux 私有头。
