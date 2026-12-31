#!/bin/bash
# 构建 tb710fu UEFI 固件（SILICIUM_UEFI.fd）
#
# 依赖：
#   * Mu-Silicium 源码树（含 Mu_Basecore / Common/Mu / Silicon/Silicium / Silicon/Qualcomm）
#   * LLVM 17（clang / lld-link / llvm-lib / llvm-objcopy），可用 LLVM_BIN 指定
#
# 用法：
#   MU_ROOT=/path/to/Mu-Silicium LLVM_BIN=/path/to/llvm/bin ./Scripts/build.sh
#
# TB710FU_OS=linux|macos, TB710FU_RAM_GIB=8|12.
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
MU_ROOT=${MU_ROOT:-$REPO_ROOT/../Mu-Silicium}
LLVM_BIN=${LLVM_BIN:-$HOME/clang+llvm-17.0.6-x86_64-linux-gnu-ubuntu-22.04/bin}
BUILD_TYPE=${BUILD_TYPE:-DEBUG}
JOBS=${JOBS:-$(nproc)}
PROFILE=$(python3 -B "$REPO_ROOT/Platform/Lenovo/tb710fuPkg/Tools/boot_profile.py")
read -r OS MACOS RAM_GIB PKG MENU <<< "$PROFILE"
DEST="$REPO_ROOT/Artifacts/${OS}-esp-${RAM_GIB}gb"

[ -d "$MU_ROOT/Mu_Basecore" ] || { echo "找不到 Mu-Silicium 源码树：$MU_ROOT" >&2; exit 1; }
[ -x "$LLVM_BIN/clang" ]      || { echo "找不到 clang：$LLVM_BIN" >&2; exit 1; }

# 16 KiB 页内核要求 DarwinBoot 以 32 MiB L2 block 对齐内核物理加载基址（UniXNU/DarwinBoot 65b337aa+）
DARWINBOOT_C=""
for _dir in "$MU_ROOT/DarwinBootPkg" "$MU_ROOT/Platforms/Lenovo/DarwinBootPkg" "$MU_ROOT/Common/Mu/DarwinBootPkg"; do
  if [ -f "$_dir/Driver/DarwinBoot.c" ]; then DARWINBOOT_C="$_dir/Driver/DarwinBoot.c"; break; fi
done
if [ "$MACOS" = 1 ] && { [ -z "$DARWINBOOT_C" ] || ! grep -q 'ExpandLzmaKernel (' "$DARWINBOOT_C"; }; then
  echo "macOS requires DarwinBoot with the board LZMA patch" >&2
  exit 1
fi
if [ "$MACOS" = 1 ] && ! grep -Eq '^[[:space:]]*#[[:space:]]*define[[:space:]]+BLOCK_SIZE[[:space:]]+SIZE_32MB' "$DARWINBOOT_C"; then
  echo "DarwinBootPkg 过旧（$DARWINBOOT_C）：需要 UniXNU/DarwinBoot 65b337aa 或更新版本（BLOCK_SIZE = SIZE_32MB）；旧版 2 MiB 对齐会导致 16 KiB 页内核在交接后黑屏" >&2
  exit 1
fi

# 把本仓库的包挂进 Mu 的 Platforms/Lenovo 下（Mu 的 DSC 用相对路径引用）
PKG_LINK="$MU_ROOT/Platforms/Lenovo/tb710fuPkg"
if [ -L "$PKG_LINK" ] || [ -e "$PKG_LINK" ]; then
  [ "$(realpath "$PKG_LINK")" = "$(realpath "$REPO_ROOT/Platform/Lenovo/tb710fuPkg")" ] || {
    echo "现有 Mu 平台目录不指向本仓库，请检查 $PKG_LINK" >&2; exit 1;
  }
else
  mkdir -p "$MU_ROOT/Platforms/Lenovo"
  ln -s "$REPO_ROOT/Platform/Lenovo/tb710fuPkg" "$PKG_LINK"
  echo "已建立软链：$PKG_LINK"
fi

export WORKSPACE="$MU_ROOT"
export EDK_TOOLS_PATH="$MU_ROOT/Mu_Basecore/BaseTools"
export PACKAGES_PATH="$MU_ROOT:$MU_ROOT/Platforms/Lenovo:$MU_ROOT/Common/Mu:$MU_ROOT/Common/Mu_OEM_Sample:$MU_ROOT/Common/Mu/MsGraphicsPkg:$MU_ROOT/Mu_Basecore:$MU_ROOT/Silicon/Qualcomm:$MU_ROOT/Silicon/Silicium:$MU_ROOT/Silicium-ACPI:$MU_ROOT/Silicium-ACPI/Platforms/Lenovo:$MU_ROOT/Silicium-ACPI/Silicon/Qualcomm"
export CONF_PATH="$MU_ROOT/Conf"
export PYTHONPATH="$MU_ROOT/Mu_Basecore/BaseTools/Source/Python"
export PATH="$LLVM_BIN:$MU_ROOT/Mu_Basecore/BaseTools/Bin/Mu-Basetools_extdep/Linux-x86:$MU_ROOT/Mu_Basecore/BaseTools/Source/C/bin:$MU_ROOT/Mu_Basecore/BaseTools/BinWrappers/PosixLike:$PATH"

cd "$MU_ROOT"
python3 Mu_Basecore/BaseTools/Source/Python/build/build.py \
  -p tb710fuPkg/tb710fu.dsc \
  -a AARCH64 -t CLANGPDB -b "$BUILD_TYPE" \
  -D TB710FU_MACOS="$MACOS" -D TB710FU_RAM_GIB="$RAM_GIB" -D TB710FU_ENABLE_UFS=0 \
  -D FD_BASE=0xA7100000 -D FD_SIZE=0x300000 -D FD_BLOCKS=0x300 \
  -D ENABLE_SECUREBOOT=0 -D DEVICE_MODEL=0 -D MEMORY_PROTECTION=TRUE -D SHIP_MODE=FALSE \
  -D BUILDID_STRING=tb710fu-unixnu \
  -n "$JOBS"

BUILD="$MU_ROOT/Build/$PKG/${BUILD_TYPE}_CLANGPDB"
FD="$BUILD/FV/SILICIUM_UEFI.fd"
EFI="$BUILD/AARCH64/$MENU.efi"
REPORT=$(python3 -B "$REPO_ROOT/Scripts/check_profile.py" --os "$OS" \
  --ram "$RAM_GIB" --fd "$FD" --menu "$EFI")
mkdir -p "$DEST"
"$LLVM_BIN/clang" -target aarch64-none-elf -c "$MU_ROOT/BootShim/BootShim.S" \
  -DREQUIRES_KERNEL_HEADER=1 -DFD_BASE=0xA7100000 -DFD_SIZE=0x300000 -o "$BUILD/BootShim.o"
"$LLVM_BIN/llvm-objcopy" -O binary "$BUILD/BootShim.o" "$DEST/BootShim.bin"
printf '%s  %s\n' f7ee5e091c70ece86710bcc99256974a66b41134b5b07d77ceea2cfa9f758d16 "$DEST/BootShim.bin" | sha256sum -c -
printf '%s\n' "$REPORT" | tee "$DEST/profile.json"
cp "$FD" "$DEST/SILICIUM_UEFI.fd"
cp "$EFI" "$DEST/MENU.EFI"
(cd "$DEST" && sha256sum MENU.EFI > MENU.EFI.sha256)
(cd "$DEST" && sha256sum SILICIUM_UEFI.fd > SILICIUM_UEFI.fd.sha256)
cat "$DEST/SILICIUM_UEFI.fd.sha256"
