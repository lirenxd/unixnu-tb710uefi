/** @file
  TB710FU 只读槽位查询 + misc BCB 写入实现（单槽 ESP 引导，无切槽路径）。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DiskIo.h>
#include <Uefi/UefiGpt.h>

#include "Library/Tb710fuBootSlotLib.h"
#include "Protocol/Tb710fuUfsBootLun.h"
#include "Tb710fuBoard.h"

//
// 上限保护：真实 GPT 一般 128 项 x 128 字节，这里给足余量但不无限读。
//
#define MAX_GPT_ENTRIES        1024U
#define MAX_GPT_ENTRY_SIZE     512U

STATIC CONST CHAR8 *mAbPrefixes[] = {
  TB710FU_AB_PREFIX_BOOT,
  TB710FU_AB_PREFIX_INIT_BOOT,
  TB710FU_AB_PREFIX_VENDOR_BOOT,
  TB710FU_AB_PREFIX_RECOVERY,
  TB710FU_AB_PREFIX_DTBO,
  TB710FU_AB_PREFIX_VBMETA,
  TB710FU_AB_PREFIX_VBMETA_SYSTEM,
  TB710FU_AB_PREFIX_VBMETA_VENDOR,
  TB710FU_AB_PREFIX_UEFI,
  TB710FU_AB_PREFIX_SYSTEM,
  TB710FU_AB_PREFIX_VENDOR,
  TB710FU_AB_PREFIX_PRODUCT,
  TB710FU_AB_PREFIX_ODM,
  NULL
};

CONST CHAR16 *
EFIAPI
Tb710fuSlotName (
  IN UINT8 Slot
  )
{
  switch (Slot) {
    case TB710FU_SLOT_A:
      return L"A";
    case TB710FU_SLOT_B:
      return L"B";
    default:
      return L"未知";
  }
}

/**
  把分区名（UTF-16，内容为 ASCII）复制成 ASCII 字符串。
**/
STATIC
UINTN
PartitionNameToAscii (
  IN  CONST CHAR16 *Name,
  OUT CHAR8        *Buffer,
  IN  UINTN        BufferSize
  )
{
  UINTN Index;

  for (Index = 0; (Index < 36) && (Index + 1 < BufferSize) && (Name[Index] != 0); Index++) {
    Buffer[Index] = (CHAR8)Name[Index];
  }
  Buffer[Index] = '\0';
  return Index;
}

/**
  判断分区名是否属于需要一起切换的 A/B 分区。
**/
STATIC
BOOLEAN
IsAbPartition (
  IN CONST CHAR16 *Name,
  OUT UINT8       *Slot
  )
{
  CHAR8  Ascii[37];
  UINTN  Len;
  UINTN  Index;

  if (Name == NULL) {
    return FALSE;
  }

  Len = PartitionNameToAscii (Name, Ascii, sizeof (Ascii));
  if (Len < 3) {
    return FALSE;
  }

  if ((Ascii[Len - 2] != '_') || ((Ascii[Len - 1] != 'a') && (Ascii[Len - 1] != 'b'))) {
    return FALSE;
  }

  *Slot = (Ascii[Len - 1] == 'a') ? TB710FU_SLOT_A : TB710FU_SLOT_B;

  for (Index = 0; mAbPrefixes[Index] != NULL; Index++) {
    UINTN PrefixLen = AsciiStrLen (mAbPrefixes[Index]);
    if ((Len > PrefixLen) &&
        (AsciiStrnCmp (Ascii, mAbPrefixes[Index], PrefixLen) == 0) &&
        (Ascii[PrefixLen] == '_'))
    {
      return TRUE;
    }
  }

  return FALSE;
}

