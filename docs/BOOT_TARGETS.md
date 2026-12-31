# 固定 A 槽的启动目标

ABL 载入 `boot_a` 后，Mu BootShim 将 3 MiB 固件送到 `0xA7100000`，保留 `x0` 的设备树指针。驻留加载器只接受内置 UFS LUN0 的 GPT EFI 系统分区。外置菜单与固件的系统和内存规格应一致。

- **Android** 使用原厂 Image。固件记录本次 ABL 提供的 DTB 和 initrd 范围。菜单在 `0x90000000` 预留 36 MiB，检查文件长度、ARM64 魔数和入口指令。驻留加载器再次检查地址、边界与 CRC，结束 UEFI 启动服务，清理缓存并跳到 `0x90000004`。支持上游 0x21FBA00 字节和 ZUXOS 470 0x21C9A00 字节两种已知文件布局。部署仍需核对本机的匹配备份。
- **macOS** 由 UniXNU 读取同一分区的默认 XNU 条目并调用 DarwinBoot。新载体支持 32 MiB 映射对齐。不能把 16 KiB 内核直接放回旧 2 MiB 对齐载体。
- **Linux** 通过同一分区的 ARM64 GRUB 启动。仅此构建在找不到菜单时尝试 `BOOTAA64.EFI`。

## 试启动与确认

`boot_a` 和 `boot_b` 的 GPT 属性第 51 到 53 位是 ABL 的试启动计数，范围为 0 到 7。第 54 位表示已确认，第 55 位表示不可启动。已确认且可启动的槽可以保留非零或零计数，正常启动不扣次数。系统信息页仅在尚未确认时显示计数，串口 `slot` 和 `diag` 会另列原始值。计数由 ABL 在进入菜单前管理。

更新槽内分区或使用 `fastboot set_active` 可能清除成功标志。若 LUN4 主 GPT 校验通过且唯一的 `boot_a` 显示 A 槽活动但未确认，菜单暂停自动倒计时。请手动选择 Android 并等系统完成启动确认。手动引导其他系统仍可用，但无法代替 Android 的确认。若计数为 0，当前这次进菜单可能已是最后一次机会，避免再次重启。无法可靠读取状态时显示未知并保留既有启动行为。

根据 [Android A/B 启动规则](https://source.android.com/docs/core/architecture/bootloader/updating)，下次选槽时若仍未确认且计数已耗尽，ABL 会将该槽标记为不可启动并寻找已成功、可启动的另一槽。没有合适的槽时可能进入恢复环境或报错。切换 ESP 菜单里的系统不会切换 A/B。请勿通过反复激活槽、预写成功标志或刷新 GPT 计数处理启动失败。

## 维护入口

| 项目 | 串口命令 | 行为 |
| --- | --- | --- |
| 诊断 | `diag`、`slot` | 查看槽位和硬件，只读 LUN4 |
| Fastbootd | `fastbootd` | 向 LUN0 的 misc BCB 写入 `boot-fastboot`，冷复位 |
| 引导器 Fastboot | `fastboot`、`bootloader` | 请求 `bootonce-bootloader` 和 PMIC 重启模式 |
| EDL | `edl`、`9008` | 请求下载模式并重启 |

固件菜单没有切槽入口。显式维护命令独立于日常双系统选择。旧的 A/B 维护流程见[历史文档](https://github.com/limingerf/unixnu-tb710uefi/blob/76d7a530c90ce948c91e8deb050ccaf1cfb53942/docs/BOOT_TARGETS.md)。
