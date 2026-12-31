/** @file
  TB710FU 只读槽位查询 + misc BCB 写入库（单槽 ESP 引导专用）。

  职责：
    1. 校验 LUN4 主 GPT，只读查询活动槽及 boot_a、boot_b 状态；
    2. 提供 misc 分区 BCB 的 boot-fastboot / bootonce-bootloader 命令写入；
    3. 绝不改写 GPT 分区属性、CRC 或 UFS bBootLunEn（单槽模式下已删除切槽）。

  版权: SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_BOOT_SLOT_LIB_H_
#define TB710FU_BOOT_SLOT_LIB_H_

#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>
#include "Tb710fuBootStatus.h"

#define TB710FU_SLOT_A          0
#define TB710FU_SLOT_B          1
#define TB710FU_SLOT_UNKNOWN    0xFF

typedef struct {
  UINT8     ActiveSlot;        // TB710FU_SLOT_A / _B / _UNKNOWN
  UINT8     SlotCount;         // 通常为 2
  UINTN     AbPartitionCount;  // 找到的 A/B 分区数
  BOOLEAN   HasGpt;            // 该磁盘是否有可解析 GPT
  TB710FU_BOOT_STATUS  Boot[2];
} TB710FU_SLOT_INFO;

/**
  写 Android BCB 命令到 misc 分区（offset 0 的 bootloader_message）。

  @param[in] Command       如 "boot-fastboot" / "boot-recovery" / "bootonce-bootloader"。
  @param[in] RecoveryArgs  可空；写入 recovery[768]，如 "recovery\n"。
**/
EFI_STATUS
EFIAPI
Tb710fuBootSlotWriteBcb (
  IN CONST CHAR8  *Command,
  IN CONST CHAR8  *RecoveryArgs OPTIONAL
  );

/** Read the active slot and boot status from the dedicated LUN4 handle. */
EFI_STATUS
EFIAPI
Tb710fuSlotQuery (
  OUT TB710FU_SLOT_INFO        *Info,
  OUT EFI_HANDLE               *DiskHandle OPTIONAL,
  OUT EFI_BLOCK_IO_PROTOCOL    **BlockIo OPTIONAL,
  OUT EFI_DISK_IO_PROTOCOL     **DiskIo OPTIONAL
  );

/**
  把槽位号转成可打印名称（"A"/"B"/"未知"）。
**/
CONST CHAR16 *
EFIAPI
Tb710fuSlotName (
  IN UINT8 Slot
  );

#endif // TB710FU_BOOT_SLOT_LIB_H_
