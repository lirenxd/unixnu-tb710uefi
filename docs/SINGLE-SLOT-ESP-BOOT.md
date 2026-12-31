# 单槽 + ESP 全内核引导 + 引导阶段关机充电

> 这是上游 `76d7a53` 的 Android、Linux 和 KPMF 实测记录，保留原文供查阅。当前分支的 12 GiB、macOS、16 KiB 内核与独立 BootShim 方案见[构建与打包说明](../README.md)。本文中的部署命令和测试结论仅适用于当时的设备配置。

> 本分支 `feat/single-slot-esp-boot` 相对 `main` 的**工作机制改进**，已在 TB710FU（SM8650Q-AB，
> 仅 A 槽可启动的实机配置）上完成 Android / Linux / 关机充电三条路径端到端验证。
> 上游 `main` 的“菜单常驻 + 模块回票”双槽闭环已在本分支**整段删除**；
> 本文描述本分支替换后的机制、代码位置与部署约束。

## 1. 与上游机制的核心差异

| 维度 | 上游 `main`（双槽 + 模块回票） | 本分支（单槽 + ESP 全内核） |
|---|---|---|
| 启动槽 | `boot_b` 固件 ↔ `boot_a` 安卓来回切槽 | **始终 A 槽启动**，不切槽、不碰 GPT / `bBootLunEn` |
| 选系统动作 | `DoSlotSwitch()` 改 GPT TypeGUID + `bBootLunEn` + `MenuPsciColdReset()` 冷复位 | **直接交棒**：在同一启动周期内跳内核入口，无重启 |
| 安卓侧依赖 | KernelSU 模块 `Android/ksu-module` 开机把活动槽回票给 UEFI | **不需要任何安卓侧模块** |
| 内核存放 | 安卓内核在 `boot_a`，UEFI FD 在 `boot_b` | `boot_a` 只放第一级引导（4 KiB BaseImage 占位 + 3 MiB FD），**安卓内核、Linux 内核、菜单全部在 ESP** |
| 日常改菜单 | 重打包刷 `boot_b` | 只替换 ESP 上 `\EFI\TB710FU\MENU.EFI`，不动 `boot_a`、不进 EDL |
| 关机充电 | 依赖 ABL / 安卓侧 charger | **第一级引导阶段接管**：SDAM PON 判据 + UEFI 充电 UI，绝不引导 Linux |
| Recovery | 依赖槽位/recovery 分区 | 已废止（ABL 强制复用 boot 槽内核，无法独立启动 recovery） |

**为什么要改**：本机只能从 A 槽启动，上游双槽机制在 A 槽写 UEFI 固件后，选安卓切到 B 槽会直接黑屏；
同时双槽机制必须依赖安卓侧回票模块，一旦系统未正常启动就无法回到菜单。单槽 + ESP 全内核把
"选哪个系统" 从分区表操作降级为**内存中的内核加载与交棒**，彻底消除切槽、重启与回票模块。

### 相对上游删除的切槽代码（本分支不再包含）

- `Android/ksu-module/`：安卓侧回票模块，整目录删除；
- `Platform/Lenovo/tb710fuPkg/Drivers/Tb710fuSlotDxe/`：切槽自检与 `tb710fu-unixnu` 标记驱动，整目录删除并从 `DXE.inc` / `APRIORI.inc` / `tb710fu.dsc` 移除；
- `Tb710fuBootSlotLib::Tb710fuSlotSetActive()`、`CommitGpt()`、`VerifyGptCopy()`：GPT 属性写回与 CRC 重算路径全部删除，库只保留只读 `Tb710fuSlotQuery()` / `Tb710fuSlotDetectUefiSlot()` 与 misc BCB 写入 `Tb710fuBootSlotWriteBcb()`；
- `Tb710fuUfsDxe::UfsSetBootLun()`：UFS `bBootLunEn` 写路径删除，`TB710FU_UFS_BOOT_LUN_PROTOCOL` 变为只读 `GetBootLun`；
- `Tb710fuMenu.c` / `Tb710fuMenuConfig.*`：`DoSlotSwitch()` / `SetSlotA()` / `DoResetSlot()`、`TB710FU_ACTION_RESET_SLOT`、`resetslot` 菜单卡片/默认项/串口命令全部删除（`resetslot` 仅保留 retired 提示，Fastbootd 只写 `boot-fastboot` BCB，不切槽、不写 GPT）。

## 2. 两段式引导链

