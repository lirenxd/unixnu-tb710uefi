/** @file
  Minimal first-stage menu launcher embedded in boot_a's UEFI FD.

  BDS launches this application via PcdBootManagerMenuFile. Its only job is
  to load the external menu application from the ESP:
    \EFI\TB710FU\MENU.EFI
  so the menu UI can be updated on the ESP without repacking boot_a.
  Falls back to \EFI\BOOT\BOOTAA64.EFI (GRUB) if the external menu is absent.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FdtLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>

#define TB_LAUNCHER_LOG_ADDR  0x81CE4300ULL
#define TB_ANDROID_REQ_ADDR   0x81CE4400ULL
#define TB_ANDROID_REQ_MAGIC  0x544E4441524F414CULL
#define TB_CHARGER_MODE_ADDR  0x81CE4500ULL
#define TB_CHARGER_MODE_MAGIC 0x4745524843415247ULL  /* "CHARGERG" */

/* PMK8550 SPMI MMIO path (proven by MenuSetPmk8550RebootMode in Tb710fuMenu.c).
 * SDAM_5 = PMIC usid0 PID 0x74, SDAM_6 = PID 0x75, each exposes 0x40..0xBF. */
#define MENU_SPMI_CORE_BASE    0x0C400000U
#define MENU_SPMI_CONFIG_BASE  0x0C42D000U
#define MENU_SPMI_OBS_BASE     0x0C440000U
#define MENU_SPMI_OBS_STRIDE   0x20U
#define MENU_SDAM5_PPID        0x074U
#define MENU_SDAM6_PPID        0x075U

STATIC
BOOLEAN
MenuSpmiWait (
  IN UINTN  Base
  )
{
  UINTN  Try;

  for (Try = 0; Try < 1000U; Try++) {
    UINT32  St = MmioRead32 (Base + 8U);
    if ((St & 1U) != 0) {
      return ((St & 0xEU) == 0);
    }
    MicroSecondDelay (10);
  }
  return FALSE;
}

STATIC
INTN
MenuSpmiApidForPpid (
  IN UINTN  PpId,
  OUT UINT8 *OwnerOut
  )
{
  UINTN  Count = MmioRead32 (MENU_SPMI_CORE_BASE + 4U) & 0x7FFU;
  UINTN  Idx;
  INTN   Fallback = -1;

  *OwnerOut = 0xFFU;
  if ((Count == 0U) || (Count > 1024U)) {
    return -1;
  }
  for (Idx = 0; Idx < Count; Idx++) {
    UINT32  Map   = MmioRead32 (MENU_SPMI_CORE_BASE + 0x2000U + 4U * Idx);
    UINT8   Owner = (UINT8)(MmioRead32 (MENU_SPMI_CONFIG_BASE + 4U * Idx) & 7U);
    if (((Map >> 8) & 0xFFFU) == PpId) {
      if (Owner == 0U) {
        *OwnerOut = Owner;
        return (INTN)Idx;
      }
      if (Fallback < 0) {
        Fallback = (INTN)Idx;
        *OwnerOut = Owner;
      }
    }
  }
  return Fallback;
}

STATIC
BOOLEAN
MenuReadSdamWindow (
  IN INTN   Apid,
  OUT UINT8 *Out128
  )
{
  UINTN  Obs = MENU_SPMI_OBS_BASE + MENU_SPMI_OBS_STRIDE * (UINTN)Apid;
  UINTN  Idx;

  for (Idx = 0; Idx < 128U; Idx++) {
    UINT8  Val;
    MmioWrite32 (Obs + 0U, (1U << 27) | ((UINT32)(0x40U + Idx) << 4));
    MemoryFence ();
    if (!MenuSpmiWait (Obs)) {
      return FALSE;
    }
    Val = (UINT8)MmioRead32 (Obs + 24U);
    Out128[Idx] = Val;
  }
  return TRUE;
}

STATIC
UINT8
MenuWinByte (
  IN CONST UINT8  *B5,
  IN CONST UINT8  *B6,
  IN UINT32        Flat
  )
{
  UINT32  F = Flat % 234U;
  UINT32  B = F / 117U;
  UINT32  O = 0x4bU + (F % 117U);

  return (B == 0U) ? B5[O - 0x40U] : B6[O - 0x40U];
}

