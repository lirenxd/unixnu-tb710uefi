# TB710FU UEFI 双系统引导

联想小新 Pad Pro GT，SM8650Q-AB。Android 始终保留。构建时选定 Linux 或 macOS，设备开机时只显示两个系统。两个版本都从 A 槽加载 UEFI，在内置 UFS LUN0 的 GPT EFI 系统分区（ESP）读取菜单和启动文件。

| 编译选择 | 第一项和倒计时目标 | 第二项 | 固件组件 |
| --- | --- | --- | --- |
| `TB710FU_OS=macos` | macOS，经 UniXNU 和 DarwinBoot | Android | 32 MiB 对齐的 DarwinBoot，支持 16 KiB XNU 和 LZMA |
| `TB710FU_OS=linux` | Linux，经 ARM64 GRUB | Android | GRUB 入口，无 DarwinBoot 依赖 |

**新固件属于离线候选。** 上游 [76d7a53](https://github.com/limingerf/unixnu-tb710uefi/commit/76d7a530c90ce948c91e8deb050ccaf1cfb53942) 的 [单槽实测记录](docs/SINGLE-SLOT-ESP-BOOT.md) 对应当时的 Android、Linux 和充电环境。新菜单、12 GiB 交接及 macOS 启动链需要分别实测。仓库原有的 `Artifacts/SILICIUM_UEFI.fd` 与 `Artifacts/12gb/` 是历史构建。请使用本次构建输出的整套文件。

## 从源码选择系统

[手动构建工作流](.github/workflows/build-uefi.yml) 提供 `os` 与 `ram` 两个参数。命令行默认是 `linux` 和 `8`。为 12 GiB 原机显式指定两个参数。下面两条命令按需求任选一条。

```sh
TB710FU_OS=macos TB710FU_RAM_GIB=12 bash Scripts/build.sh
TB710FU_OS=linux TB710FU_RAM_GIB=12 bash Scripts/build.sh
```

8 GiB 版本使用 `TB710FU_RAM_GIB=8`。本地构建需设置 `MU_ROOT` 和 `LLVM_BIN`。按工作流准备以下依赖。

- [uefi-sheng](https://github.com/UniXNU/uefi-sheng/tree/66421cb7bb5694843aec8de1ca3d1de4c20cca38) 及其子模块，在 Mu_Basecore 应用基座的 `Resources/MuPatches/Gic-Spurious.patch`，构建 BaseTools 并准备 Conf。工具链使用 Clang、LLD、LLVM 和 Python 3.11 以上版本。
- 仅 macOS 需要 [DarwinBoot](https://github.com/UniXNU/DarwinBoot/tree/65b337aa6589121f6cea8305eef38aaa5d839146) 和 [UniXNU](https://github.com/UniXNU/UniXNU/tree/0c1bac3d51a3009dca1708b15a5198f4b43d057a)。分别应用 `Patches/0002-darwinboot-lzma-kernel.patch` 和 `Patches/0006-unixnu-selected-xnu.patch`。将打好补丁的 `DarwinBootPkg`、`package/UniXNUPkg` 放到 `MU_ROOT` 下。历史菜单补丁 0003 与 0005 不参与构建。
- [BootProfile](Platform/Lenovo/tb710fuPkg/Tools/boot_profile.py) 同时为 shell、Stuart、EDK2 和 CI 提供系统与 RAM 的选择。输出到 `Artifacts/<os>-esp-<ram>gb/`，包括 `SILICIUM_UEFI.fd`、`BootShim.bin`、`MENU.EFI` 和 `profile.json`。脚本核对内存表、驱动集、EFI 架构和目标。FD 与菜单的系统和内存规格必须一致。

## ESP 与原机系统

```text
boot_a                              UEFI 的 Android v4 启动容器
vendor_boot_a + init_boot_a + dtbo_a  保持与原厂 Android 内核匹配
ESP/
  EFI/TB710FU/MENU.EFI               两版共有，菜单与 FD 配套
  EFI/TB710FU/ANDROID.IMG            原厂 ARM64 Image，不能放整个 boot_a
  EFI/BOOT/BOOTAA64.EFI              仅 Linux 版，独立 GRUB
  EFI/UniXNU/unixnu.toml             仅 macOS 版
  EFI/UniXNU/Payloads/               仅 macOS 版
    kernel.macho                     LZMA 压缩的 arm64e 预链接文件集
    kernel.macho.adt
    kernel.macho.gpuaddon
    kernel.macho.trustcache
    kernel.macho.vroot
    scratch-data.img                 原有 Data 稀疏种子
```

ESP 只存引导文件。macOS 根系统和持久化数据仍使用内核启动参数指定的分区。固件不决定 ESP 的分区号或大小，也不会自动创建、缩小或格式化分区。已有 `unixnu` 的机器要核对根镜像、持久化窗口和日志预留。只改变分区末端会改变 Data 的寻址。

[菜单与配置](docs/MENU_CONFIG.md)说明默认项、失效处理和串口命令。[交接说明](docs/BOOT_TARGETS.md)列出 Android 交接和维护操作。正常引导不切 A/B 槽，不改 GPT 和 `bBootLunEn`。更换系统方案时应同步更换启动容器和 ESP 文件。

## 生成离线候选

[prepare_esp.py](Scripts/prepare_esp.py) 适配已识别的原厂 Android v4 输入。它从备份取出 Image，将同次构建的 192 字节 Mu BootShim 与 3 MiB FD 组成独立容器，回读后输出 `boot_a.unsigned.img`、`ESP/` 和 `manifest.json`。它不会获取系统、安装系统、签名或写盘。旧的 `pack_boot_a_esp_android.py` 只用于其特定的 KPMF 模板。

macOS 需要同一次 16 KiB 预链接的 `build-result.json`、带长度的 LZMA 内核和已配齐的 UniXNU 目录。内核、种子、配置和原厂备份均由本地提供。

```sh
python3 -B Scripts/prepare_esp.py --firmware Artifacts/macos-esp-12gb \
  --stock-boot "$STOCK/boot_a.img" --unixnu "$PRIVATE/EFI/UniXNU" \
  --kernel-result "$PRELINK/build-result.json" --output "$PRIVATE/macos-stage"
```

Linux 需要能自行找到配置和 Linux 系统的 ARM64 GRUB。

```sh
python3 -B Scripts/prepare_esp.py --firmware Artifacts/linux-esp-12gb \
  --stock-boot "$STOCK/boot_a.img" --grub "$PRIVATE/BOOTAA64.EFI" \
  --output "$PRIVATE/linux-stage"
```

生成的 `boot_a.unsigned.img` 不能直接刷入。各机型需按实际 AVB 描述符、原分区表和回退条件另行安排部署。

## 来源与许可

基于 [limingerf/unixnu-tb710uefi](https://github.com/limingerf/unixnu-tb710uefi) 和 [Rayalexs 的单槽 ESP 工作](https://github.com/limingerf/unixnu-tb710uefi/pull/4)，沿用 [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) 与 [TB710FU Linux 硬件资料](https://github.com/SpendyYT/tb710fu-linux)。新增和修改的板级代码使用 BSD-2-Clause-Patent。引用组件遵循原始许可。
