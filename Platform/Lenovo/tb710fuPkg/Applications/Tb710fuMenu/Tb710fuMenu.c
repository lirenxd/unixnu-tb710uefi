/** @file
  TB710FU 单槽 ESP 菜单。所有交互入口共用编译选定的 Linux 或 macOS 引导路径。
  仅在用户选择 Android 后返回 boot_a 第一级执行直接交接。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Tb710fuAndroidHandoff.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FdtLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/GraphicsOutput.h>
#include <Protocol/SerialIo.h>
#include <Protocol/SimpleFileSystem.h>
#include <Library/DevicePathLib.h>

#include "Library/Tb710fuBootSlotLib.h"
#include "Library/Tb710fuAdc5.h"
#include "Tb710fuChargerBoot.h"
#include "Protocol/Tb710fuBattery.h"
#include "Protocol/Tb710fuKey.h"
#include "Protocol/Tb710fuTouch.h"
#include "Protocol/Tb710fuPanelPower.h"
#include "Protocol/Tb710fuUfsBootLun.h"
#include "Tb710fuMenuUi.h"
#include "Tb710fuTarget.h"

typedef enum {
  ACTION_BOOT,
  ACTION_ANDROID,
  ACTION_FASTBOOTD,
  ACTION_FASTBOOT,
  ACTION_EDL,
  ACTION_SLOT_INFO,
  ACTION_CDC,
  ACTION_REBOOT,
  ACTION_SHUTDOWN,
  ACTION_BACK,
  ACTION_OPEN_TOOLS
} TB710FU_MENU_ACTION;

STATIC EFI_HANDLE mBootVolume;
STATIC BOOLEAN    mTargetReady;
STATIC INTN       mTargetTimeout;
STATIC TB_MENU_PATH mBootPath;

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mGop;
STATIC TB710FU_UI_SURFACE            mSurface;
STATIC TB710FU_UI_STATE              mUiState;

STATIC TB710FU_KEY_PROTOCOL          *mKeys;
STATIC TB710FU_TOUCH_PROTOCOL        *mTouch;
STATIC TB710FU_BATTERY_PROTOCOL      *mBattery;
STATIC TB710FU_PANEL_POWER_PROTOCOL  *mPanelPower;
STATIC EFI_SERIAL_IO_PROTOCOL        *mSerial;

STATIC TB710FU_SLOT_INFO             mSlotInfo;
STATIC BOOLEAN                       mSlotOk;
STATIC UINT8                         mAndroidSlot;
STATIC BOOLEAN                       mAndroidSlotOk;
STATIC BOOLEAN                       mAndroidHandoffReady;
STATIC BOOLEAN                       mTouchReady;
STATIC CHAR16                        mTouchLabel[48];
STATIC CHAR16                        mSubBuf[6][64];

STATIC UINT8                         mSerialLine[64];
STATIC UINTN                         mSerialLineLen;
STATIC BOOLEAN                       mSerialPolling;
STATIC BOOLEAN                       mSerialRequestedBoot;
STATIC BOOLEAN                       mSerialRequestedAndroid;
STATIC BOOLEAN                       mAndroidHandoffRequested;

STATIC BOOLEAN                       mTouchDownLatch;
STATIC UINT32                        mTouchDownX;
STATIC UINT32                        mTouchDownY;

typedef struct {
  BOOLEAN  Power;
  BOOLEAN  VolumeUp;
  BOOLEAN  VolumeDown;
} EDGES;

STATIC EDGES  mLastEdges;

STATIC VOID SerialPrint (IN CHAR8 *Text);
STATIC VOID DoCdcTest (VOID);
STATIC VOID ShowSystemInfoModal (VOID);

//
// ------------------------- 底层复位与 SMC -------------------------
//
STATIC
INT64
MenuSmc4 (
  IN  UINT64  Fn,
  IN  UINT64  A1,
  IN  UINT64  A2,
  IN  UINT64  A3,
  OUT UINT64  *R1 OPTIONAL
  )
{
  register UINT64  X0 __asm__ ("x0") = Fn;
  register UINT64  X1 __asm__ ("x1") = A1;
  register UINT64  X2 __asm__ ("x2") = A2;
  register UINT64  X3 __asm__ ("x3") = A3;
  register UINT64  X4 __asm__ ("x4") = 0;
  register UINT64  X5 __asm__ ("x5") = 0;
  register UINT64  X6 __asm__ ("x6") = 0;
  register UINT64  X7 __asm__ ("x7") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3),
      "+r" (X4), "+r" (X5), "+r" (X6), "+r" (X7)
    :
    : "memory"
  );
  if (R1 != NULL) {
    *R1 = X1;
  }
  return (INT64)X0;
}

STATIC
VOID
MenuPsciColdReset (
  VOID
  )
{
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  (VOID)MenuSmc4 (0x84000009ULL, 0, 0, 0, NULL);
}

//
// SM8650 PMK8550 SDAM2 reboot-reason@48（SPMI v7, PPID 0x071, bits [7:1]）
//   mode = 0x00: 正常启动（清除）
//   mode = 0x01: Recovery
//   mode = 0x02: Bootloader Fastboot
// 与同板 XNU CdcXnu.c 实机验证路径完全一致。
//
#define MENU_SPMI_CORE_BASE    0x0C400000U
#define MENU_SPMI_CONFIG_BASE  0x0C42D000U
#define MENU_SPMI_OBS_BASE     0x0C440000U
#define MENU_SPMI_CHAN_BASE    0x0C500000U
#define MENU_SPMI_OBS_STRIDE   0x20U
#define MENU_SPMI_CHAN_STRIDE  0x1000U
#define MENU_SDAM2_PPID        0x071U
#define MENU_SDAM2_REBOOT_OFF  0x48U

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
BOOLEAN
MenuSetPmk8550RebootMode (
  IN UINT8  Mode
  )
{
  UINTN  Count;
  UINTN  Idx;
  INTN   Apid;
  UINTN  Obs;
  UINTN  Ch;
  UINT8  OldVal;
  UINT8  Want;

  Count = MmioRead32 (MENU_SPMI_CORE_BASE + 4U) & 0x7FFU;
  if ((Count == 0) || (Count > 1024U)) {
    return FALSE;
  }

  Apid = -1;
  for (Idx = 0; Idx < Count; Idx++) {
    UINT32  Map   = MmioRead32 (MENU_SPMI_CORE_BASE + 0x2000U + 4U * Idx);
    UINT32  Owner = MmioRead32 (MENU_SPMI_CONFIG_BASE + 4U * Idx) & 7U;
    if ((((Map >> 8) & 0xFFFU) == MENU_SDAM2_PPID) && (Owner == 0)) {
      Apid = (INTN)Idx;
      break;
    }
  }
  if (Apid < 0) {
    return FALSE;
  }

  Obs    = MENU_SPMI_OBS_BASE + MENU_SPMI_OBS_STRIDE * (UINTN)Apid;
  Ch     = MENU_SPMI_CHAN_BASE + MENU_SPMI_CHAN_STRIDE * (UINTN)Apid;
  OldVal = 0;

  MmioWrite32 (Obs + 0U, (1U << 27) | ((UINT32)MENU_SDAM2_REBOOT_OFF << 4));
  MemoryFence ();
  if (MenuSpmiWait (Obs)) {
    OldVal = (UINT8)MmioRead32 (Obs + 24U);
  }

  Want = (UINT8)((OldVal & 0x01U) | (UINT8)((Mode & 0x7FU) << 1));
  MmioWrite32 (Ch + 16U, Want);
  MmioWrite32 (Ch + 0U, ((UINT32)MENU_SDAM2_REBOOT_OFF << 4));
  MemoryFence ();
  return MenuSpmiWait (Ch);
}

//
// ------------------------- 图形初始化与状态构建 -------------------------
//
STATIC
EFI_STATUS
InitGraphics (
  VOID
  )
{
  EFI_STATUS  Status;
  UINTN       ShadowBytes;

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem (&mSurface, sizeof (mSurface));
  if (mGop->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
    mSurface.BgrOrder = FALSE;
  } else if (mGop->Mode->Info->PixelFormat == PixelRedGreenBlueReserved8BitPerColor) {
    mSurface.BgrOrder = TRUE;
  } else {
    return EFI_UNSUPPORTED;
  }

  mSurface.Fb     = (UINT32 *)(UINTN)mGop->Mode->FrameBufferBase;
  mSurface.Stride = mGop->Mode->Info->PixelsPerScanLine;
  mSurface.Width  = mGop->Mode->Info->HorizontalResolution;
  mSurface.Height = mGop->Mode->Info->VerticalResolution;

  if ((mSurface.Width > 0) && (mSurface.Height > 0)) {
    ShadowBytes       = (UINTN)mSurface.Width * (UINTN)mSurface.Height * sizeof (UINT32);
    mSurface.ShadowFb = AllocatePool (ShadowBytes);
  }

  DEBUG ((DEBUG_INFO, "Tb710fuMenu: GOP %ux%u stride %u shadow=%a\n",
          mSurface.Width, mSurface.Height, mSurface.Stride,
          (mSurface.ShadowFb != NULL) ? "on" : "off"));
  return EFI_SUCCESS;
}

STATIC
VOID
CleanupGraphics (
  VOID
  )
{
  if ((mSurface.Fb != NULL) && (mSurface.Stride > 0) && (mSurface.Height > 0)) {
    ZeroMem (mSurface.Fb, (UINTN)mSurface.Stride * (UINTN)mSurface.Height * sizeof (UINT32));
    MemoryFence ();
  }
  if (mSurface.ShadowFb != NULL) {
    FreePool (mSurface.ShadowFb);
    mSurface.ShadowFb = NULL;
  }
}

STATIC
VOID
RefreshBatteryState (
  VOID
  )
{
  TB710FU_BATTERY_INFO  Info;

  mUiState.HasBattery      = FALSE;
  mUiState.BatteryPercent  = 0;
  mUiState.BatteryMv       = 0;
  mUiState.BatteryCharging = FALSE;
  mUiState.BatteryFull     = FALSE;
  /* Keep last valid PowerMw across transient GetInfo failures so the UI
   * never flickers between "X.XW" and "--W". */
  if (mBattery == NULL) {
    mUiState.BatteryPowerMw = 0;
  }

  if (mBattery != NULL) {
    ZeroMem (&Info, sizeof (Info));
    if (!EFI_ERROR (mBattery->GetInfo (mBattery, &Info))) {
      mUiState.HasBattery      = TRUE;
      mUiState.BatteryPercent  = Info.Percent;
      mUiState.BatteryMv       = Info.VoltageMv;
      mUiState.BatteryCharging = (Info.ChargeState == Tb710fuChargeCharging);
      mUiState.BatteryFull     = (Info.ChargeState == Tb710fuChargeFull);
      mUiState.BatteryPowerMw  = Info.PowerMw;
    }
  }
}

// Only the picker may briefly retain a percentage. Never use a cached
// sample for the charge decision, input power or the unplug timer.
STATIC
VOID
RefreshPickerBattery (VOID)
{
  STATIC UINT64 LastSample;
  BOOLEAN       HadBattery = mUiState.HasBattery;
  UINT8         Percent = mUiState.BatteryPercent;
  UINT32        Millivolts = mUiState.BatteryMv;

  RefreshBatteryState ();
  if (mUiState.HasBattery) {
    LastSample = GetPerformanceCounter ();
  } else {
    mUiState.BatteryPowerMw = 0;
    if (HadBattery && (mBattery != NULL) &&
        (GetTimeInNanoSecond (GetPerformanceCounter () - LastSample) < 15000000000ULL)) {
      mUiState.BatteryPercent = Percent;
      mUiState.BatteryMv = Millivolts;
      mUiState.HasBattery = TRUE;
    }
  }
}