```
上电 → XBL → ABL 加载 boot_a (Android boot v4 / AVB 基线不变)
  → BaseImage 头 BL 跳 112B SamePkgBootShim.bin
  → 4 字节 ldr/str 把 3MiB UEFI FD 搬到 0xA7100000，br 进入（保留 x0=DTB, x30=BaseImage+4）
  → 第一级 FD: Tb710fuMenuLauncher (BDS PcdBootManagerMenuFile 自动执行)
  → LoadImage/StartImage("\EFI\TB710FU\MENU.EFI")
  → ESP 上的 MENU.EFI：3 秒倒计时中文菜单 / 关机充电 UI / 读取 ANDROID.IMG
```

- **`SamePkgBootShim.S/.bin`**：112 B，Shim 槽仅 4 字节对齐（如 `0x298a8a4`），故用 4 字节
  `ldr/str` 拷贝循环（原 16 字节 `ldp/stp` 会触发 alignment fault）；完整保留 ABL 的 `x0`（DTB）与 `x30`。
- **`Tb710fuMenuLauncher.c`**：固化在 `boot_a` 的第一级 FD 中，职责只有四件事：
  1. 读 SDAM_5/6 PON 日志判关机充电，写 `0x81CE4500` 标志；
  2. 清旧的安卓交棒请求 `0x81CE4400`；
  3. 加载 ESP `\EFI\TB710FU\MENU.EFI`，缺失时回退 `\EFI\BOOT\BOOTAA64.EFI`（GRUB）；
  4. `MENU.EFI` 返回后检查 `0x81CE4400` 请求，在第一级 FD 的恒等映射环境执行 cache clean、
     `androidboot.mode` 中和、`ArmDisableMmu()` 并跳安卓内核。
- **`Tb710fuHandoffDxe.c`**：解析 `gSiliciumEntryArgHobGuid`（SEC 保存的 ABL `x0`）与 KPMF manifest，
  把 DTB / initrd / BaseImage 现场发布到 `0x81CE4100` / `0x81CE4200` 与 `UEFI_Log`(`0x81CE4000`)。

## 3. ESP 文件布局（所有引导内核集中在这里）

| ESP 路径 | 内容 | 用途 |
|---|---|---|
| `\EFI\TB710FU\MENU.EFI` | 独立 UEFI 应用（中文菜单 + 充电 UI） | 默认启动项；改菜单只换这个文件 |
| `\EFI\TB710FU\ANDROID.IMG` | 原厂 ARM64 Image（`0x21fba00` ≈ 35.6 MiB） | 安卓直接交棒的内核 |
| `\EFI\BOOT\BOOTAA64.EFI` | GRUB（`timeout=0`, `timeout_style=hidden`） | Linux 路径，加载 Arch 内核/initrd/DTB |
| `\EFI\TB710FU\tb-charger.cpio.gz` 等 | Linux 充电 UI 电量基准相关文件 | 与 UEFI 充电 UI 保持一致 |

`boot_a` 仅保留 `SamePkgBootShim.bin` + 3 MiB `SILICIUM_UEFI.fd` + 4 KiB BaseImage 占位，
gzip 载荷从原同包 15.2 MiB 降至 1.23 MiB；AVB 头（pubkey `2597c218`、`SHA256_RSA4096`、
salt `b344ddc1`、rollback `1736035200`、三条 prop）与生产基线一致。

## 4. 两条系统路径（无切槽、无重启）

### 4.1 安卓：直接交棒
1. `MENU.EFI` 的 `LoadEspAndroidImage()` 读 `ANDROID.IMG` 到 `0x90000000`（避开 FD `0xA7100000`、
   ABL DTB `0xB731B000`、initrd `0xB751C000–0xB7FFE470`），校验 `ARM\x64` magic 与
   `code2=0x146FA8CA`（PC-relative B，位置无关，可重定位），入口 `0x90000004`。
2. `BootAndroidHandoff()` 把 `{Entry, Dtb, "ANDROID" magic, BaseImg}` 写入 `0x81CE4400` 后返回第一级 FD。
3. `LaunchAndroidFromRequest()` 清 magic，等长就地中和 `/chosen bootargs` 的
   `androidboot.mode=charger` → `androidboot.mode=normal `（不改 DTB 大小），
   `WriteBackDataCacheRange` 清理内核 36 MiB + DTB 2 MiB + initrd 11 MiB，
   `ArmDisableMmu()` 后 `Tb710fuBootLinux()` 跳 `0x90000004`，沿用 ABL 的原始 DTB/initrd。