/**
  按块设备的真实逻辑块大小（UFS 为 4096 字节）直接经 BlockIo 读取任意字节区间。
**/
STATIC
EFI_STATUS
GptReadBytes (
  IN  EFI_DISK_IO_PROTOCOL   *DiskIo OPTIONAL,
  IN  EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN  UINT64                 Offset,
  IN  UINTN                  Size,
  OUT VOID                   *Buffer
  )
{
  UINT32      BlockSize;
  EFI_STATUS  Status;
  UINT64      Start;
  UINT64      End;
  UINT8       *Tmp;

  (VOID)DiskIo;
  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize == 0) {
    return EFI_DEVICE_ERROR;
  }

  Start = Offset & ~((UINT64)BlockSize - 1);
  End   = (Offset + Size + BlockSize - 1) & ~((UINT64)BlockSize - 1);
  Tmp   = AllocatePool ((UINTN)(End - Start));
  if (Tmp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      DivU64x32 (Start, BlockSize),
                      (UINTN)(End - Start),
                      Tmp
                      );
  if (!EFI_ERROR (Status)) {
    CopyMem (Buffer, Tmp + (UINTN)(Offset - Start), Size);
  }
  FreePool (Tmp);
  return Status;
}

/**
  按块设备的真实逻辑块大小（UFS 为 4096 字节）直接经 BlockIo 写入任意字节区间（整块读-改-写）。
**/
STATIC
EFI_STATUS
GptWriteBytes (
  IN EFI_DISK_IO_PROTOCOL   *DiskIo OPTIONAL,
  IN EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN UINT64                 Offset,
  IN UINTN                  Size,
  IN CONST VOID             *Buffer
  )
{
  UINT32      BlockSize;
  EFI_STATUS  Status;
  UINT64      Start;
  UINT64      End;
  UINT8       *Tmp;

  (VOID)DiskIo;
  BlockSize = BlockIo->Media->BlockSize;
  if (BlockSize == 0) {
    return EFI_DEVICE_ERROR;
  }

  Start = Offset & ~((UINT64)BlockSize - 1);
  End   = (Offset + Size + BlockSize - 1) & ~((UINT64)BlockSize - 1);
  Tmp   = AllocatePool ((UINTN)(End - Start));
  if (Tmp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = BlockIo->ReadBlocks (
                      BlockIo,
                      BlockIo->Media->MediaId,
                      DivU64x32 (Start, BlockSize),
                      (UINTN)(End - Start),
                      Tmp
                      );
  if (!EFI_ERROR (Status)) {
    CopyMem (Tmp + (UINTN)(Offset - Start), Buffer, Size);
    Status = BlockIo->WriteBlocks (
                        BlockIo,
                        BlockIo->Media->MediaId,
                        DivU64x32 (Start, BlockSize),
                        (UINTN)(End - Start),
                        Tmp
                        );
  }
  FreePool (Tmp);
  return Status;
}

/**
  从指定 LBA 读 GPT 头并做基本校验。
**/
STATIC
EFI_STATUS
ReadGptHeader (
  IN  EFI_DISK_IO_PROTOCOL           *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL          *BlockIo,
  IN  EFI_LBA                        Lba,
  OUT EFI_PARTITION_TABLE_HEADER     *Header
  )
{
  EFI_STATUS  Status;

  Status = GptReadBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Lba, BlockIo->Media->BlockSize),
                     sizeof (EFI_PARTITION_TABLE_HEADER),
                     Header
                     );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (ReadUnaligned64 ((CONST UINT64 *)&Header->Header.Signature) !=
      SIGNATURE_64 ('E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'))
  {
    return EFI_NOT_FOUND;
  }

  if ((Header->Header.HeaderSize < 92) || (Header->Header.HeaderSize > sizeof (EFI_PARTITION_TABLE_HEADER))) {
    return EFI_VOLUME_CORRUPTED;
  }

  if ((Header->SizeOfPartitionEntry != sizeof (EFI_PARTITION_ENTRY)) ||
      (Header->SizeOfPartitionEntry > MAX_GPT_ENTRY_SIZE) ||
      (Header->NumberOfPartitionEntries == 0) ||
      (Header->NumberOfPartitionEntries > MAX_GPT_ENTRIES))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  return EFI_SUCCESS;
}

/**
  校验 GPT 头自身的 CRC32。
**/
STATIC
BOOLEAN
IsGptHeaderCrcValid (
  IN EFI_PARTITION_TABLE_HEADER *Header
  )
{
  UINT32  Crc;
  UINT32  Saved;

  Saved = Header->Header.CRC32;
  Header->Header.CRC32 = 0;
  Crc = CalculateCrc32 (Header, Header->Header.HeaderSize);
  Header->Header.CRC32 = Saved;

  return (Crc == Saved);
}