STATIC
VOID
RefreshHardwareStatus (
  VOID
  )
{
  TB710FU_TOUCH_STATE  TouchProbe;

  mTargetReady   = Tb710fuTargetReady (mBootVolume, &mTargetTimeout);
  mSlotOk        = !EFI_ERROR (Tb710fuSlotQuery (&mSlotInfo, NULL, NULL, NULL));
  // ABL and both OS choices use A. Query GPT without changing its attributes.
  mAndroidSlotOk = mSlotOk && (mSlotInfo.ActiveSlot == TB710FU_SLOT_A);
  mAndroidSlot = mAndroidSlotOk ? TB710FU_SLOT_A : TB710FU_SLOT_UNKNOWN;
  mAndroidHandoffReady =
    (TB_HANDOFF->Dtb != 0) &&
    Tb710fuPayloadPresent (mBootVolume, TB_ANDROID_PATH);

  mTouchReady = FALSE;
  if (mTouch != NULL) {
    mTouchReady = !EFI_ERROR (mTouch->Poll (mTouch, &TouchProbe));
    UnicodeSPrint (
      mTouchLabel,
      sizeof (mTouchLabel),
      L"%s",
      (mTouch->FirmwareName != NULL) ? mTouch->FirmwareName : L"待检测"
      );
  } else {
    UnicodeSPrint (mTouchLabel, sizeof (mTouchLabel), L"未检测到");
  }

  RefreshPickerBattery ();

  UnicodeSPrint (
    mUiState.TopLeft,
    sizeof (mUiState.TopLeft),
    L"TB710FU UEFI  ·  活动槽 %s  ·  触控 %s  ·  CDC %s",
    mSlotOk ? Tb710fuSlotName (mSlotInfo.ActiveSlot) : L"未知",
    mTouchLabel,
    (mSerial != NULL) ? L"就绪" : L"未启用"
    );
}

STATIC
TB710FU_MENU_ACTION
GetCardAction (
  IN UINT8  Page,
  IN UINTN  Index
  )
{
  STATIC CONST TB710FU_MENU_ACTION  Page0[6] = {
    ACTION_BOOT,
    ACTION_ANDROID,
    ACTION_FASTBOOT,
    ACTION_OPEN_TOOLS,
    ACTION_REBOOT,
    ACTION_SHUTDOWN
  };
  STATIC CONST TB710FU_MENU_ACTION  Page1[6] = {
    ACTION_FASTBOOTD,
    ACTION_EDL,
    ACTION_SLOT_INFO,
    ACTION_CDC,
    ACTION_SHUTDOWN,
    ACTION_BACK
  };

  if (Index >= 6U) {
    return ACTION_BOOT;
  }
  return (Page == 0) ? Page0[Index] : Page1[Index];
}

STATIC
VOID
BuildPageCards (
  VOID
  )
{
  BOOLEAN  SlotAIsAndroid = mAndroidHandoffReady;
  CONST TB710FU_BOOT_STATUS  *BootA = &mSlotInfo.Boot[TB710FU_SLOT_A];
  BOOLEAN  Hold = Tb710fuHoldForAndroid (BootA);

  if (mUiState.ActivePage == 0) {
    if (Hold && mTargetReady) {
      if (BootA->Unbootable) {
        UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"A 槽不可用 · 请检查");
      } else {
        UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"A 未确认 · 试启动计数 %u/7", BootA->Tries);
      }
    } else {
      UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"%s",
                     !mTargetReady ? L"不可用 · 请检查启动项" :
                     (mBootPath == TbMenuNormal ? L"就绪 · 默认启动" : L"就绪"));
    }
    mUiState.Cards[0].Title     = TB_TARGET_LABEL;
    mUiState.Cards[0].Subtitle  = mSubBuf[0];
    mUiState.Cards[0].Icon      = UI_ICON_UNIXNU;
    mUiState.Cards[0].IconColor = UI_COLOR_ACCENT_SOFT;
    mUiState.Cards[0].Tone      = !mTargetReady ? UI_STATUS_DIM : (Hold ? UI_STATUS_WARN : UI_STATUS_READY);
    mUiState.Cards[0].Available = mTargetReady;

    // 1: Android
    if (mAndroidHandoffReady) {
      UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"%s",
                     (Hold && !BootA->Unbootable) ? L"请先启动安卓确认 A 槽" : L"就绪 · 启动安卓");
    } else {
      UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"不可用 · 检查启动项");
    }
    mUiState.Cards[1].Title     = L"Android";
    mUiState.Cards[1].Subtitle  = mSubBuf[1];
    mUiState.Cards[1].Icon      = UI_ICON_ANDROID;
    mUiState.Cards[1].IconColor = UI_COLOR_OK;
    mUiState.Cards[1].Tone      = mAndroidHandoffReady ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[1].Available = mAndroidHandoffReady;

    // 2: Fastboot (Bootloader)
    UnicodeSPrint (mSubBuf[2], sizeof (mSubBuf[2]), L"%s", mSlotOk ? L"就绪 · 引导器模式" : L"不可用 · 无分区表");
    mUiState.Cards[2].Title     = L"Fastboot";
    mUiState.Cards[2].Subtitle  = mSubBuf[2];
    mUiState.Cards[2].Icon      = UI_ICON_FASTBOOT;
    mUiState.Cards[2].IconColor = UI_COLOR_INDIGO;
    mUiState.Cards[2].Tone      = mSlotOk ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[2].Available = mSlotOk;

    // 3: 高级工具（第二排顺序：高级菜单、重启、关机）
    UnicodeSPrint (mSubBuf[3], sizeof (mSubBuf[3]), L"EDL · Fastbootd · 信息 · 串口");
    mUiState.Cards[3].Title     = L"高级工具";
    mUiState.Cards[3].Subtitle  = mSubBuf[3];
    mUiState.Cards[3].Icon      = UI_ICON_TOOLS;
    mUiState.Cards[3].IconColor = UI_COLOR_CYAN;
    mUiState.Cards[3].Tone      = UI_STATUS_READY;
    mUiState.Cards[3].Available = TRUE;

    // 4: 重启
    UnicodeSPrint (mSubBuf[4], sizeof (mSubBuf[4]), L"就绪 · 热重启设备");
    mUiState.Cards[4].Title     = L"重启";
    mUiState.Cards[4].Subtitle  = mSubBuf[4];
    mUiState.Cards[4].Icon      = UI_ICON_REBOOT;
    mUiState.Cards[4].IconColor = UI_COLOR_CORAL;
    mUiState.Cards[4].Tone      = UI_STATUS_READY;
    mUiState.Cards[4].Available = TRUE;

    // 5: 关机（Recovery 已废止）
    UnicodeSPrint (mSubBuf[5], sizeof (mSubBuf[5]), L"%s", L"就绪 · 断电关机");
    mUiState.Cards[5].Title     = L"关机";
    mUiState.Cards[5].Subtitle  = mSubBuf[5];
    mUiState.Cards[5].Icon      = UI_ICON_SHUTDOWN;
    mUiState.Cards[5].IconColor = UI_COLOR_WARN;
    mUiState.Cards[5].Tone      = UI_STATUS_WARN;
    mUiState.Cards[5].Available = TRUE;
  } else {
    // Page 1: 高级工具与电源管理
    // 0: Fastbootd
    UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"%s",
                   SlotAIsAndroid ? L"就绪 · 用户模式" : L"不可用 · 检查启动项");
    mUiState.Cards[0].Title     = L"Fastbootd";
    mUiState.Cards[0].Subtitle  = mSubBuf[0];
    mUiState.Cards[0].Icon      = UI_ICON_FASTBOOTD;
    mUiState.Cards[0].IconColor = UI_COLOR_INDIGO;
    mUiState.Cards[0].Tone      = SlotAIsAndroid ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[0].Available = SlotAIsAndroid;

    // 1: EDL 9008
    UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"高通紧急下载模式");
    mUiState.Cards[1].Title     = L"EDL 9008";
    mUiState.Cards[1].Subtitle  = mSubBuf[1];
    mUiState.Cards[1].Icon      = UI_ICON_EDL;
    mUiState.Cards[1].IconColor = UI_COLOR_DANGER;
    mUiState.Cards[1].Tone      = UI_STATUS_WARN;
    mUiState.Cards[1].Available = TRUE;

    // 2: 系统与硬件信息
    UnicodeSPrint (mSubBuf[2], sizeof (mSubBuf[2]), L"电池 · 触控 · 面板");
    mUiState.Cards[2].Title     = L"系统信息";
    mUiState.Cards[2].Subtitle  = mSubBuf[2];
    mUiState.Cards[2].Icon      = UI_ICON_SYSINFO;
    mUiState.Cards[2].IconColor = UI_COLOR_CYAN;
    mUiState.Cards[2].Tone      = UI_STATUS_READY;
    mUiState.Cards[2].Available = TRUE;

    // 3: 串口诊断
    UnicodeSPrint (mSubBuf[3], sizeof (mSubBuf[3]), L"%s",
                   (mSerial != NULL) ? L"就绪 · 输出至 CDC-ACM" : L"未启用 · CDC 不可用");
    mUiState.Cards[3].Title     = L"串口诊断";
    mUiState.Cards[3].Subtitle  = mSubBuf[3];
    mUiState.Cards[3].Icon      = UI_ICON_SERIAL;
    mUiState.Cards[3].IconColor = UI_COLOR_OK;
    mUiState.Cards[3].Tone      = (mSerial != NULL) ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[3].Available = (mSerial != NULL);

    // 4: 关机
    UnicodeSPrint (mSubBuf[4], sizeof (mSubBuf[4]), L"安全断电关机");
    mUiState.Cards[4].Title     = L"关机";
    mUiState.Cards[4].Subtitle  = mSubBuf[4];
    mUiState.Cards[4].Icon      = UI_ICON_SHUTDOWN;
    mUiState.Cards[4].IconColor = UI_COLOR_DANGER;
    mUiState.Cards[4].Tone      = UI_STATUS_DANGER;
    mUiState.Cards[4].Available = TRUE;

    UnicodeSPrint (mSubBuf[5], sizeof (mSubBuf[5]), L"返回启动菜单");
    mUiState.Cards[5].Title     = L"返回";
    mUiState.Cards[5].Subtitle  = mSubBuf[5];
    mUiState.Cards[5].Icon      = UI_ICON_RESET_SLOT;
    mUiState.Cards[5].IconColor = UI_COLOR_WARN;
    mUiState.Cards[5].Tone      = UI_STATUS_READY;
    mUiState.Cards[5].Available = TRUE;
  }
}

STATIC
UINT32
TimeoutLeft (
  IN UINT32  ElapsedMs,
  IN UINT32  TimeoutMs
  )
{
  if (TimeoutMs == 0U) {
    return 0xFFFFFFFFU;
  }
  if (ElapsedMs >= TimeoutMs) {
    return 0U;
  }
  return (TimeoutMs - ElapsedMs + 999U) / 1000U;
}

STATIC
VOID
FullRedraw (
  IN UINT32  SecondsLeft
  )
{
  mUiState.SecondsLeft = SecondsLeft;
  UnicodeSPrint (mUiState.DefaultLabel, sizeof (mUiState.DefaultLabel), L"%s",
                 mBootPath == TbMenuChargeWindow ? L"关机充电" : TB_TARGET_LABEL);
  BuildPageCards ();
  UiRenderFull (&mSurface, &mUiState);
}

STATIC
VOID
ResetInputLatch (
  VOID
  )
{
  TB710FU_KEY_STATE  Keys;

  mTouchDownLatch = FALSE;
  ZeroMem (&Keys, sizeof (Keys));
  if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
    mLastEdges.Power      = Keys.Power;
    mLastEdges.VolumeUp   = Keys.VolumeUp;
    mLastEdges.VolumeDown = Keys.VolumeDown;
  }
}

STATIC
VOID
ShowToastAndWait (
  IN CONST CHAR16  *Text,
  IN UINT32        Color,
  IN UINTN         DelayMs
  )
{
  if (mSurface.Fb != NULL) {
    UiRenderToast (&mSurface, Text, Color);
  }
  gBS->Stall (DelayMs * 1000U);
  ResetInputLatch ();
}