### 4.2 Linux：ESP GRUB
`BootEspLinux()` 遍历 `SimpleFileSystem` 卷，以 `FileDevicePath` + `LoadImage/StartImage`
直接启动 `\EFI\BOOT\BOOTAA64.EFI`；GRUB 加载 ESP 上的 Arch 内核/initrd/DTB。
默认 3 秒倒计时，超时进入 Linux；`ACTION_RECOVERY` 返回 `EFI_UNSUPPORTED`，原 recovery 菜单位改为关机。

## 5. 引导阶段关机充电（off-mode charging）

关机插电时先由第一级提供充电候选标志，再由 ESP 菜单核对启动意图与供电。详见[插电启动](MENU_CONFIG.md#插电启动)。

1. **判据**：`Tb710fuMenuLauncher.c::MenuPonIsCharger()` 通过 SPMI MMIO
   （CORE `0x0C400000` / CONFIG `0x0C42D000` / OBS `0x0C440000`, stride `0x20`）
   读取 PMK8550 `SDAM_5/6`（PID `0x74`/`0x75`）全窗 `0x40..0xBF` 各 128 B，
   采用周期边界判据：最新 `RESET_TRIGGER(0x06)` 定界，边界后最早 `PON_TRIGGER(0x01)`
   命中 charger 表（`0x71C2` 等）即判关机充电。
2. **传递**　`0x81CE4500` 的 `CHARGERG` 标志仅为开机原因提示。菜单会核实本次启动的 ABL 意图和实时 USB 电压，允许按键、触摸或串口选择系统。PON 和 ABL 都要求充电时，允许首次采样未就绪的设备在 5 秒内重试。未两次确认供电就停留在菜单。充电倒计时不会启动操作系统。
3. **UI**：`Tb710fuMenuUi.c::UiRenderCharger()` 复刻 Linux 样式（圆形进度环、绿/琥珀/红分档、
   SDF 大号数字、闪电多边形、真实功率 `--W`）；充电态以真实 USB 输入功率 `PowerMw >= 100` 为准
   （PMIC `ChargerStatus` 位段在本机不可靠），拔电检测同样要求 `PowerMw < 100` 防误关机。
4. **按键**：50 ms 轮询，短按电源键熄/亮屏，15 s 无操作自动熄屏，
   按音量键或**长按电源 2 s** 直接回菜单，恢复背光并暂停倒计时。
5. **与安卓路径的交互**：关机插电后若用户从菜单点安卓，ABL DTB 里可能残留
   `androidboot.mode=charger`，由第 4.1 节的等长中和改为 `normal `，避免进入安卓 charger 黑屏。

## 6. 握手内存地址（只读/约定，勿与内核加载区重叠）

| 地址 | 用途 |
|---|---|
| `0x81CE4000` | `UEFI_Log` 诊断文本（串口 `diag` 同步输出 `abl_handoff:` / `launcher:` / `android:`） |
| `0x81CE4100` | 第一级 FD 发布的 ABL/KPMF 现场 |
| `0x81CE4200` | `Tb710fuHandoffDxe` 发布的安卓就绪信息（DTB、BaseImage、manifest） |
| `0x81CE4300` | `Tb710fuMenuLauncher` 运行日志 |
| `0x81CE4400` | `MENU.EFI` → 第一级 FD 的安卓交棒请求（32 B，含 `"ANDROID"` magic） |
| `0x81CE4500` | `Tb710fuMenuLauncher` → `MENU.EFI` 的关机充电标志（`"CHARGERG"`） |
| `0x90000000` | ESP `ANDROID.IMG` 加载地址（36 MiB 上限） |
| `0xA7100000` | UEFI FD 基址（3 MiB） |

## 7. 构建、打包与部署

- **源码**：`Platform/Lenovo/tb710fuPkg/`（本分支已包含 `Tb710fuMenuLauncher`、`Tb710fuHandoffDxe`、
  SDF 中文字库 `Tb710fuFontSdf.h`、`SamePkgBootShim.S/.bin`、`pack_boot_a_esp_android.py`）。
- **构建**：Mu-Silicium / `UniXNU/uefi-sheng@66421cb7` 基座，`AARCH64 CLANGPDB DEBUG`，
  `-D TB710FU_RAM_GIB=8 -D FD_BASE=0xA7100000 -D FD_SIZE=0x300000 -D FD_BLOCKS=0x300`。
- **打包**：`Platform/Lenovo/tb710fuPkg/pack_boot_a_esp_android.py <UEFI_FD> <OUTPUT_BOOT_A_IMG>`；
  需要外部 `MultiBootKernelPatcher`、`avbtool.py`、与设备 AVB 公钥匹配的 RSA4096 私钥，
  以及本机生产 `boot_a` 备份作为布局/AVB 模板。路径可用环境变量
  `TB710FU_ROOT` / `TB710FU_LIVE_BOOT_A` / `TB710FU_PACKER` / `TB710FU_AVBTOOL` / `TB710FU_AVB_KEY` 覆盖。
  **本仓库不包含生产 `boot_a`、原厂安卓内核镜像或 AVB 私钥**，请从自有设备备份提取
  `\EFI\TB710FU\ANDROID.IMG`（`ARM\x64` + `code2=0x146FA8CA` 校验见第 4.1 节）。
- **部署**：`boot_a` 只需固化一次（Arch 内 `dd` 到 `/dev/disk/by-partlabel/boot_a` 或 9008 EDL，
  写后必须回读校验）；日常更新只替换 ESP 上的 `MENU.EFI` / `ANDROID.IMG`。
- **回退**：刷回刷机前的生产 `boot_a` 备份即可恢复原厂启动链；ESP 文件独立于 `boot_a`，不受影响。

## 8. 免解锁机制（Bootloader 保持 locked / AVB testkey 链）

本分支**不要求解锁 Bootloader**，也不通过 `vbmeta` flags2 关闭验签；实机状态始终为
`fastboot getvar unlocked:no`、Android `flash.locked=1` / `device_state=locked` /
`verifiedbootstate=green`。原理是把 `boot_a` 纳入设备原有的 AVB 链：

- 设备 `vbmeta_a` 的 `boot` 链分区描述符期望公钥 SHA-1 **`2597c218aae470a130f61162feaae70afd97f011`**
  （对应 AOSP testkey RSA4096，`work_unlock/config495/keys/testkey_rsa4096.pem`），
  与 `vbmeta_system` 的 `testkey_rsa2048(cdbb7717)` 一起构成免解锁 testkey 链。
- `pack_boot_a_esp_android.py` 从本机生产 `boot_a` 备份继承 AVB 基线：
  `SHA256_RSA4096`、salt `b344ddc133e77cb2924a5bdfac268509d542168c546b05c4443a23cceeea1a73`、
  rollback `1736035200` 与三条 prop，再以同一 testkey 执行 `avbtool add_hash_footer`
  重签新的 `boot_a`。锁着的 ABL 按链公钥验签通过，因此可直接更新 `boot_a`：
  - Android 侧 `adb root dd`；
  - Arch/Linux 侧 `dd` 到 `/dev/disk/by-partlabel/boot_a`；
  - 必要时 EDL 9008 写入（写后必须回读 SHA-256 校验）。
- **改 ramdisk/init_boot 时的正确签名法**（§95 实机验证）：补 `init_boot` 后用 testkey 重签
  `init_boot` 的 AVB footer，并**仅原地重算 `vbmeta` 中 `init_boot` 的哈希描述符与 auth 签名**，
  保持 `Flags=1`、其余描述符与 prop 逐字不变；`avbtool verify_image` 必须同时验过 footer 与
  vbmeta 哈希。**绝不设 flags2 禁用校验**（曾导致红屏 "device is corrupt"），
  也不要让 Magisk Manager 自行 Install 重签破坏链。
- 坏启动耗尽 A 槽 retry 后，除重刷分区外还须修复 GPT 的 A 槽标志（清 unbootable 位、
  置 `boot_a=0x7f`、重算 CRC），否则锁机 fastboot 无法 `set_active`，会直接掉进 fastboot。

> 因此本机制对终端用户的收益是：**Bootloader 全程上锁、不抹 userdata、不需要 `fastboot flashing unlock`，
> 仍能刷入 UEFI 并实现单槽双系统**；代价是必须使用与设备链匹配的 AVB 私钥重签 `boot_a`
> （本仓库不分发私钥与生产 `boot_a`，请从自有设备/对应免解锁包获取）。

## 9. 已知限制

- 当前实机验证配置为 **8 GiB** 机型；12 GiB 内存表需另行核对。
- 仅支持 A 槽单槽启动；B 槽机型或 ABL 强制双槽的设备不适用。
- Recovery 启动项已废止；如需 recovery 请通过 ESP 上的 Linux/GRUB 侧入口或外部工具。
- 上游 `Android/ksu-module` 在本机制下不再需要，保留在仓库中仅为兼容 `main`。