/**
  读分区项数组。
**/
STATIC
EFI_STATUS
ReadEntries (
  IN  EFI_DISK_IO_PROTOCOL       *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL      *BlockIo,
  IN  EFI_PARTITION_TABLE_HEADER *Header,
  OUT EFI_PARTITION_ENTRY        **Entries,
  OUT UINTN                      *EntriesSize
  )
{
  EFI_STATUS  Status;
  UINTN       Size;

  Size = (UINTN)Header->NumberOfPartitionEntries * Header->SizeOfPartitionEntry;
  *Entries = AllocateZeroPool (Size);
  if (*Entries == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = GptReadBytes (
                     DiskIo,
                     BlockIo,
                     MultU64x32 (Header->PartitionEntryLBA, BlockIo->Media->BlockSize),
                     Size,
                     *Entries
                     );
  if (EFI_ERROR (Status)) {
    FreePool (*Entries);
    *Entries = NULL;
    return Status;
  }

  *EntriesSize = Size;
  return EFI_SUCCESS;
}

/**
  校验分区项数组 CRC32。
**/
STATIC
BOOLEAN
IsEntriesCrcValid (
  IN EFI_PARTITION_TABLE_HEADER *Header,
  IN EFI_PARTITION_ENTRY        *Entries,
  IN UINTN                      EntriesSize
  )
{
  return (CalculateCrc32 (Entries, EntriesSize) == Header->PartitionEntryArrayCRC32);
}

/**
  Only use embedded, present whole disks for diagnostics and the maintenance BCB.
**/
STATIC
BOOLEAN
IsUsableDisk (
  IN EFI_BLOCK_IO_PROTOCOL  *BlockIo
  )
{
  if ((BlockIo->Media == NULL) || BlockIo->Media->LogicalPartition) {
    return FALSE;
  }
  if (BlockIo->Media->RemovableMedia || !BlockIo->Media->MediaPresent) {
    return FALSE;
  }
  return TRUE;
}

/**
  在给定磁盘上统计 A/B 分区并判断活动槽。
**/
STATIC
EFI_STATUS
InspectDisk (
  IN  EFI_DISK_IO_PROTOCOL       *DiskIo,
  IN  EFI_BLOCK_IO_PROTOCOL      *BlockIo,
  OUT TB710FU_SLOT_INFO          *Info
  )
{
  EFI_STATUS                  Status;
  EFI_PARTITION_TABLE_HEADER  Header;
  EFI_PARTITION_ENTRY         *Entries;
  UINTN                       EntriesSize;
  UINTN                       Index;
  UINT8                       Slot;
  UINTN                       CountA;
  UINTN                       CountB;
  UINTN                       ActiveA;
  UINTN                       ActiveB;

  if (!IsUsableDisk (BlockIo)) {
    return EFI_NOT_FOUND;
  }

  Status = ReadGptHeader (DiskIo, BlockIo, 1, &Header);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!IsGptHeaderCrcValid (&Header)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSlot: 主 GPT 头 CRC 无效\n"));
    return EFI_VOLUME_CORRUPTED;
  }

  Status = ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (!IsEntriesCrcValid (&Header, Entries, EntriesSize)) {
    DEBUG ((DEBUG_WARN, "Tb710fuSlot: 分区项 CRC 无效\n"));
    FreePool (Entries);
    return EFI_VOLUME_CORRUPTED;
  }

  ZeroMem (Info, sizeof (*Info));
  CountA  = 0;
  CountB  = 0;
  ActiveA = 0;
  ActiveB = 0;

  for (Index = 0; Index < Header.NumberOfPartitionEntries; Index++) {
    if (IsZeroGuid (&Entries[Index].PartitionTypeGUID)) {
      continue;
    }
    if (!IsAbPartition (Entries[Index].PartitionName, &Slot)) {
      continue;
    }
    // ABL uses the exact boot entry. Other A/B partitions can have different flags.
    if (CompareMem (Entries[Index].PartitionName, L"boot_a", sizeof (L"boot_a")) == 0) {
      Tb710fuObserveBoot (&Info->Boot[TB710FU_SLOT_A], Entries[Index].Attributes);
    } else if (CompareMem (Entries[Index].PartitionName, L"boot_b", sizeof (L"boot_b")) == 0) {
      Tb710fuObserveBoot (&Info->Boot[TB710FU_SLOT_B], Entries[Index].Attributes);
    }
    if (Slot == TB710FU_SLOT_A) {
      CountA++;
      if ((Entries[Index].Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) != 0) {
        ActiveA++;
      }
    } else {
      CountB++;
      if ((Entries[Index].Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) != 0) {
        ActiveB++;
      }
    }
  }

  FreePool (Entries);

  if ((CountA == 0) && (CountB == 0)) {
    return EFI_NOT_FOUND;
  }

  Info->HasGpt            = TRUE;
  Info->SlotCount         = (UINT8)((CountA > 0) && (CountB > 0) ? 2 : 1);
  Info->AbPartitionCount  = CountA + CountB;
  if (ActiveB > ActiveA) {
    Info->ActiveSlot = TB710FU_SLOT_B;
  } else if (ActiveA > ActiveB) {
    Info->ActiveSlot = TB710FU_SLOT_A;
  } else if (CountA == 0) {
    Info->ActiveSlot = TB710FU_SLOT_B;
  } else if (CountB == 0) {
    Info->ActiveSlot = TB710FU_SLOT_A;
  } else {
    Info->ActiveSlot = TB710FU_SLOT_UNKNOWN;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
LocateSlotDiskHandles (
  OUT UINTN      *HandleCount,
  OUT EFI_HANDLE **Handles,
  OUT EFI_GUID   **ProtoGuid
  )
{
  EFI_STATUS  Status;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gTb710fuUfsLun4ProtocolGuid, NULL, HandleCount, Handles);
  if (!EFI_ERROR (Status) && (*HandleCount > 0)) {
    *ProtoGuid = &gTb710fuUfsLun4ProtocolGuid;
    return EFI_SUCCESS;
  }
  return EFI_NOT_FOUND;
}

/**
  写 Android bootloader_message（BCB）到 misc 分区。
  保留结构体其余字节，只清 command/status 并按参数填写。
  TB710FU 上只允许访问 UFS LUN0 的 misc。
**/
EFI_STATUS
EFIAPI
Tb710fuBootSlotWriteBcb (
  IN CONST CHAR8  *Command,
  IN CONST CHAR8  *RecoveryArgs OPTIONAL
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles;
  UINTN                      HandleCount;
  UINTN                      Index;
  EFI_BLOCK_IO_PROTOCOL      *BlockIo;
  EFI_DISK_IO_PROTOCOL       *DiskIo;
  EFI_PARTITION_TABLE_HEADER Header;
  EFI_PARTITION_ENTRY        *Entries;
  UINTN                      EntriesSize;
  UINTN                      EntryIndex;
  UINT64                     StartLba;
  UINT8                      *Buffer;
  CHAR8                      NameAscii[36];
  BOOLEAN                    Found;

  if (Command == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Found       = FALSE;
  StartLba    = 0;
  Handles     = NULL;
  HandleCount = 0;
  Status = gBS->LocateHandleBuffer (ByProtocol, &gTb710fuUfsLun0ProtocolGuid, NULL, &HandleCount, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; Index < HandleCount && !Found; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gTb710fuUfsLun0ProtocolGuid, (VOID **)&BlockIo))) {
      continue;
    }
    if (!IsUsableDisk (BlockIo)) {
      continue;
    }
    DiskIo = NULL;
    (VOID)gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);
    if (EFI_ERROR (ReadGptHeader (DiskIo, BlockIo, 1, &Header)) ||
        EFI_ERROR (ReadEntries (DiskIo, BlockIo, &Header, &Entries, &EntriesSize)))
    {
      continue;
    }
    if (!IsGptHeaderCrcValid (&Header) ||
        !IsEntriesCrcValid (&Header, Entries, EntriesSize))
    {
      FreePool (Entries);
      continue;
    }
    for (EntryIndex = 0; EntryIndex < Header.NumberOfPartitionEntries; EntryIndex++) {
      if (IsZeroGuid (&Entries[EntryIndex].PartitionTypeGUID)) {
        continue;
      }
      PartitionNameToAscii (Entries[EntryIndex].PartitionName, NameAscii, sizeof (NameAscii));
      if (AsciiStrCmp (NameAscii, "misc") == 0) {
        if ((Entries[EntryIndex].StartingLBA < Header.FirstUsableLBA) ||
            (Entries[EntryIndex].EndingLBA > Header.LastUsableLBA) ||
            (Entries[EntryIndex].EndingLBA < Entries[EntryIndex].StartingLBA) ||
            (MultU64x32 (Entries[EntryIndex].EndingLBA - Entries[EntryIndex].StartingLBA + 1, BlockIo->Media->BlockSize) < 4096))
        {
          continue;
        }
        StartLba = Entries[EntryIndex].StartingLBA;
        Found    = TRUE;
        break;
      }
    }
    FreePool (Entries);
    if (!Found) {
      continue;
    }

    Buffer = AllocateZeroPool (4096);
    if (Buffer == NULL) {
      FreePool (Handles);
      return EFI_OUT_OF_RESOURCES;
    }

    Status = GptReadBytes (DiskIo, BlockIo, MultU64x32 (StartLba, BlockIo->Media->BlockSize), 4096, Buffer);
    if (!EFI_ERROR (Status)) {
      // command[32] @0, status[32] @32, recovery[768] @64
      ZeroMem (Buffer, 64 + 768);
      AsciiStrnCpyS ((CHAR8 *)Buffer, 32, Command, 31);
      if (RecoveryArgs != NULL) {
        AsciiStrnCpyS ((CHAR8 *)Buffer + 64, 768, RecoveryArgs, 767);
      }
      Status = GptWriteBytes (DiskIo, BlockIo, MultU64x32 (StartLba, BlockIo->Media->BlockSize), 4096, Buffer);
      if (!EFI_ERROR (Status) && (BlockIo->FlushBlocks != NULL)) {
        Status = BlockIo->FlushBlocks (BlockIo);
      }
    }
    FreePool (Buffer);
  }

  FreePool (Handles);

  if (!Found) {
    return EFI_NOT_FOUND;
  }
  return Status;
}