//
// ------------------------- 输入采样 -------------------------
//
STATIC
BOOLEAN
PollEdges (
  OUT EDGES    *Now,
  OUT BOOLEAN  *TouchTap,
  OUT INT32    *TapX,
  OUT INT32    *TapY
  )
{
  TB710FU_KEY_STATE    Keys;
  TB710FU_TOUCH_STATE  Touch;
  BOOLEAN              KeysReady = FALSE;

  ZeroMem (Now, sizeof (*Now));
  *TouchTap = FALSE;
  *TapX     = 0;
  *TapY     = 0;

  if (mKeys != NULL) {
    if (!EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
      KeysReady       = TRUE;
      Now->Power      = Keys.Power;
      Now->VolumeUp   = Keys.VolumeUp;
      Now->VolumeDown = Keys.VolumeDown;
    }
  }

  if (mTouch != NULL) {
    if (!EFI_ERROR (mTouch->Poll (mTouch, &Touch))) {
      if (!mTouchReady) {
        mTouchReady = TRUE;
        UnicodeSPrint (
          mTouchLabel,
          sizeof (mTouchLabel),
          L"%s",
          (mTouch->FirmwareName != NULL) ? mTouch->FirmwareName : L"已就绪"
          );
        UnicodeSPrint (
          mUiState.TopLeft,
          sizeof (mUiState.TopLeft),
          L"TB710FU UEFI  ·  活动槽 %s  ·  触控 %s  ·  CDC %s",
          mSlotOk ? Tb710fuSlotName (mSlotInfo.ActiveSlot) : L"未知",
          mTouchLabel,
          (mSerial != NULL) ? L"就绪" : L"未启用"
          );
        UiRedrawTopBar (&mSurface, &mUiState);
      }

      if (Touch.Down) {
        mTouchDownX     = Touch.X;
        mTouchDownY     = Touch.Y;
        mTouchDownLatch = TRUE;
      } else if (mTouchDownLatch) {
        UINT32  MaxX = (Touch.MaxX != 0U) ? Touch.MaxX : mSurface.Width;
        UINT32  MaxY = (Touch.MaxY != 0U) ? Touch.MaxY : mSurface.Height;

        mTouchDownLatch = FALSE;
        *TouchTap       = TRUE;
        *TapX           = (INT32)(((UINT64)mTouchDownX * mSurface.Width) / MaxX);
        *TapY           = (INT32)(((UINT64)mTouchDownY * mSurface.Height) / MaxY);
      }
    }
  }
  return KeysReady;
}

STATIC
BOOLEAN
RisingEdge (
  IN BOOLEAN  Now,
  IN BOOLEAN  Before
  )
{
  return Now && !Before;
}

//
// ------------------------- 业务动作 -------------------------
//
STATIC
BOOLEAN
CheckAndroidSlotA (
  VOID
  )
{
  /* The ESP route needs both the ABL DTB and the stock ARM64 Image. */
  if (!mAndroidHandoffReady) {
    ShowToastAndWait (L"安卓不可用", UI_COLOR_DANGER, 2200);
    return FALSE;
  }
  return TRUE;
}

/** Fastbootd via misc BCB only: single-slot boot never touches GPT or bBootLunEn. */
STATIC
EFI_STATUS
BootToFastbootd (
  VOID
  )
{
  EFI_STATUS  Status;

  if (!CheckAndroidSlotA ()) {
    return EFI_NOT_FOUND;
  }
  Status = Tb710fuBootSlotWriteBcb ("boot-fastboot", NULL);
  if (EFI_ERROR (Status)) {
    CHAR16  Msg[80];
    UnicodeSPrint (Msg, sizeof (Msg), L"写入 misc BCB 失败 (%r)", Status);
    ShowToastAndWait (Msg, UI_COLOR_DANGER, 2200);
    return Status;
  }
  (VOID)MenuSetPmk8550RebootMode (0x00U);
  ShowToastAndWait (L"重启进入 Fastbootd（A 槽，不切槽）", UI_COLOR_OK, 1000);
  MenuPsciColdReset ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BootToBootloaderFastboot (
  VOID
  )
{
  EFI_STATUS  Status;
  BOOLEAN     SdamOk;

  Status = Tb710fuBootSlotWriteBcb ("bootonce-bootloader", NULL);
  SdamOk = MenuSetPmk8550RebootMode (0x02U);
  if (EFI_ERROR (Status) && !SdamOk) {
    CHAR16  Msg[80];
    UnicodeSPrint (Msg, sizeof (Msg), L"写入 misc BCB 失败 (%r)", Status);
    ShowToastAndWait (Msg, UI_COLOR_DANGER, 2200);
    return Status;
  }
  ShowToastAndWait (L"重启进入引导器 Fastboot", UI_COLOR_OK, 1000);
  MenuPsciColdReset ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
BootToEdl (
  VOID
  )
{
  UINT64  OldVal  = 0;
  UINT64  NewVal  = 0;
  UINT64  ReadFn  = 0xC2000501ULL;
  UINT64  WriteFn = 0xC2000502ULL;
  UINT32  Want;
  INT64   Rc;
  INT64   Wrc;
  INT64   Rrc;

  Rc = MenuSmc4 (ReadFn, 1ULL, 0x01FD9000ULL, 0, &OldVal);
  if (Rc != 0) {
    ReadFn  = 0x82000501ULL;
    WriteFn = 0x82000502ULL;
    Rc      = MenuSmc4 (ReadFn, 1ULL, 0x01FD9000ULL, 0, &OldVal);
  }
  if (Rc != 0) {
    ShowToastAndWait (L"SCM 拒绝 EDL 请求，留在菜单", UI_COLOR_DANGER, 2500);
    return EFI_DEVICE_ERROR;
  }

  Want = (UINT32)((OldVal & ~1ULL) | 1ULL);
  Wrc  = MenuSmc4 (WriteFn, 2ULL, 0x01FD9000ULL, (UINT64)Want, NULL);
  Rrc  = MenuSmc4 (ReadFn, 1ULL, 0x01FD9000ULL, 0, &NewVal);
  if ((Wrc != 0) || (Rrc != 0) || ((NewVal & 1ULL) == 0)) {
    ShowToastAndWait (L"SCM 拒绝 EDL 请求，留在菜单", UI_COLOR_DANGER, 2500);
    return EFI_DEVICE_ERROR;
  }

  ShowToastAndWait (L"EDL 已置位，正在进入 9008", UI_COLOR_OK, 800);
  (VOID)MenuSmc4 (0xC4000012ULL, 0x80000000ULL, 1ULL, 0, NULL);
  (VOID)MenuSmc4 (0xC4000012ULL, 0x80000001ULL, 1ULL, 0, NULL);
  MenuPsciColdReset ();
  return EFI_SUCCESS;
}

STATIC
VOID
ShowSystemInfoModal (
  VOID
  )
{
  TB710FU_UI_INFO_ROW            Rows[11];
  UINTN                          Count = 0;
  UINT8                          Other;
  UINT8                          BootLun = 0;
  TB710FU_UFS_BOOT_LUN_PROTOCOL  *BootLunProto;
  TB710FU_PANEL_POWER_INFO       Panel;
  EDGES                          Now;
  BOOLEAN                        TouchTap;
  INT32                          TapX;
  INT32                          TapY;

  RefreshHardwareStatus ();
  ZeroMem (Rows, sizeof (Rows));

  // 1. 机型与处理器
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"机型 / 芯片");
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"Lenovo TB710FU · SM8650Q-AB (6 核)");
  Rows[Count].ValueColor = UI_COLOR_TEXT;
  Count++;

  // 2. 活动槽位
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"当前活动槽");
  if (mSlotOk) {
    Other = (mSlotInfo.ActiveSlot == TB710FU_SLOT_A) ? TB710FU_SLOT_B :
            ((mSlotInfo.ActiveSlot == TB710FU_SLOT_B) ? TB710FU_SLOT_A : TB710FU_SLOT_UNKNOWN);
    if (!EFI_ERROR (gBS->LocateProtocol (&gTb710fuUfsBootLunProtocolGuid, NULL, (VOID **)&BootLunProto)) &&
        (BootLunProto != NULL))
    {
      (VOID)BootLunProto->GetBootLun (BootLunProto, &BootLun);
    }
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value),
                   L"槽位 %s（另一槽 %s · A/B 分区 %u · Boot LUN %u）",
                   Tb710fuSlotName (mSlotInfo.ActiveSlot),
                   Tb710fuSlotName (Other),
                   mSlotInfo.AbPartitionCount,
                   BootLun);
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    CHAR8  UfsDiag[48];
    UINTN  DiagSize = sizeof (UfsDiag);
    if ((gRT != NULL) &&
        !EFI_ERROR (gRT->GetVariable (L"Tb710fuDiagUfs", &gTb710fuPkgTokenSpaceGuid, NULL, &DiagSize, UfsDiag)))
    {
      UfsDiag[sizeof (UfsDiag) - 1] = '\0';
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未找到 A/B 分区表 (%a)", UfsDiag);
    } else {
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未找到 A/B 分区表");
    }
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // An already successful slot can retain any counter, including zero.
  {
    CHAR16  State[2][32];
    UINTN   Index;
    for (Index = 0; Index < 2; Index++) {
      CONST TB710FU_BOOT_STATUS  *Boot = &mSlotInfo.Boot[Index];
      if (Boot->Matches != 1) {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"未知");
      } else if (Boot->Unbootable) {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"不可启动");
      } else if (Boot->Successful) {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"已确认");
      } else {
        UnicodeSPrint (State[Index], sizeof (State[Index]), L"未确认 %u/7", Boot->Tries);
      }
    }
    UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"试启动计数");
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"A %s  ·  B %s", State[0], State[1]);
    Rows[Count].ValueColor = Tb710fuHoldForAndroid (&mSlotInfo.Boot[TB710FU_SLOT_A]) ? UI_COLOR_WARN : UI_COLOR_TEXT;
    Count++;
  }

  // 3. Android target
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"安卓启动");
  if (mAndroidHandoffReady) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"ESP · DTB 0x%lx",
                   TB_HANDOFF->Dtb);
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"安卓不可用");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // 4. 电池与电压
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"电池状态");
  if (mUiState.HasBattery) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%u%% · %u mV%s",
                   mUiState.BatteryPercent,
                   mUiState.BatteryMv,
                   mUiState.BatteryCharging ? L" · 充电中" : (mUiState.BatteryFull ? L" · 已充满" : L""));
    Rows[Count].ValueColor = (mUiState.BatteryPercent < 15U) ? UI_COLOR_DANGER : UI_COLOR_OK;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"不可用");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // 5. 触控状态
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"触控芯片");
  if (mTouch != NULL) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%s · %s",
                   (mTouch->ControllerName != NULL) ? mTouch->ControllerName : L"Novatek NT36532",
                   mTouchLabel);
    Rows[Count].ValueColor = mTouchReady ? UI_COLOR_OK : UI_COLOR_WARN;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未检测到控制器");
    Rows[Count].ValueColor = UI_COLOR_WARN;
  }
  Count++;

  // 6. 面板背光与偏压
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"显示 / 面板");
  if ((mPanelPower != NULL) && !EFI_ERROR (mPanelPower->GetInfo (mPanelPower, &Panel))) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value),
                   L"%ux%u · 背光 0x%02x · 偏压 %s",
                   mSurface.Width, mSurface.Height,
                   Panel.BacklightId,
                   Panel.BiasPresent ? L"在线" : L"未识别");
    Rows[Count].ValueColor = Panel.BacklightPresent ? UI_COLOR_OK : UI_COLOR_SUBTEXT;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%ux%u · GOP 已发布",
                   mSurface.Width, mSurface.Height);
    Rows[Count].ValueColor = UI_COLOR_SUBTEXT;
  }
  Count++;

  // 7. 物理按键
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"物理按键");
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%s",
                 (mKeys != NULL) ? L"SPMI 采样就绪" : L"不可用");
  Rows[Count].ValueColor = (mKeys != NULL) ? UI_COLOR_OK : UI_COLOR_WARN;
  Count++;

  // 8. USB CDC 串口
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"USB CDC 串口");
  if (mSerial != NULL) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"已注册 CDC-ACM (TB710FUUEFI001)");
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    CHAR8  CdcDiag[48];
    UINTN  DiagSize = sizeof (CdcDiag);
    if ((gRT != NULL) &&
        !EFI_ERROR (gRT->GetVariable (L"Tb710fuDiagCdc", &gTb710fuPkgTokenSpaceGuid, NULL, &DiagSize, CdcDiag)))
    {
      CdcDiag[sizeof (CdcDiag) - 1] = '\0';
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未启用 (%a)", CdcDiag);
    } else {
      UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未启用");
    }
    Rows[Count].ValueColor = UI_COLOR_MUTED;
  }
  Count++;

  // 9. 固件构建信息
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"固件构建");
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"TB710FU · %u GiB · Android + %s", (UINT32)TB710FU_RAM_GIB, TB_TARGET_LABEL);
  Rows[Count].ValueColor = UI_COLOR_SUBTEXT;
  Count++;

  // 10. ABL 现场诊断（Tb710fuHandoffDxe 写入 UEFI_Log 0x81CE4000）
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"ABL 交接现场");
  {
    CHAR8  Handoff[96];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Handoff) - 1; Idx++) {
      Handoff[Idx] = ((volatile CHAR8 *)0x81CE4000ULL)[Idx];
      if (Handoff[Idx] == '\0' || Handoff[Idx] == '\n') {
        break;
      }
    }
    Handoff[Idx] = '\0';
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"%a", Handoff);
    Rows[Count].ValueColor = (Handoff[0] == 'T') ? UI_COLOR_OK : UI_COLOR_WARN;
  }
  Count++;

  UiRenderInfoModal (&mSurface, L"系统与硬件信息", Rows, Count, L"按任意物理键或轻触屏幕任意位置返回");
  ResetInputLatch ();

  // 立即响应任意按键或触摸关闭弹窗
  while (TRUE) {
    PollEdges (&Now, &TouchTap, &TapX, &TapY);
    if (TouchTap ||
        RisingEdge (Now.Power, mLastEdges.Power) ||
        RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp) ||
        RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown))
    {
      mLastEdges = Now;
      break;
    }
    mLastEdges = Now;
    gBS->Stall (15000);
  }
  ResetInputLatch ();
}