/** Read SDAM_5/6 PON log via SPMI MMIO and apply the §5384 cycle-boundary
 * verdict (same rule as tb-ponlog.c): last RESET_TRIGGER bounds the cycle,
 * earliest PON_TRIGGER after it decides charger vs normal.
**/
STATIC
BOOLEAN
MenuPonIsCharger (
  OUT CHAR8  *Log,
  IN UINTN    LogSize
  )
{
  STATIC CONST UINT16  Triggers[] = { 0x71C2, 0x31C2, 0x0202, 0x18A0, 0x2763, 0x8732 };
  UINT8                B5[128];
  UINT8                B6[128];
  UINT8                Owner5 = 0xFFU;
  UINT8                Owner6 = 0xFFU;
  INTN                 Apid5;
  INTN                 Apid6;
  UINT8                Num;
  UINT8                Ptr;
  UINT8                Sd;
  UINT32               Head;
  UINT32               I;
  INT32                Boundary = -1;
  INT32                CauseIdx = -1;
  UINT16               Cause = 0;
  UINTN                K;

  Apid5 = MenuSpmiApidForPpid (MENU_SDAM5_PPID, &Owner5);
  Apid6 = MenuSpmiApidForPpid (MENU_SDAM6_PPID, &Owner6);
  if ((Apid5 < 0) || (Apid6 < 0) ||
      !MenuReadSdamWindow (Apid5, B5) || !MenuReadSdamWindow (Apid6, B6))
  {
    AsciiSPrint (Log, LogSize, "PON verdict=spmi-fail apid=(%d,%d) owner=(%d,%d)\n",
      (INT32)Apid5, (INT32)Apid6, Owner5, Owner6);
    return FALSE;
  }
  AsciiSPrint (Log, LogSize, "PON raw apid=(%d,%d) owner=(%d,%d) b5=%02x%02x%02x%02x\n",
    (INT32)Apid5, (INT32)Apid6, Owner5, Owner6,
    B5[5], B5[6], B5[7], B5[11]);

  Num = B5[0x45U - 0x40U];
  Ptr = B5[0x46U - 0x40U];
  Sd  = B5[0x47U - 0x40U];
  if ((Num != 1U) || (Ptr < 0x4bU) || (Ptr > 0xbfU) || (Sd >= 2U)) {
    AsciiSPrint (Log, LogSize, "PON verdict=hdr-bad num=%d ptr=0x%x sd=%d\n", Num, Ptr, Sd);
    return FALSE;
  }
  Head = (UINT32)(Ptr - 0x4bU) + ((Sd == 1U) ? 117U : 0U);

  for (I = 1U; I <= 58U; I++) {
    UINT32  Pos = (Head + 234U - I * 4U) % 234U;
    UINT8   Ev  = MenuWinByte (B5, B6, Pos + 1U);
    UINT16  D   = (UINT16)(((UINT16)MenuWinByte (B5, B6, Pos + 2U) << 8) |
                            MenuWinByte (B5, B6, Pos + 3U));
    if (Ev == 0x06U) {
      Boundary = (INT32)I;
      break;
    }
    if (Ev == 0x01U) {
      CauseIdx = (INT32)I;
      Cause = D;
    }
  }
  for (K = 0; K < sizeof (Triggers) / sizeof (Triggers[0]); K++) {
    if (Cause == Triggers[K]) {
      AsciiSPrint (Log, LogSize,
        "PON verdict=charger ptr=0x%x sd=%d boundary=#%d pon=#%d data=0x%04x\n",
        Ptr, Sd, Boundary, CauseIdx, Cause);
      return TRUE;
    }
  }
  AsciiSPrint (Log, LogSize,
    "PON verdict=normal ptr=0x%x sd=%d boundary=#%d pon=#%d data=0x%04x\n",
    Ptr, Sd, Boundary, CauseIdx, Cause);
  return FALSE;
}

VOID
EFIAPI
Tb710fuBootLinux (
  IN UINT64  KernelEntry,
  IN UINT64  Dtb
  );

STATIC
EFI_STATUS
LoadEspImage (
  IN EFI_HANDLE  ParentImage,
  IN CHAR16     *Path
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                      *Handles = NULL;
  UINTN                            Count = 0;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  EFI_FILE_PROTOCOL               *File;
  EFI_DEVICE_PATH_PROTOCOL        *Dp;
  EFI_HANDLE                       ImageHandle = NULL;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (Count == 0)) {
    return EFI_NOT_FOUND;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiSimpleFileSystemProtocolGuid,
                    (VOID **)&Fs
                    );
    if (EFI_ERROR (Status)) {
      continue;
    }
    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status)) {
      continue;
    }
    Status = Root->Open (Root, &File, Path, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR (Status)) {
      Root->Close (Root);
      continue;
    }
    File->Close (File);
    Root->Close (Root);

    Dp = FileDevicePath (Handles[Index], Path);
    if (Dp == NULL) {
      continue;
    }
    Status = gBS->LoadImage (FALSE, ParentImage, Dp, NULL, 0, &ImageHandle);
    FreePool (Dp);
    if (EFI_ERROR (Status)) {
      continue;
    }
    return gBS->StartImage (ImageHandle, NULL, NULL);
  }

  return EFI_NOT_FOUND;
}