EFI_STATUS
EFIAPI
Tb710fuSlotQuery (
  OUT TB710FU_SLOT_INFO        *Info,
  OUT EFI_HANDLE               *DiskHandle OPTIONAL,
  OUT EFI_BLOCK_IO_PROTOCOL    **BlockIoOut OPTIONAL,
  OUT EFI_DISK_IO_PROTOCOL     **DiskIoOut OPTIONAL
  )
{
  EFI_STATUS              Status;
  EFI_HANDLE              *Handles;
  UINTN                   HandleCount;
  UINTN                   Index;
  EFI_BLOCK_IO_PROTOCOL   *BlockIo;
  EFI_DISK_IO_PROTOCOL    *DiskIo;
  TB710FU_SLOT_INFO       Local;

  EFI_GUID                *ProtoGuid;

  if (Info == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Info, sizeof (*Info));
  Info->ActiveSlot = TB710FU_SLOT_UNKNOWN;

  Status = LocateSlotDiskHandles (&HandleCount, &Handles, &ProtoGuid);
  if (EFI_ERROR (Status)) {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], ProtoGuid, (VOID **)&BlockIo);
    if (EFI_ERROR (Status)) {
      continue;
    }

    if (!IsUsableDisk (BlockIo)) {
      continue;
    }

    DiskIo = NULL;
    (VOID)gBS->HandleProtocol (Handles[Index], &gEfiDiskIoProtocolGuid, (VOID **)&DiskIo);

    Status = InspectDisk (DiskIo, BlockIo, &Local);
    if (EFI_ERROR (Status) || !Local.HasGpt) {
      continue;
    }

    CopyMem (Info, &Local, sizeof (*Info));
    if (DiskHandle != NULL) {
      *DiskHandle = Handles[Index];
    }
    if (BlockIoOut != NULL) {
      *BlockIoOut = BlockIo;
    }
    if (DiskIoOut != NULL) {
      *DiskIoOut = DiskIo;
    }
    FreePool (Handles);
    return EFI_SUCCESS;
  }

  FreePool (Handles);
  return EFI_NOT_FOUND;
}