//
// ------------------------- USB CDC 串口交互 -------------------------
//
STATIC
VOID
SerialPrint (
  IN CHAR8  *Text
  )
{
  UINTN       Size;
  EFI_STATUS  Status;

  if ((mSerial == NULL) || (Text == NULL)) {
    return;
  }
  Size = AsciiStrLen (Text);
  if (Size != 0) {
    Status = mSerial->Write (mSerial, &Size, Text);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_WARN, "Tb710fuMenu: CDC 写失败 (%r)\n", Status));
    }
  }
}

STATIC
VOID
PrintBootStatus (
  VOID
  )
{
  CHAR8  Line[96];
  UINTN  Index;

  for (Index = 0; Index < 2; Index++) {
    CONST TB710FU_BOOT_STATUS  *Boot = &mSlotInfo.Boot[Index];
    if (Boot->Matches == 1) {
      AsciiSPrint (Line, sizeof (Line), "boot_%c active=%u successful=%u unbootable=%u retry_raw=%u\r\n",
                   'a' + Index, Boot->Active, Boot->Successful, Boot->Unbootable, Boot->Tries);
    } else {
      AsciiSPrint (Line, sizeof (Line), "boot_%c unknown\r\n", 'a' + Index);
    }
    SerialPrint (Line);
  }
}

STATIC
VOID
DoCdcTest (
  VOID
  )
{
  EFI_STATUS                     Status;
  CHAR8                          Buffer[4096];
  UINTN                          Size;
  TB710FU_BATTERY_INFO           Battery;
  TB710FU_PANEL_POWER_INFO       Panel;
  TB710FU_UFS_BOOT_LUN_PROTOCOL  *BootLunProto;
  UINT8                          BootLun = 0;

  if (mSerial == NULL) {
    ShowToastAndWait (L"未找到串口协议（CDC 未启用）", UI_COLOR_WARN, 2000);
    return;
  }

  SerialPrint ("\r\n== TB710FU UEFI DIAG ==\r\n");
  if (mSlotOk) {
    if (!EFI_ERROR (gBS->LocateProtocol (&gTb710fuUfsBootLunProtocolGuid, NULL, (VOID **)&BootLunProto)) &&
        (BootLunProto != NULL))
    {
      (VOID)BootLunProto->GetBootLun (BootLunProto, &BootLun);
    }
    AsciiSPrint (
      Buffer, sizeof (Buffer),
      "slot active=%u count=%u ab_parts=%u boot_lun=%u android_slot=%u\r\n",
      mSlotInfo.ActiveSlot, mSlotInfo.SlotCount, mSlotInfo.AbPartitionCount,
      BootLun, mAndroidSlotOk ? mAndroidSlot : 0xFFU
      );
  } else {
    AsciiSPrint (Buffer, sizeof (Buffer), "slot unavailable\r\n");
  }
  SerialPrint (Buffer);
  PrintBootStatus ();

  if (!mSlotOk && (gRT != NULL)) {
    CHAR8  UfsDiag[64];
    UINTN  DiagSize = sizeof (UfsDiag);
    if (!EFI_ERROR (gRT->GetVariable (L"Tb710fuDiagUfs", &gTb710fuPkgTokenSpaceGuid, NULL, &DiagSize, UfsDiag))) {
      UfsDiag[sizeof (UfsDiag) - 1] = '\0';
      AsciiSPrint (Buffer, sizeof (Buffer), "ufs_diag: %a\r\n", UfsDiag);
      SerialPrint (Buffer);
    }
  }

  AsciiSPrint (Buffer, sizeof (Buffer), "touch: ready=%u\r\n", mTouchReady ? 1U : 0U);
  SerialPrint (Buffer);

  if (mPanelPower != NULL) {
    Size   = sizeof (Buffer);
    Status = mPanelPower->GetDiag (mPanelPower, Buffer, &Size);
    if (!EFI_ERROR (Status)) {
      SerialPrint (Buffer);
    } else {
      SerialPrint ("panel diag failed\r\n");
    }
    if (!EFI_ERROR (mPanelPower->GetInfo (mPanelPower, &Panel))) {
      AsciiSPrint (
        Buffer, sizeof (Buffer),
        "panel: backlight=%u id=0x%02x bias=%u voutp=0x%02x voutn=0x%02x\r\n",
        Panel.BacklightPresent, Panel.BacklightId,
        Panel.BiasPresent, Panel.BiasVoutP, Panel.BiasVoutN
        );
      SerialPrint (Buffer);
    }
  } else {
    SerialPrint ("panel power protocol not found\r\n");
  }

  if (mBattery != NULL) {
    ZeroMem (&Battery, sizeof (Battery));
    if (!EFI_ERROR (mBattery->GetInfo (mBattery, &Battery))) {
      AsciiSPrint (
        Buffer, sizeof (Buffer),
        "battery: %u mV %u%% estimated=%u state=%u adapter=%u\r\n",
        Battery.VoltageMv, Battery.Percent,
        Battery.Estimated, Battery.ChargeState, Battery.AdapterPresent
        );
      SerialPrint (Buffer);
    } else {
      SerialPrint ("battery: unavailable\r\n");
    }
    Size = sizeof (Buffer);
    if (!EFI_ERROR (mBattery->GetDiag (mBattery, Buffer, &Size))) {
      SerialPrint (Buffer);
    }
  }

  {
    CHAR8  Handoff[256];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Handoff) - 1; Idx++) {
      Handoff[Idx] = ((volatile CHAR8 *)0x81CE4000ULL)[Idx];
      if (Handoff[Idx] == 0 || Handoff[Idx] == '\n') {
        break;
      }
    }
    Handoff[Idx] = '\0';
    AsciiSPrint (Buffer, sizeof (Buffer), "abl_handoff: %a\r\n", Handoff);
    SerialPrint (Buffer);
  }
  {
    CHAR8  Android[256];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Android) - 1; Idx++) {
      Android[Idx] = ((volatile CHAR8 *)0x81CE4100ULL)[Idx];
      if (Android[Idx] == 0 || Android[Idx] == '\n') {
        break;
      }
    }
    Android[Idx] = '\0';
    AsciiSPrint (Buffer, sizeof (Buffer), "abl_android: %a\r\n", Android);
    SerialPrint (Buffer);
  }
  {
    CHAR8  Launcher[256];
    UINTN  Idx;
    for (Idx = 0; Idx < sizeof (Launcher) - 1; Idx++) {
      Launcher[Idx] = ((volatile CHAR8 *)0x81CE4300ULL)[Idx];
      if (Launcher[Idx] == 0 || Launcher[Idx] == '\n') {
        break;
      }
    }
    Launcher[Idx] = '\0';
    AsciiSPrint (Buffer, sizeof (Buffer), "launcher: %a\r\n", Launcher);
    SerialPrint (Buffer);
  }
  AsciiSPrint (Buffer, sizeof (Buffer),
    "android_req: magic=0x%lx entry=0x%lx dtb=0x%lx\r\n",
    TB_REQUEST->Magic,
    TB_REQUEST->Entry,
    TB_REQUEST->Dtb);
  SerialPrint (Buffer);
  SerialPrint ("== END DIAG ==\r\n");
  ShowToastAndWait (L"诊断结果已发送到串口", UI_COLOR_OK, 1600);
}

STATIC
EFI_STATUS
BootDefaultSystem (VOID)
{
  EFI_STATUS Status;
  CHAR16 Message[96];
  CHAR8 Log[128];

  SerialPrint ("booting " TB_TARGET_NAME "...\r\n");
  Status = Tb710fuStartTarget (mBootVolume);
  AsciiSPrint (Log, sizeof (Log), TB_TARGET_NAME " returned %r; staying in menu\r\n", Status);
  SerialPrint (Log);
  UnicodeSPrint (Message, sizeof (Message), L"%s 启动失败 · %r", TB_TARGET_LABEL, Status);
  ShowToastAndWait (Message, UI_COLOR_DANGER, 2400);
  return Status;
}

STATIC
BOOLEAN
StockAndroidImage (
  CONST UINT32 *Head,
  UINTN        Bytes
  )
{
  // Raw ARM64 Image from the same Android build as the vendor DTB/initrd.
  // Match the upstream image or the 12 GiB ZUXOS 470 backup. Never treat
  // an Android boot container or a truncated file as an executable image.
  if ((Bytes < 0x40) || (Head[0x38 / 4] != 0x644D5241U)) {
    return FALSE;
  }
  return ((Bytes == 0x21FBA00U) && (Head[1] == 0x146FA8CAU)) ||
         ((Bytes == 0x21C9A00U) && (Head[1] == 0x146F28BBU));
}

STATIC
EFI_STATUS
LoadEspAndroidImage (
  OUT UINT64 *Entry
  )
{
  EFI_FILE_PROTOCOL *File;
  UINT64 Bytes;
  UINTN Size;
  EFI_STATUS Status;
  EFI_PHYSICAL_ADDRESS Base = TB_ANDROID_LOAD_ADDR;
  CONST UINT32 *Head = (CONST UINT32 *)(UINTN)TB_ANDROID_LOAD_ADDR;

  Status = Tb710fuOpenPayload (mBootVolume, TB_ANDROID_PATH, &File, &Bytes);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if ((Bytes < 0x40) || (Bytes > TB_ANDROID_LOAD_MAX)) {
    File->Close (File);
    return EFI_BAD_BUFFER_SIZE;
  }
  // RAM_Low0 is conventional memory. A failed macOS/GRUB attempt may
  // have allocated pages here. Reserve the handoff range before copying.
  Status = gBS->AllocatePages (AllocateAddress, EfiLoaderData, EFI_SIZE_TO_PAGES (TB_ANDROID_LOAD_MAX), &Base);
  if (EFI_ERROR (Status)) {
    File->Close (File);
    return Status;
  }
  Size = (UINTN)Bytes;
  Status = File->Read (File, &Size, (VOID *)(UINTN)TB_ANDROID_LOAD_ADDR);
  File->Close (File);
  if (EFI_ERROR (Status) || (Size != Bytes) || !StockAndroidImage (Head, Size)) {
    gBS->FreePages (Base, EFI_SIZE_TO_PAGES (TB_ANDROID_LOAD_MAX));
    return EFI_LOAD_ERROR;
  }
  *Entry = TB_ANDROID_LOAD_ADDR + 4;
  return EFI_SUCCESS;
}