/** Perform the actual Android handoff from boot_a's identity-mapped FD.
  MENU.EFI only publishes the request at 0x81CE4400; the cache/MMU teardown
  and branch must run from the FD (same proven environment as the in-FD menu).
**/
STATIC
VOID
LaunchAndroidFromRequest (
  VOID
  )
{
  CONST UINT64  *Req = (CONST UINT64 *)(UINTN)TB_ANDROID_REQ_ADDR;
  CHAR8         *Log = (CHAR8 *)(UINTN)TB_LAUNCHER_LOG_ADDR;
  UINT64         Entry;
  UINT64         Dtb;
  UINT64         BaseImg;
  if (Req[2] != TB_ANDROID_REQ_MAGIC) {
    return;
  }
  ((UINT64 *)(UINTN)TB_ANDROID_REQ_ADDR)[2] = 0;
  Entry   = Req[0];
  Dtb     = Req[1];
  BaseImg = Req[3];
  AsciiSPrint (Log, 0x100,
    "TB710FU_LAUNCHER: ANDROID JUMP 0x%lx DTB 0x%lx\n", Entry, Dtb);

  /* If ABL marked this boot as charger-mode (power-off + VBUS), neutralize
   * androidboot.mode=charger in /chosen bootargs with an equal-length in-place
   * edit ("charger" -> "normal ") so Android init does not enter charger mode
   * (black screen) when launched from the UEFI menu. No DTB resize/pack. */
  {
    STATIC CONST CHAR8  Pattern[] = "androidboot.mode=charger";
    INT32               Chosen = FdtPathOffset ((VOID *)(UINTN)Dtb, "/chosen");
    INT32               Len = 0;
    CHAR8              *Args;
    UINTN               Pos;

    if (Chosen >= 0) {
      Args = (CHAR8 *)(UINTN)FdtGetProp ((VOID *)(UINTN)Dtb, Chosen, "bootargs", &Len);
      if ((Args != NULL) && (Len > 0)) {
        for (Pos = 0; (Pos + sizeof (Pattern) - 1) <= (UINTN)Len; Pos++) {
          if (CompareMem (Args + Pos, Pattern, sizeof (Pattern) - 1) == 0) {
            CopyMem (Args + Pos + sizeof ("androidboot.mode=") - 1, "normal ", 7);
            AsciiSPrint (Log, 0x100,
              "TB710FU_LAUNCHER: androidboot.mode=charger -> normal\n");
            break;
          }
        }
      }
    }
  }

  /* Clean the ESP-loaded kernel (36 MiB), DTB and ramdisk/initrd to PoC */
  WriteBackDataCacheRange ((VOID *)(UINTN)BaseImg, 0x2400000U);
  WriteBackDataCacheRange ((VOID *)(UINTN)Dtb, 0x200000U);
  WriteBackDataCacheRange ((VOID *)(UINTN)0xB751C000ULL, 0xB00000U);
  ArmDataMemoryBarrier ();
  ArmInvalidateInstructionCache ();
  ArmDataMemoryBarrier ();
  ArmDisableMmu ();
  Tb710fuBootLinux (Entry, Dtb);
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  CHAR8  *Log = (CHAR8 *)(UINTN)TB_LAUNCHER_LOG_ADDR;
  EFI_STATUS  Status;

  Log[0] = '\0';
  /* First-stage off-mode charging: read SDAM_5/6 PON log via SPMI MMIO.
   * charger -> hand ESP MENU.EFI the charger-mode flag (never boot Linux);
   * normal  -> clear flag and show the normal boot menu. */
  ((UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] =
    MenuPonIsCharger (Log, 0x100) ? TB_CHARGER_MODE_MAGIC : 0ULL;
  /* Clear any stale Android handoff request from a previous boot cycle */
  ((UINT64 *)(UINTN)TB_ANDROID_REQ_ADDR)[2] = 0;
  Status = LoadEspImage (ImageHandle, L"\\EFI\\TB710FU\\MENU.EFI");
  LaunchAndroidFromRequest ();
  if (Status == EFI_SUCCESS) {
    /* MENU.EFI returned EFI_SUCCESS for the UniXNU (macOS) choice: hand
     * control back to BDS so it boots the firmware-registered UniXNU boot
     * option (UniXNUDxe) instead of falling through to GRUB. */
    AsciiSPrint (Log, 0x100, "TB710FU_LAUNCHER: MENU.EFI chose UniXNU, return to BDS\n");
    return EFI_SUCCESS;
  }

  AsciiSPrint (Log, 0x100, "TB710FU_LAUNCHER: MENU.EFI returned %r, fallback BOOTAA64.EFI\n", Status);
  return LoadEspImage (ImageHandle, L"\\EFI\\BOOT\\BOOTAA64.EFI");
}
