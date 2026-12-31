/** @file
  Record the stock device tree and initrd that ABL passed to boot_a.
  The Android Image itself is a file on the same ESP as MENU.EFI.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Tb710fuAndroidHandoff.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/HobLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>

#define TB_HANDOFF_LOG_ADDR  0x81CE4000ULL
#define TB_ANDROID_LOG_ADDR  0x81CE4100ULL
// The following pages of UEFI_Log hold handoff arguments, not log text.
#define TB_HANDOFF_LOG_SIZE  0x100U

STATIC
BOOLEAN
SystemBuffer (
  IN UINT64 Address,
  IN UINT64 Size
  )
{
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR Region;
  if ((Size == 0) || EFI_ERROR (gDS->GetMemorySpaceDescriptor (Address, &Region))) {
    return FALSE;
  }
  return (Region.GcdMemoryType == EfiGcdMemoryTypeSystemMemory) &&
         (Address >= Region.BaseAddress) && (Size <= Region.Length) &&
         ((Address - Region.BaseAddress) <= Region.Length - Size);
}

STATIC UINT64
FdtBeToU64 (
  CONST VOID  *Data,
  INT32        Length
  )
{
  UINT64  Value = 0;
  UINT32  Index;

  if (Data == NULL || (Length != 4 && Length != 8)) {
    return 0;
  }
  for (Index = 0; Index < (UINT32)Length; Index++) {
    Value = (Value << 8) | ((CONST UINT8 *)Data)[Index];
  }
  return Value;
}

EFI_STATUS
EFIAPI
Tb710fuHandoffDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HOB_GUID_TYPE  *Hob;
  UINT64              Dtb;
  INT32               Chosen;
  INT32               Len;
  CONST VOID         *Prop;
  UINT64              InitrdStart;
  UINT64              InitrdEnd;
  CHAR8              *Log;

  Log = (CHAR8 *)(UINTN)TB_HANDOFF_LOG_ADDR;
  ZeroMem (TB_HANDOFF, sizeof (*TB_HANDOFF));
  ZeroMem ((VOID *)(UINTN)TB_ANDROID_LOG_ADDR, 0x100);
  TB_HANDOFF->Profile = TB_MENU_PROFILE;
  Hob = GetFirstGuidHob (&gSiliciumEntryArgHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (UINT64))) {
    AsciiSPrint (Log, TB_HANDOFF_LOG_SIZE, "TB710FU_HANDOFF: NO_ENTRY_ARG_HOB\n");
    DEBUG ((EFI_D_WARN, "%a", Log));
    return EFI_SUCCESS;
  }

  Dtb = *(UINT64 *)GET_GUID_HOB_DATA (Hob);
  if ((!SystemBuffer (Dtb, 40)) || (FdtCheckHeader ((VOID *)(UINTN)Dtb) != 0) ||
      (FdtTotalSize ((VOID *)(UINTN)Dtb) > SIZE_2MB) ||
      !SystemBuffer (Dtb, FdtTotalSize ((VOID *)(UINTN)Dtb))) {
    AsciiSPrint (Log, TB_HANDOFF_LOG_SIZE, "TB710FU_HANDOFF: INVALID_FDT 0x%lx\n", Dtb);
    DEBUG ((EFI_D_WARN, "%a", Log));
    return EFI_SUCCESS;
  }

  Chosen = FdtPathOffset ((VOID *)(UINTN)Dtb, "/chosen");
  InitrdStart = 0;
  InitrdEnd = 0;
  Prop = NULL;
  Len = 0;
  if (Chosen >= 0) {
    Prop = FdtGetProp ((VOID *)(UINTN)Dtb, Chosen, "linux,initrd-start", &Len);
    InitrdStart = FdtBeToU64 (Prop, Len);
    Prop = FdtGetProp ((VOID *)(UINTN)Dtb, Chosen, "linux,initrd-end", &Len);
    InitrdEnd = FdtBeToU64 (Prop, Len);
  }

  AsciiSPrint (
                Log, TB_HANDOFF_LOG_SIZE,
                "TB710FU: FDT=0x%lx SIZE=0x%x INITRD=0x%lx-0x%lx",
                Dtb, FdtTotalSize ((VOID *)(UINTN)Dtb), InitrdStart, InitrdEnd);
  DEBUG ((EFI_D_WARN, "TB710FU_HANDOFF: %a\n", Log));
  {
    UINTN  Size = FdtTotalSize ((VOID *)(UINTN)Dtb);
    CHAR8  *AndLog = (CHAR8 *)(UINTN)TB_ANDROID_LOG_ADDR;

    if (!TbAndroidRangesValid (Dtb, Size, InitrdStart, InitrdEnd) ||
        !SystemBuffer (InitrdStart, InitrdEnd - InitrdStart)) {
      AsciiSPrint (AndLog, 0x100, "TB710FU_ANDROID: invalid ABL buffers\n");
      return EFI_SUCCESS;
    }
    TB_HANDOFF->DtbCrc      = CalculateCrc32 ((VOID *)(UINTN)Dtb, Size);
    TB_HANDOFF->InitrdCrc   = CalculateCrc32 ((VOID *)(UINTN)InitrdStart, InitrdEnd - InitrdStart);
    TB_HANDOFF->InitrdStart = InitrdStart;
    TB_HANDOFF->InitrdEnd   = InitrdEnd;
    TB_HANDOFF->DtbBytes    = Size;
    TB_HANDOFF->Dtb         = Dtb;
    AsciiSPrint (AndLog, 0x100, "TB710FU_ANDROID: ABL buffers recorded\n");
  }
  return EFI_SUCCESS;
}