/** Request direct Android handoff from the first-stage MenuLauncher in boot_a.
  MENU.EFI runs from ESP-allocated memory; the actual MMU/cache teardown and
  branch into the stock Android kernel must execute from boot_a's identity-mapped
  FD (same environment as the proven in-FD menu). Publish the request and return.
**/
STATIC
EFI_STATUS
BootAndroidHandoff (
  VOID
  )
{
  UINT64  Entry = 0;
  UINT64  Dtb = TB_HANDOFF->Dtb;

  if (!TbAndroidRangesValid (Dtb, TB_HANDOFF->DtbBytes, TB_HANDOFF->InitrdStart, TB_HANDOFF->InitrdEnd)) {
    ShowToastAndWait (L"安卓不可用", UI_COLOR_DANGER, 2500);
    return EFI_NOT_FOUND;
  }
  if (EFI_ERROR (LoadEspAndroidImage (&Entry))) {
    ShowToastAndWait (L"安卓不可用", UI_COLOR_DANGER, 2500);
    return EFI_NOT_FOUND;
  }

  {
    CHAR8  Msg[192];

    AsciiSPrint (Msg, sizeof (Msg),
      "ANDROID: ENTRY=0x%lx DTB=0x%lx BASE=0x%lx INITRD=0x%lx\r\n",
      Entry, Dtb, (UINT64)TB_ANDROID_LOAD_ADDR, TB_HANDOFF->InitrdStart);
    SerialPrint (Msg);
  }
  TB_REQUEST->Entry = Entry;
  TB_REQUEST->Dtb   = Dtb;
  TB_REQUEST->Base  = TB_ANDROID_LOAD_ADDR;
  MemoryFence ();
  TB_REQUEST->Magic = TB_ANDROID_REQ_MAGIC;
  mAndroidHandoffRequested = TRUE;
  CleanupGraphics ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ExecuteAction (
  IN TB710FU_MENU_ACTION  Action
  )
{
  switch (Action) {
    case ACTION_BOOT:
      return BootDefaultSystem ();
    case ACTION_ANDROID:
      return BootAndroidHandoff ();
    case ACTION_FASTBOOTD:
      return BootToFastbootd ();
    case ACTION_FASTBOOT:
      return BootToBootloaderFastboot ();
    case ACTION_EDL:
      return BootToEdl ();
    case ACTION_SLOT_INFO:
      ShowSystemInfoModal ();
      return EFI_SUCCESS;
    case ACTION_BACK:
      mUiState.ActivePage = 0;
      mUiState.SelectedIndex = 0;
      return EFI_SUCCESS;
    case ACTION_CDC:
      DoCdcTest ();
      return EFI_SUCCESS;
    case ACTION_REBOOT:
      MenuPsciColdReset ();
      return EFI_SUCCESS;
    case ACTION_SHUTDOWN:
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      (VOID)MenuSmc4 (0x84000008ULL, 0, 0, 0, NULL);
      return EFI_SUCCESS;
    default:
      return EFI_UNSUPPORTED;
  }
}

STATIC
BOOLEAN
SerialDispatch (
  IN CONST CHAR8  *Command
  )
{
  if ((AsciiStrCmp (Command, "help") == 0) || (AsciiStrCmp (Command, "?") == 0)) {
    SerialPrint ("commands: boot | " TB_TARGET_NAME " | android | fastbootd | fastboot | edl | diag | slot | reboot | shutdown | help\r\n");
    return FALSE;
  } else if ((AsciiStrCmp (Command, "boot") == 0) ||
#if TB710FU_MACOS
             (AsciiStrCmp (Command, "xnu") == 0) ||
#endif
             (AsciiStrCmp (Command, TB_TARGET_NAME) == 0)) {
    mSerialRequestedBoot = TRUE;
    return FALSE;
  } else if (AsciiStrCmp (Command, "android") == 0) {
    SerialPrint ("handoff to stock Android...\r\n");
    mSerialRequestedAndroid = TRUE;
    return FALSE;
  } else if (AsciiStrCmp (Command, "fastbootd") == 0) {
    SerialPrint ("writing boot-fastboot BCB (no slot switch)...\r\n");
    (VOID)BootToFastbootd ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "fastboot") == 0) || (AsciiStrCmp (Command, "bootloader") == 0)) {
    SerialPrint ("entering fastboot...\r\n");
    (VOID)BootToBootloaderFastboot ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "edl") == 0) || (AsciiStrCmp (Command, "9008") == 0)) {
    SerialPrint ("entering EDL...\r\n");
    (VOID)BootToEdl ();
    return TRUE;
  } else if (AsciiStrCmp (Command, "diag") == 0) {
    DoCdcTest ();
    return TRUE;
  } else if (AsciiStrCmp (Command, "slot") == 0) {
    CHAR8  Buf[96];
    if (mSlotOk) {
      AsciiSPrint (Buf, sizeof (Buf), "slot active=%u ab_parts=%u android=%u\r\n",
                   mSlotInfo.ActiveSlot, mSlotInfo.AbPartitionCount,
                   mAndroidSlotOk ? mAndroidSlot : 0xFFU);
    } else {
      AsciiSPrint (Buf, sizeof (Buf), "slot unavailable\r\n");
    }
    SerialPrint (Buf);
    PrintBootStatus ();
    ShowSystemInfoModal ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "reboot") == 0) || (AsciiStrCmp (Command, "reset") == 0)) {
    SerialPrint ("rebooting...\r\n");
    MenuPsciColdReset ();
    return TRUE;
  } else if ((AsciiStrCmp (Command, "shutdown") == 0) || (AsciiStrCmp (Command, "poweroff") == 0)) {
    SerialPrint ("shutting down...\r\n");
    (VOID)ExecuteAction (ACTION_SHUTDOWN);
    return TRUE;
  } else if (Command[0] != '\0') {
    SerialPrint ("unknown command; type help\r\n");
  }
  return FALSE;
}

STATIC
VOID
SerialPoll (
  OUT BOOLEAN  *HandledCommand OPTIONAL,
  OUT BOOLEAN  *NeedRedraw OPTIONAL
  )
{
  UINT8  Ch;
  UINTN  Size;

  if (HandledCommand != NULL) {
    *HandledCommand = FALSE;
  }
  if (NeedRedraw != NULL) {
    *NeedRedraw = FALSE;
  }

  if ((mSerial == NULL) || mSerialPolling) {
    return;
  }
  mSerialPolling = TRUE;

  for (;;) {
    Size = 1;
    if (EFI_ERROR (mSerial->Read (mSerial, &Size, &Ch)) || (Size == 0)) {
      break;
    }
    if ((Ch == '\r') || (Ch == '\n')) {
      if (mSerialLineLen > 0) {
        BOOLEAN  Drew;
        mSerialLine[mSerialLineLen] = '\0';
        Drew                        = SerialDispatch ((CHAR8 *)mSerialLine);
        mSerialLineLen              = 0;
        if (HandledCommand != NULL) {
          *HandledCommand = TRUE;
        }
        if (Drew && (NeedRedraw != NULL)) {
          *NeedRedraw = TRUE;
        }
      }
    } else if ((Ch == 0x08) || (Ch == 0x7F)) {
      if (mSerialLineLen > 0) {
        mSerialLineLen--;
      }
    } else if ((Ch >= 0x20) && (Ch < 0x7F) && (mSerialLineLen + 1 < sizeof (mSerialLine))) {
      mSerialLine[mSerialLineLen++] = Ch;
    }
  }

  mSerialPolling = FALSE;
}

STATIC
VOID
UpdateSelectionVisual (
  IN UINTN  Prev,
  IN UINTN  Next
  )
{
  if (Prev == Next) {
    return;
  }
  mUiState.SelectedIndex = Next;
  if (Prev < 6U) {
    UiRedrawCard (&mSurface, &mUiState, Prev);
  } else {
    UiRedrawTabs (&mSurface, &mUiState);
  }
  if (Next < 6U) {
    UiRedrawCard (&mSurface, &mUiState, Next);
  } else {
    UiRedrawTabs (&mSurface, &mUiState);
  }
}

//
// ------------------------- 主入口 -------------------------
//
#define TB_CHARGER_MODE_ADDR  0x81CE4500ULL
#define TB_CHARGER_MODE_MAGIC 0x4745524843415247ULL  /* "CHARGERG" */

/* XBL/ABL draws a battery+bolt charging splash before UEFI starts. It cannot
 * be disabled from UEFI, but writing the physical GOP framebuffer several
 * times before enabling SY7758 backlight guarantees the splash never shows
 * through when the panel wakes from blank. */
STATIC
VOID
ChargerFlushFrame (
  IN UINT32  Percent,
  IN BOOLEAN Charging,
  IN UINT32  PowerMw,
  IN UINT32  PhaseMs
  )
{
  UINTN  Pass;

  for (Pass = 0; Pass < 3U; Pass++) {
    UiRenderCharger (&mSurface, Percent, Charging, TRUE, PowerMw, FALSE, PhaseMs);
    MemoryFence ();
    gBS->Stall (20000);
  }
}

STATIC
VOID
ChargerFlushBlack (
  VOID
  )
{
  UINTN  Bytes = (UINTN)mSurface.Stride * (UINTN)mSurface.Height * sizeof (UINT32);
  UINTN  Pass;

  for (Pass = 0; Pass < 3U; Pass++) {
    ZeroMem (mSurface.Fb, Bytes);
    MemoryFence ();
    gBS->Stall (20000);
  }
}

/* Voltage -> rough percent curve, identical to Tb710fuBatteryDxe mCurve.
 * Used only as a RELATIVE delta on top of the ESP true-capacity baseline. */
STATIC
UINT32
ChgVoltageToPercent (
  IN UINT32  Mv
  )
{
  STATIC CONST UINT16  V[12] = { 4350, 4200, 4100, 4000, 3900, 3800, 3750, 3700, 3650, 3600, 3500, 3400 };
  STATIC CONST UINT8   P[12] = { 100,  95,   88,   78,   65,   50,   40,   30,   20,   12,   5,    0 };
  UINTN  I;

  if (Mv >= V[0]) {
    return 100U;
  }
  for (I = 0; I < 11U; I++) {
    if ((Mv <= V[I]) && (Mv >= V[I + 1])) {
      UINT32  Span = V[I] - V[I + 1];
      UINT32  Pos  = Mv - V[I + 1];
      return (UINT32)P[I + 1] + (Pos * (UINT32)(P[I] - P[I + 1])) / Span;
    }
  }
  return 0U;
}

/** Read QBG true capacity baseline written by Arch to ESP:
 *  \EFI\TB710FU\battery.cap = "<capacity> <voltage_mv>\n"
 * UEFI has no ADSP/battmgr link, so voltage-only estimation reads ~90% when
 * true capacity is ~72%; the baseline anchors DisplayPct and the voltage
 * curve provides only the charging delta. */
STATIC
BOOLEAN
ChgReadEspBatteryBaseline (
  OUT UINT32  *BasePct,
  OUT UINT32  *BaseMv
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                      *Handles = NULL;
  UINTN                            Count = 0;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  EFI_FILE_PROTOCOL               *File;
  CHAR16                           Path[] = L"\\EFI\\TB710FU\\battery.cap";
  CHAR8                            Buf[64];
  UINT64                           Size = sizeof (Buf) - 1U;
  UINT32                           Cap = 0;
  UINT32                           Mv = 0;
  UINTN                            Pos = 0;

  Status = gBS->LocateHandleBuffer (ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Count == 0U)) {
    return FALSE;
  }
  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index],
                   &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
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
    Size = sizeof (Buf) - 1U;
    Status = File->Read (File, &Size, Buf);
    File->Close (File);
    Root->Close (Root);
    if (EFI_ERROR (Status) || (Size == 0U)) {
      return FALSE;
    }
    Buf[Size] = '\0';
    while ((Pos < (UINTN)Size) && (Buf[Pos] >= '0') && (Buf[Pos] <= '9')) {
      Cap = Cap * 10U + (UINT32)(Buf[Pos] - '0');
      Pos++;
    }
    while ((Pos < (UINTN)Size) && ((Buf[Pos] < '0') || (Buf[Pos] > '9'))) {
      Pos++;
    }
    while ((Pos < (UINTN)Size) && (Buf[Pos] >= '0') && (Buf[Pos] <= '9')) {
      Mv = Mv * 10U + (UINT32)(Buf[Pos] - '0');
      Pos++;
    }
    if ((Cap <= 100U) && (Mv >= 2500U) && (Mv <= 5200U)) {
      *BasePct = Cap;
      *BaseMv  = Mv;
      return TRUE;
    }
    return FALSE;
  }
  return FALSE;
}

STATIC
UINT32
ChgBaselinePct (
  IN UINT32  BasePct,
  IN UINT32  BaseMv,
  IN UINT32  CurMv
  )
{
  INT32  Pct = (INT32)BasePct +
               (INT32)ChgVoltageToPercent (CurMv) -
               (INT32)ChgVoltageToPercent (BaseMv);

  if (Pct < 0) {
    return 0U;
  }
  return (Pct > 100) ? 100U : (UINT32)Pct;
}

// Emit only a fixed failure category. Never log bootargs or bootconfig.
STATIC
TB_BOOT_INTENT
MenuAblBootIntent (OUT CONST CHAR8 **Failure)
{
  VOID           *Dtb = (VOID *)(UINTN)TB_HANDOFF->Dtb;
  UINT8          *Initrd = (UINT8 *)(UINTN)TB_HANDOFF->InitrdStart;
  INT32          Chosen;
  INT32          Length = 0;
  UINTN          Bytes;
  CONST CHAR8    *Args;
  TB_BOOT_INTENT Config;
  TB_BOOT_INTENT Result;

  if (!TbAndroidRangesValid (TB_HANDOFF->Dtb, TB_HANDOFF->DtbBytes,
                             TB_HANDOFF->InitrdStart, TB_HANDOFF->InitrdEnd)) {
    *Failure = (Dtb == NULL) ? "handoff" : "ranges";
    return TbBootInvalid;
  }
  if (CalculateCrc32 (Dtb, (UINTN)TB_HANDOFF->DtbBytes) != TB_HANDOFF->DtbCrc) {
    *Failure = "dtb_crc";
    return TbBootInvalid;
  }
  if ((FdtCheckHeader (Dtb) != 0) || (FdtTotalSize (Dtb) != TB_HANDOFF->DtbBytes)) {
    *Failure = "fdt";
    return TbBootInvalid;
  }
  Chosen = FdtPathOffset (Dtb, "/chosen");
  if (Chosen < 0) {
    *Failure = "chosen";
    return TbBootInvalid;
  }
  Bytes = (UINTN)(TB_HANDOFF->InitrdEnd - TB_HANDOFF->InitrdStart);
  if (CalculateCrc32 (Initrd, Bytes) != TB_HANDOFF->InitrdCrc) {
    *Failure = "initrd_crc";
    return TbBootInvalid;
  }
  Args = FdtGetProp (Dtb, Chosen, "bootargs", &Length);
  if (((Args == NULL) && (Length != -1)) || ((Args != NULL) && (Length <= 0))) {
    *Failure = "property";
    return TbBootInvalid;
  }
  Config = TbInitrdIntent (Initrd, Bytes);
  if (Config == TbBootInvalid) {
    *Failure = "bootconfig";
    return TbBootInvalid;
  }
  Result = TbAblIntent (Args, (Args == NULL) ? 0 : (UINTN)Length, Config);
  *Failure = (Result == TbBootInvalid) ? "bootargs" : "none";
  return Result;
}

// The installed battery DXE deliberately caches USB input power for the
// top bar. Only a fresh USB_SNS_V_16 measurement can arm off-mode charging.
// Request fresh results on the same physical channel as the DXE.
STATIC
UINT32
MenuUsbMv (VOID)
{
  EFI_STATUS Status;
  UINT16     Raw;
  CHAR8      Line[48];

  Status = Tb710fuPmicInitialize ();
  if (!EFI_ERROR (Status)) {
    Status = Adc5ReadChannel (ADC5_USB_SNS_V_16, TRUE, &Raw);
  }
  if (EFI_ERROR (Status) || (Raw > 0x70E4U)) {
    AsciiSPrint (Line, sizeof (Line), "ENTRY: VBUS ADC error=%u\r\n",
                 (UINT32)(EFI_ERROR (Status) ? Status : EFI_COMPROMISED_DATA));
    SerialPrint (Line);
    return MAX_UINT32;
  }
  return AdcCodeToMicrovolts (Raw) * 16U / 1000U;
}

STATIC
VOID
PrintEntry (
  IN BOOLEAN        Pon,
  IN TB_BOOT_INTENT Intent,
  IN UINT32         UsbMv,
  IN UINT32         TimeoutMs,
  IN CONST CHAR8    *Failure
  )
{
  CHAR8 Line[144];
  AsciiSPrint (Line, sizeof (Line),
               "ENTRY: pon=%u abl=%u usb_mv=%u valid=%u path=%u timeout_ms=%u fail=%a\r\n",
               Pon, (UINT32)Intent, UsbMv == MAX_UINT32 ? 0U : UsbMv,
               UsbMv != MAX_UINT32, (UINT32)mBootPath, TimeoutMs, Failure);
  SerialPrint (Line);
}

/** Off-mode charging UI. Volume keys or a long power press return
    directly to the picker. Short power toggles the backlight. */
STATIC
EFI_STATUS
RunUefiChargerUi (
  VOID
  )
{
  #define CHG_FRAME_MS      50U
  #define CHG_POLL_MS       3000U
  #define CHG_TIMEOUT_MS    15000U
  #define CHG_LONG_MS       2000U
  #define CHG_UNPLUG_MS     4000U
  #define CHG_BL_LEVEL      1400U
  #define CHG_BL_DIM        1U     /* keep DSI unblank: backlight 1/4080 is visually off,
                                    * avoiding XBL splash reload on panel wake */

  UINT32  NowMs = 0;
  UINT32  LastPollMs = 0;
  UINT32  ScreenOnMs = 0;
  UINT32  DisplayPct = 0xFFFFFFFFU;
  UINT32  PowerMw = 0;
  UINT32  LastWattStep = 0xFFFFFFFFU;
  BOOLEAN LastCharging = FALSE;
  BOOLEAN ScreenOn = TRUE;
  BOOLEAN LastPower = FALSE;
  BOOLEAN ArmLongPress = FALSE;
  UINT32  PowerHeldMs = 0;
  UINT32  UnplugMs = 0;
  BOOLEAN Dirty = TRUE;
  UINT32  BasePct = 0;
  UINT32  BaseMv = 0;
  BOOLEAN HasBase;

  SerialPrint ("CHARGER: UEFI off-mode charging UI active\r\n");
  HasBase = ChgReadEspBatteryBaseline (&BasePct, &BaseMv);
  if (HasBase) {
    CHAR8  Msg[96];
    AsciiSPrint (Msg, sizeof (Msg),
      "CHARGER: ESP battery baseline %d%% @ %dmV\r\n", (INT32)BasePct, (INT32)BaseMv);
    SerialPrint (Msg);
  }
  RefreshBatteryState ();
  DisplayPct = HasBase
    ? ChgBaselinePct (BasePct, BaseMv, mUiState.BatteryMv)
    : mUiState.BatteryPercent;
  PowerMw = mUiState.BatteryPowerMw;
  LastWattStep = PowerMw / 100U;
  /* Use real USB input power as the charging gate: ReadChargeState()'s
   * CHGR_STATUS bitfield does not reliably report Charging on this PMIC,
   * so the bolt icon was never drawn. */
  LastCharging = mUiState.BatteryCharging || mUiState.BatteryFull || (PowerMw >= 100U);
  ChargerFlushFrame (DisplayPct, LastCharging, PowerMw, 0);
  gBS->Stall (60000);
  if (mPanelPower != NULL) {
    mPanelPower->SetBrightness (mPanelPower, CHG_BL_LEVEL);
  }
  gBS->Stall (30000);
  ChargerFlushFrame (DisplayPct, LastCharging, PowerMw, 0);

  while (TRUE) {
    TB710FU_KEY_STATE  Keys;
    BOOLEAN            Power = FALSE;
    BOOLEAN            Charging;

    gBS->Stall (CHG_FRAME_MS * 1000U);
    NowMs += CHG_FRAME_MS;

    if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
      if (Keys.VolumeUp || Keys.VolumeDown) {
        ((UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] = 0;
        return EFI_SUCCESS;
      }
      Power = Keys.Power;
    }
    Charging = LastCharging;

    /* 1s battery poll + hysteresis: ignore 77<->78 jitter (require +2/-3) */
    if (NowMs - LastPollMs >= CHG_POLL_MS) {
      UINT32  RawPct;
      LastPollMs = NowMs;
      RefreshBatteryState ();
      RawPct = HasBase
        ? ChgBaselinePct (BasePct, BaseMv, mUiState.BatteryMv)
        : mUiState.BatteryPercent;
      if (mUiState.HasBattery) {
        if ((DisplayPct == 0xFFFFFFFFU) ||
            (RawPct >= DisplayPct + 2U) ||
            (RawPct + 3U <= DisplayPct))
        {
          DisplayPct = RawPct;
          Dirty = TRUE;
        }
      }
      Charging = mUiState.BatteryCharging || mUiState.BatteryFull || (PowerMw >= 100U);
      if (Charging != LastCharging) {
        LastCharging = Charging;
        Dirty = TRUE;
      }
      {
        UINT32  NewPwr = mUiState.BatteryPowerMw;
        INT32   Diff;
        if (NewPwr < 100U) {
          /* Ignore transient zero/unreadable samples; hold last valid power */
          NewPwr = PowerMw;
        }
        Diff = (NewPwr > PowerMw) ? (INT32)(NewPwr - PowerMw) : -(INT32)(PowerMw - NewPwr);
        if ((Diff >= 300) || (Diff <= -300) || ((NewPwr == 0U) != (PowerMw == 0U))) {
          CHAR8  PwrMsg[96];
          PowerMw = NewPwr;
          LastWattStep = NewPwr / 100U;
          Dirty = TRUE;
          AsciiSPrint (PwrMsg, sizeof (PwrMsg),
            "CHARGER: pct=%d power=%umW\r\n", (INT32)DisplayPct, PowerMw);
          SerialPrint (PwrMsg);
        }
      }

      if (mUiState.HasBattery && (PowerMw < 100U) &&
          !mUiState.BatteryCharging && !mUiState.BatteryFull) {
        UnplugMs += CHG_POLL_MS;
        if (UnplugMs >= CHG_UNPLUG_MS) {
          SerialPrint ("CHARGER: unplugged -> shutdown\r\n");
          ChargerFlushBlack ();
          gBS->Stall (60000);
          if (mPanelPower != NULL) {
            mPanelPower->SetBrightness (mPanelPower, 0);
          }
          gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
          (VOID)MenuSmc4 (0x84000008ULL, 0, 0, 0, NULL);
          while (TRUE) {
            gBS->Stall (100000);
          }
        }
      } else {
        UnplugMs = 0;
      }
      /* Re-evaluate charging gate after the power reading update */
      Charging = mUiState.BatteryCharging || mUiState.BatteryFull || (PowerMw >= 100U);
      if (Charging != LastCharging) {
        LastCharging = Charging;
        Dirty = TRUE;
      }
    }

    /* 15s auto screen-off like Linux (full battery also sleeps promptly) */
    if (ScreenOn && !Power && ((NowMs - ScreenOnMs >= CHG_TIMEOUT_MS) ||
                     (mUiState.BatteryFull && (NowMs - ScreenOnMs > 5000U))))
    {
      ScreenOn = FALSE;
      /* Blit the black screen BEFORE turning backlight off (no stale icon) */
      ChargerFlushBlack ();
      gBS->Stall (60000);
      if (mPanelPower != NULL) {
        mPanelPower->SetBrightness (mPanelPower, CHG_BL_DIM);
      }
      Dirty = TRUE;
    }

    if (Power && !LastPower) {
      // A single continuous hold must also work from the dimmed screen.
      ArmLongPress = ScreenOn;
      if (!ScreenOn) {
        ScreenOn = TRUE;
        ScreenOnMs = NowMs;
        ChargerFlushFrame (DisplayPct, Charging, PowerMw, NowMs);
        gBS->Stall (60000);
        if (mPanelPower != NULL) {
          mPanelPower->SetBrightness (mPanelPower, CHG_BL_LEVEL);
        }
        gBS->Stall (30000);
        ChargerFlushFrame (DisplayPct, Charging, PowerMw, NowMs);
        Dirty = FALSE;
      }
    }
    if (Power) {
      if (ScreenOn) {
        PowerHeldMs += CHG_FRAME_MS;
        if (PowerHeldMs >= CHG_LONG_MS) {
          ((UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] = 0;
          SerialPrint ("CHARGER: long power -> menu\r\n");
          return EFI_SUCCESS;
        }
      }
    } else {
      if (LastPower && (PowerHeldMs >= 150U) && (PowerHeldMs < CHG_LONG_MS) && ArmLongPress) {
        ScreenOn = FALSE;
        ScreenOnMs = NowMs;
        ChargerFlushBlack ();
        gBS->Stall (60000);
        if (mPanelPower != NULL) {
          mPanelPower->SetBrightness (mPanelPower, CHG_BL_DIM);
        }
        Dirty = TRUE;
      }
      PowerHeldMs = 0;
      ArmLongPress = FALSE;
    }
    LastPower = Power;

    if (ScreenOn) {
      if (Dirty) {
        UiRenderCharger (&mSurface, DisplayPct, Charging, TRUE, PowerMw, FALSE, NowMs);
        Dirty = FALSE;
      } else if (Charging) {
        /* 50ms gloss sweep animation, bounding-box only */
        UiRenderCharger (&mSurface, DisplayPct, Charging, TRUE, PowerMw, TRUE, NowMs);
      }
    }
  }
}

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS           Status;
  UINT32               ElapsedMs;
  UINT64               ChargeStart = 0;
  UINT32               RetryUsbAt = 1500U;
  UINT32               TimeoutMs;
  UINT32               LastSeconds;
  UINT32               BatteryTickMs;
  BOOLEAN              TouchTap;
  INT32                TapX;
  INT32                TapY;
  EDGES                Now;
  BOOLEAN              PendingConfirm;
  BOOLEAN              ChargerPon;
  BOOLEAN              RepeatedEntry = FALSE;
  BOOLEAN              Dimmed = FALSE;
  BOOLEAN              SwallowTouch = FALSE;
  TB_BOOT_INTENT       Intent = TbBootUnspecified;
  CONST CHAR8          *AblFailure = "none";
  UINT32               UsbMv = MAX_UINT32;
  TB710FU_MENU_ACTION  PendingAction;
  BOOLEAN              YesSelected;
  BOOLEAN              DangerConfirm;
  CHAR16               ConfirmTitle[48];
  CHAR16               ConfirmQuestion[128];
  CHAR16               ConfirmDetail[128];

  // A copied MENU.EFI for another RAM size or OS must not start a payload.
  if (TB_HANDOFF->Profile != TB_MENU_PROFILE) {
    return EFI_INCOMPATIBLE_VERSION;
  }
  gBS->LocateProtocol (&gEfiSerialIoProtocolGuid, NULL, (VOID **)&mSerial);
  if (mSerial != NULL) {
    SerialPrint ("\r\n== TB710FU ESP " TB_TARGET_NAME " " TB_RAM_LABEL " GiB (type help) ==\r\n");
  }

  ChargerPon = ((volatile UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] == TB_CHARGER_MODE_MAGIC;
  Status = InitGraphics ();
  if (EFI_ERROR (Status)) {
    // Do not hand an uncertain charge boot to an OS or the Linux fallback.
    if (ChargerPon) {
      return EFI_ABORTED;
    }
    return Tb710fuStartTarget (Tb710fuBootVolume ());
  }

  gBS->LocateProtocol (&gTb710fuKeyProtocolGuid, NULL, (VOID **)&mKeys);
  gBS->LocateProtocol (&gTb710fuTouchProtocolGuid, NULL, (VOID **)&mTouch);
  gBS->LocateProtocol (&gTb710fuBatteryProtocolGuid, NULL, (VOID **)&mBattery);
  gBS->LocateProtocol (&gTb710fuPanelPowerProtocolGuid, NULL, (VOID **)&mPanelPower);

  if (ChargerPon) {
    ((volatile UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] = 0;
    Intent = MenuAblBootIntent (&AblFailure);
    if (TbChargeCandidate (Intent)) {
      UsbMv = MenuUsbMv ();
    }
  }
  mBootPath = TbMenuPath (ChargerPon, Intent, UsbMv);

  ZeroMem (&mUiState, sizeof (mUiState));
  mBootVolume    = Tb710fuBootVolume ();
  mTargetTimeout = (INTN)PcdGet16 (PcdMenuTimeoutSeconds);
  RefreshHardwareStatus ();

  {
    TB710FU_KEY_STATE  BootKeys;
    BOOLEAN            ForceMenu = !mTargetReady ||
                                   Tb710fuHoldForAndroid (&mSlotInfo.Boot[TB710FU_SLOT_A]);

    // A charging timeout can only enter the charger. A missing image or an
    // unconfirmed slot must never turn a charging timeout into an OS boot.
    mUiState.ActivePage    = 0;
    mUiState.SelectedIndex = 0;
    ZeroMem (&BootKeys, sizeof (BootKeys));
    if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &BootKeys))) {
      ForceMenu = ForceMenu || BootKeys.VolumeUp || BootKeys.VolumeDown;
    } else {
      ZeroMem (&BootKeys, sizeof (BootKeys));
    }
    if ((mBootPath == TbMenuChargeWindow) &&
        (BootKeys.Power || BootKeys.VolumeUp || BootKeys.VolumeDown)) {
      mBootPath = TbMenuHold;
    }
    TimeoutMs = (ForceMenu || (mTargetTimeout <= 0)) ? 0 :
                (UINT32)MIN (MAX (mTargetTimeout, 3), 3600) * 1000U;
  }
  if (mBootPath != TbMenuNormal) {
    TimeoutMs = (mBootPath == TbMenuChargeWindow) ? TB_CHARGE_WINDOW_MS : 0;
  }
  PrintEntry (ChargerPon, Intent, UsbMv, TimeoutMs, AblFailure);

  ElapsedMs            = 0U;
  BatteryTickMs        = 0U;
  LastSeconds          = TimeoutLeft (ElapsedMs, TimeoutMs);
  PendingConfirm       = FALSE;
  PendingAction        = ACTION_BOOT;
  YesSelected          = FALSE;
  DangerConfirm        = FALSE;
  mSerialRequestedBoot = FALSE;
  mSerialRequestedAndroid = FALSE;
  mAndroidHandoffRequested = FALSE;

  FullRedraw (LastSeconds);
  ResetInputLatch ();
  if (mBootPath == TbMenuChargeWindow) {
    ChargeStart = GetPerformanceCounter ();
  }

  while (TRUE) {
    BOOLEAN  TriggerAction = FALSE;

    PollEdges (&Now, &TouchTap, &TapX, &TapY);

    if ((mBootPath != TbMenuNormal) &&
        (Now.Power || Now.VolumeUp || Now.VolumeDown || mTouchDownLatch || TouchTap)) {
      // Cancel on touch-down too. A finger held across zero must not lose
      // the menu before the UI receives its tap on release.
      if (mBootPath == TbMenuChargeWindow) {
        mBootPath = TbMenuHold;
        TimeoutMs = 0;
        LastSeconds = MAX_UINT32;
        mUiState.SecondsLeft = LastSeconds;
        UiRedrawTopBar (&mSurface, &mUiState);
        SerialPrint ("ENTRY: input canceled charge\r\n");
      }
      ElapsedMs = 0;
      if (Dimmed) {
        mPanelPower->SetBrightness (mPanelPower, 1400U);
        Dimmed = FALSE;
        // The wake key must not confirm an OS, shutdown or maintenance.
        mLastEdges = Now;
        SwallowTouch = mTouchDownLatch;
        continue;
      }
    }
    if (SwallowTouch && TouchTap) {
      SwallowTouch = FALSE;
      continue;
    }

    if (!PendingConfirm) {
      UINTN  NavCount = (mUiState.ActivePage == 0) ? 6U : 7U;

      // 音量下：顺移焦点
      if (RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown)) {
        UINTN  Prev = mUiState.SelectedIndex;
        UINTN  Next = (Prev + 1U) % NavCount;
        if (TimeoutMs != 0U) {
          TimeoutMs            = 0U;
          ElapsedMs            = 0U;
          LastSeconds          = 0xFFFFFFFFU;
          mUiState.SecondsLeft = 0xFFFFFFFFU;
          UiRedrawTopBar (&mSurface, &mUiState);
        }
        UpdateSelectionVisual (Prev, Next);
      }

      // 音量上：逆移焦点
      if (RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp)) {
        UINTN  Prev = mUiState.SelectedIndex;
        UINTN  Next = (Prev == 0U) ? (NavCount - 1U) : (Prev - 1U);
        if (TimeoutMs != 0U) {
          TimeoutMs            = 0U;
          ElapsedMs            = 0U;
          LastSeconds          = 0xFFFFFFFFU;
          mUiState.SecondsLeft = 0xFFFFFFFFU;
          UiRedrawTopBar (&mSurface, &mUiState);
        }
        UpdateSelectionVisual (Prev, Next);
      }

      // 触控点击：先测顶部页签，再测 6 张卡片
      if (TouchTap) {
        TB710FU_UI_RECT  Tab0;
        TB710FU_UI_RECT  Tab1;
        UINTN            HitIdx = 6U;
        UINTN            Idx;

        if (TimeoutMs != 0U) {
          TimeoutMs            = 0U;
          ElapsedMs            = 0U;
          LastSeconds          = 0xFFFFFFFFU;
          mUiState.SecondsLeft = 0xFFFFFFFFU;
          UiRedrawTopBar (&mSurface, &mUiState);
        }

        UiGetTabRect (&mSurface, 0, &Tab0);
        UiGetTabRect (&mSurface, 1, &Tab1);
        if (UiRectContains (&Tab0, TapX, TapY)) {
          if (mUiState.ActivePage != 0) {
            mUiState.ActivePage    = 0;
            mUiState.SelectedIndex = 0;
            FullRedraw (0xFFFFFFFFU);
          }
        } else if (UiRectContains (&Tab1, TapX, TapY)) {
          if (mUiState.ActivePage != 1) {
            mUiState.ActivePage    = 1;
            mUiState.SelectedIndex = 0;
            FullRedraw (0xFFFFFFFFU);
          }
        } else {
          for (Idx = 0; Idx < 6U; Idx++) {
            TB710FU_UI_RECT  CardR;
            UiGetCardRect (&mSurface, Idx, &CardR);
            if (UiRectContains (&CardR, TapX, TapY)) {
              HitIdx = Idx;
              break;
            }
          }
          if (HitIdx < 6U) {
            if (HitIdx != mUiState.SelectedIndex) {
              UpdateSelectionVisual (mUiState.SelectedIndex, HitIdx);
            } else {
              TriggerAction = TRUE;  // 再次点击当前选中卡片确认执行
            }
          }
        }
      }

      if (RisingEdge (Now.Power, mLastEdges.Power)) {
        if (TimeoutMs != 0U) {
          TimeoutMs   = 0U;
          ElapsedMs   = 0U;
          LastSeconds = 0xFFFFFFFFU;
        }
        TriggerAction = TRUE;
      }

      if (TriggerAction) {
        // 第 1 页聚焦顶部“返回启动菜单”标签时切回主菜单
        if ((mUiState.ActivePage == 1) && (mUiState.SelectedIndex == 6U)) {
          mUiState.ActivePage    = 0;
          mUiState.SelectedIndex = 0;
          FullRedraw (0xFFFFFFFFU);
          mLastEdges = Now;
          continue;
        }

        PendingAction = GetCardAction (mUiState.ActivePage, mUiState.SelectedIndex);
        if (!mUiState.Cards[mUiState.SelectedIndex].Available) {
          ShowToastAndWait (L"不可用，请检查启动项", UI_COLOR_WARN, 1800);
          RefreshHardwareStatus ();
          FullRedraw (0xFFFFFFFFU);
          continue;
        }

        if (PendingAction == ACTION_OPEN_TOOLS) {
          mUiState.ActivePage    = 1;
          mUiState.SelectedIndex = 0;
          FullRedraw (0xFFFFFFFFU);
          mLastEdges = Now;
          continue;
        }

        if ((PendingAction == ACTION_EDL) ||
            (PendingAction == ACTION_SHUTDOWN))
        {
          if (PendingAction == ACTION_EDL) {
            UnicodeSPrint (ConfirmTitle, sizeof (ConfirmTitle), L"进入 EDL 9008");
            UnicodeSPrint (ConfirmQuestion, sizeof (ConfirmQuestion),
                           L"确定置位高通紧急下载模式并重启？");
            UnicodeSPrint (ConfirmDetail, sizeof (ConfirmDetail),
                           L"进入 9008 后屏幕将黑屏，可通过电脑刷机或长按电源键退出。");
            DangerConfirm = TRUE;
          } else {
            UnicodeSPrint (ConfirmTitle, sizeof (ConfirmTitle), L"关闭设备");
            UnicodeSPrint (ConfirmQuestion, sizeof (ConfirmQuestion), L"确定立即断电关机？");
            UnicodeSPrint (ConfirmDetail, sizeof (ConfirmDetail), L"关机后需长按电源键重新开机。");
            DangerConfirm = TRUE;
          }

          PendingConfirm = TRUE;
          YesSelected    = FALSE;
          FullRedraw (0xFFFFFFFFU);
          UiRenderConfirm (&mSurface, ConfirmTitle, ConfirmQuestion, ConfirmDetail, DangerConfirm, YesSelected);
          ResetInputLatch ();
        } else {
          Status = ExecuteAction (PendingAction);
          if (mAndroidHandoffRequested) {
            return EFI_SUCCESS;
          }
          if (EFI_ERROR (Status)) {
            TimeoutMs   = 0U;
            LastSeconds = 0xFFFFFFFFU;
          }
          RefreshHardwareStatus ();
          FullRedraw (0xFFFFFFFFU);
        }
      }
    } else {
      // 确认弹窗交互（精确命中按钮，点击弹窗外部直接取消）
      BOOLEAN  ConfirmCommit = FALSE;
      BOOLEAN  CancelDismiss = FALSE;

      if (RisingEdge (Now.VolumeUp, mLastEdges.VolumeUp) ||
          RisingEdge (Now.VolumeDown, mLastEdges.VolumeDown))
      {
        YesSelected = !YesSelected;
        FullRedraw (0xFFFFFFFFU);
        UiRenderConfirm (&mSurface, ConfirmTitle, ConfirmQuestion, ConfirmDetail, DangerConfirm, YesSelected);
      }

      if (TouchTap) {
        TB710FU_UI_RECT  BoxR;
        TB710FU_UI_RECT  BtnNo;
        TB710FU_UI_RECT  BtnYes;

        UiGetConfirmBoxRect (&mSurface, &BoxR);
        UiGetConfirmButtonRect (&mSurface, FALSE, &BtnNo);
        UiGetConfirmButtonRect (&mSurface, TRUE, &BtnYes);

        if (UiRectContains (&BtnYes, TapX, TapY)) {
          YesSelected   = TRUE;
          ConfirmCommit = TRUE;
        } else if (UiRectContains (&BtnNo, TapX, TapY)) {
          YesSelected   = FALSE;
          ConfirmCommit = TRUE;
        } else if (!UiRectContains (&BoxR, TapX, TapY)) {
          CancelDismiss = TRUE;
        }
      }

      if (RisingEdge (Now.Power, mLastEdges.Power)) {
        ConfirmCommit = TRUE;
      }

      if (CancelDismiss) {
        PendingConfirm = FALSE;
        FullRedraw (0xFFFFFFFFU);
        ResetInputLatch ();
      } else if (ConfirmCommit) {
        PendingConfirm = FALSE;
        if (YesSelected) {
          FullRedraw (0xFFFFFFFFU);
          Status = ExecuteAction (PendingAction);
          if (mAndroidHandoffRequested) {
            return EFI_SUCCESS;
          }
          if (EFI_ERROR (Status)) {
            TimeoutMs   = 0U;
            LastSeconds = 0xFFFFFFFFU;
          }
        }
        RefreshHardwareStatus ();
        FullRedraw (0xFFFFFFFFU);
        ResetInputLatch ();
      }
    }

    mLastEdges = Now;

    // 串口非阻塞命令轮询
    {
      BOOLEAN  SerialActive = FALSE;
      BOOLEAN  NeedRedraw   = FALSE;
      if (!PendingConfirm) {
        SerialPoll (&SerialActive, &NeedRedraw);
      }
      if ((mBootPath != TbMenuNormal) &&
          (SerialActive || ((mBootPath == TbMenuChargeWindow) && (mSerialLineLen != 0)))) {
        mBootPath = TbMenuHold;
        ElapsedMs = 0;
        SerialActive = TRUE;
        if (Dimmed) {
          mPanelPower->SetBrightness (mPanelPower, 1400U);
          Dimmed = FALSE;
        }
      }
      if (mSerialRequestedBoot) {
        mSerialRequestedBoot = FALSE;
        (VOID)BootDefaultSystem ();
        NeedRedraw = TRUE;
      }
      if (mSerialRequestedAndroid) {
        mSerialRequestedAndroid = FALSE;
        (VOID)BootAndroidHandoff ();
        NeedRedraw = TRUE;
      }
      if (mAndroidHandoffRequested) {
        return EFI_SUCCESS;
      }
      if (SerialActive && (TimeoutMs != 0U)) {
        TimeoutMs            = 0U;
        ElapsedMs            = 0U;
        LastSeconds          = 0xFFFFFFFFU;
        mUiState.SecondsLeft = 0xFFFFFFFFU;
        if (!PendingConfirm && !NeedRedraw) {
          UiRedrawTopBar (&mSurface, &mUiState);
        }
      }
      if (NeedRedraw && !PendingConfirm) {
        RefreshHardwareStatus ();
        FullRedraw (LastSeconds);
      }
    }

    gBS->Stall (10000);   // 10 ms
    // Count input polling and rendering in the visible five seconds.
    // The board uses the upward-counting ArmArchTimerLib counter.
    if ((mBootPath == TbMenuChargeWindow) && (TimeoutMs != 0U)) {
      ElapsedMs = (UINT32)(GetTimeInNanoSecond (GetPerformanceCounter () - ChargeStart) / 1000000U);
    } else {
      ElapsedMs += 10U;
    }
    BatteryTickMs += 10U;

    // A cold plug can precede the ADC service. Only retry an unavailable
    // sample, never a measured disconnect, and never restart the countdown.
    if ((mBootPath == TbMenuChargeWindow) && (UsbMv == MAX_UINT32) &&
        (ElapsedMs >= RetryUsbAt) && (ElapsedMs < TimeoutMs)) {
      UsbMv = MenuUsbMv ();
      RetryUsbAt = ElapsedMs + 2000U;
      if ((UsbMv != MAX_UINT32) && !TbVbusPresent (UsbMv)) {
        mBootPath = TbMenuHold;
        TimeoutMs = 0;
        ElapsedMs = 0;
      }
      PrintEntry (ChargerPon, Intent, UsbMv, TimeoutMs, AblFailure);
      RepeatedEntry = TRUE;
    } else if (!RepeatedEntry && ChargerPon &&
               (((mBootPath == TbMenuChargeWindow) ? ElapsedMs : BatteryTickMs) >= 1500U)) {
      PrintEntry (ChargerPon, Intent, UsbMv, TimeoutMs, AblFailure);
      RepeatedEntry = TRUE;
    }
    if (!PendingConfirm && (TimeoutMs != 0U) && (ElapsedMs >= TimeoutMs)) {
      TimeoutMs = 0U;
      LastSeconds = MAX_UINT32;
      if (mBootPath == TbMenuChargeWindow) {
        UINT32  Control;
        BOOLEAN Busy;

        // Recheck immediately before opening the charger. VBUS can
        // disappear while the picker is up and a conversion can take time.
        // An unresolved first sample must not turn into a single-read start.
        if (TbVbusPresent (UsbMv)) {
          UsbMv = MenuUsbMv ();
        }
        // Do not strand a user in a charger that requires a key to exit.
        Busy = !PollEdges (&Now, &TouchTap, &TapX, &TapY) ||
               Now.Power || Now.VolumeUp || Now.VolumeDown || mTouchDownLatch || TouchTap ||
               ((mSerial != NULL) && (mSerial->GetControl != NULL) &&
                !EFI_ERROR (mSerial->GetControl (mSerial, &Control)) &&
                ((Control & EFI_SERIAL_INPUT_BUFFER_EMPTY) == 0));
        if (Busy || !TbVbusPresent (UsbMv)) {
          mBootPath = TbMenuHold;
        }
        PrintEntry (ChargerPon, Intent, UsbMv, 0, AblFailure);
        if (mBootPath == TbMenuChargeWindow) {
          mBootPath = TbMenuHold;
          Status = RunUefiChargerUi ();
          if (EFI_ERROR (Status)) {
            return Status;
          }
          // Volume keys can return directly from a dark charging screen.
          if (mPanelPower != NULL) {
            mPanelPower->SetBrightness (mPanelPower, 1400U);
          }
        } else {
          SerialPrint ("ENTRY: charge canceled at recheck\r\n");
        }
        ElapsedMs = 0;
      } else if (mBootPath == TbMenuNormal) {
        DEBUG ((DEBUG_INFO, "Tb710fuMenu: timeout -> %a\n", TB_TARGET_NAME));
        (VOID)BootDefaultSystem ();
      }
      RefreshHardwareStatus ();
      FullRedraw (LastSeconds);
      ResetInputLatch ();
    }

    if ((mBootPath == TbMenuHold) && !Dimmed && (mPanelPower != NULL) &&
        (ElapsedMs >= TB_CHARGE_DIM_MS) && !PendingConfirm) {
      // Missing telemetry must not cause a boot, a shutdown or a bright
      // unattended display on a low battery. The next key only wakes it.
      Dimmed = !EFI_ERROR (mPanelPower->SetBrightness (mPanelPower, 96U));
      ElapsedMs = 0;
    }

    // 仅在倒计时秒数真正变化或每 5 秒刷新电量时局刷顶栏，零多余重绘
    if (!PendingConfirm) {
      UINT32   CurSec   = TimeoutLeft (ElapsedMs, TimeoutMs);
      BOOLEAN  TopDirty = FALSE;

      if (CurSec != LastSeconds) {
        LastSeconds          = CurSec;
        mUiState.SecondsLeft = CurSec;
        TopDirty             = TRUE;
      }
      if (BatteryTickMs >= 5000U) {
        BatteryTickMs = 0U;
        RefreshPickerBattery ();
        TopDirty = TRUE;
      }
      if (TopDirty) {
        UiRedrawTopBar (&mSurface, &mUiState);
      }
    }
  }
}
