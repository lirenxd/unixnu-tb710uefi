/** @file
  TB710FU 现代 UEFI 多系统启动菜单控制器。

  交互与特性：
    - 现代 2x3 圆角玻璃卡片网格（启动菜单 / 高级工具双页切换）；
    - 物理按键（音量上/下切换，电源键确认）与触控（单击选中，再次点击执行；页签单击直达）；
    - 自动启动倒计时支持 unixnu.toml [boot] default / timeout，并可通过按键、触控或串口自动暂停；
    - 同包 boot_a 直接交棒原厂安卓、ESP Linux、Fastboot / Fastbootd / Recovery / EDL 9008、
      槽位重设、系统与硬件信息弹窗、USB CDC-ACM 串口诊断与交互命令。

  GUID 复用 PcdBootManagerMenuFile 的 UiApp GUID，BDS 会把它当作
  “启动菜单”自动执行；“UniXNU”项返回 EFI_SUCCESS 让 BDS 继续走启动项。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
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
#include "Protocol/Tb710fuBattery.h"
#include "Protocol/Tb710fuKey.h"
#include "Protocol/Tb710fuTouch.h"
#include "Protocol/Tb710fuPanelPower.h"
#include "Protocol/Tb710fuUfsBootLun.h"
#include "Tb710fuMenuConfig.h"
#include "Tb710fuMenuUi.h"

#define ACTION_BOOT        TB710FU_ACTION_BOOT
#define ACTION_UNIXNU      TB710FU_ACTION_UNIXNU
#define ACTION_PERMANENT   TB710FU_ACTION_PERMANENT
#define ACTION_FASTBOOTD   TB710FU_ACTION_FASTBOOTD
#define ACTION_FASTBOOT    TB710FU_ACTION_FASTBOOT
#define ACTION_RECOVERY    TB710FU_ACTION_RECOVERY
#define ACTION_EDL         TB710FU_ACTION_EDL
#define ACTION_ONESHOT     TB710FU_ACTION_SLOT_INFO
#define ACTION_RETIRED     ((TB710FU_MENU_ACTION)0xFD)  /* slot-switch card removed in single-slot mode */
#define ACTION_CDC         TB710FU_ACTION_CDC
#define ACTION_REBOOT      TB710FU_ACTION_REBOOT
#define ACTION_SHUTDOWN    TB710FU_ACTION_SHUTDOWN
#define ACTION_OPEN_TOOLS  ((TB710FU_MENU_ACTION)0xFE)

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL  *mGop;
STATIC TB710FU_UI_SURFACE            mSurface;
STATIC TB710FU_UI_STATE              mUiState;

STATIC TB710FU_KEY_PROTOCOL          *mKeys;
STATIC TB710FU_TOUCH_PROTOCOL        *mTouch;
STATIC TB710FU_BATTERY_PROTOCOL      *mBattery;
STATIC TB710FU_PANEL_POWER_PROTOCOL  *mPanelPower;
STATIC EFI_SERIAL_IO_PROTOCOL        *mSerial;

STATIC TB710FU_MENU_CONFIG           mMenuConfig;
STATIC TB710FU_MENU_ACTION           mDefaultAction;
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
STATIC BOOLEAN                       mSerialRequestedUnixnu;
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
BOOLEAN
GetAndroidSlot (
  OUT UINT8  *AndroidSlot
  )
{
  UINT8  UefiSlot;

  if (AndroidSlot == NULL) {
    return FALSE;
  }
  *AndroidSlot = TB710FU_SLOT_UNKNOWN;

  if (EFI_ERROR (Tb710fuSlotDetectUefiSlot (&UefiSlot))) {
    return FALSE;
  }
  *AndroidSlot = (UefiSlot == TB710FU_SLOT_A) ? TB710FU_SLOT_B : TB710FU_SLOT_A;
  return TRUE;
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

STATIC
VOID
RefreshHardwareStatus (
  VOID
  )
{
  TB710FU_TOUCH_STATE  TouchProbe;

  mSlotOk        = !EFI_ERROR (Tb710fuSlotQuery (&mSlotInfo, NULL, NULL, NULL));
  mAndroidSlotOk = mSlotOk && GetAndroidSlot (&mAndroidSlot);
  /* Android kernel now lives on ESP; valid ABL DTB (Handoff[1]) is the gate */
  mAndroidHandoffReady =
    (((CONST UINT64 *)(UINTN)0x81CE4200ULL)[1] != 0);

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

  RefreshBatteryState ();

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
CONST CHAR16 *
ActionShortLabel (
  IN TB710FU_MENU_ACTION  Action
  )
{
  switch (Action) {
    case ACTION_UNIXNU:
      return L"macOS";
    case ACTION_BOOT:
      return L"Linux";
    case ACTION_PERMANENT:
      return L"Android";
    case ACTION_FASTBOOT:
      return L"Fastboot";
    case ACTION_FASTBOOTD:
      return L"Fastbootd";
    case ACTION_RECOVERY:
      return L"Recovery";
    case ACTION_EDL:
      return L"EDL 9008";
    case ACTION_REBOOT:
      return L"重启";
    default:
      return L"系统";
  }
}

STATIC
TB710FU_MENU_ACTION
GetCardAction (
  IN UINT8  Page,
  IN UINTN  Index
  )
{
  STATIC CONST TB710FU_MENU_ACTION  Page0[6] = {
    ACTION_UNIXNU,
    ACTION_BOOT,
    ACTION_PERMANENT,
    ACTION_FASTBOOT,
    ACTION_OPEN_TOOLS,
    ACTION_REBOOT
  };
  STATIC CONST TB710FU_MENU_ACTION  Page1[6] = {
    ACTION_FASTBOOTD,
    ACTION_EDL,
    ACTION_ONESHOT,
    ACTION_CDC,
    ACTION_SHUTDOWN,
    ACTION_RETIRED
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

  if (mUiState.ActivePage == 0) {
    // 0: UniXNU macOS — return EFI_SUCCESS so the launcher hands back to BDS,
    // which then boots the firmware-registered UniXNU option (DarwinBoot).
    UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"%s",
                   (mDefaultAction == ACTION_UNIXNU) ? L"就绪 · 默认启动" : L"就绪 · 启动 macOS");
    mUiState.Cards[0].Title     = L"macOS";
    mUiState.Cards[0].Subtitle  = mSubBuf[0];
    mUiState.Cards[0].Icon      = UI_ICON_UNIXNU;
    mUiState.Cards[0].IconColor = UI_COLOR_ACCENT_SOFT;
    mUiState.Cards[0].Tone      = UI_STATUS_READY;
    mUiState.Cards[0].Available = TRUE;

    // 1: Linux — ESP GRUB loads the Arch kernel/initrd/DTB
    UnicodeSPrint (mSubBuf[1], sizeof (mSubBuf[1]), L"%s",
                   (mDefaultAction == ACTION_BOOT) ? L"就绪 · 默认启动" : L"就绪 · 启动 Linux");
    mUiState.Cards[1].Title     = L"Linux";
    mUiState.Cards[1].Subtitle  = mSubBuf[1];
    mUiState.Cards[1].Icon      = UI_ICON_UNIXNU;
    mUiState.Cards[1].IconColor = UI_COLOR_CYAN;
    mUiState.Cards[1].Tone      = UI_STATUS_READY;
    mUiState.Cards[1].Available = TRUE;

    // 2: Android — direct handoff to the stock Android Image loaded from ESP \EFI\TB710FU\ANDROID.IMG
    if (mAndroidHandoffReady) {
      UnicodeSPrint (mSubBuf[2], sizeof (mSubBuf[2]), L"%s",
                     (mDefaultAction == ACTION_PERMANENT) ? L"就绪 · 默认启动" : L"就绪 · 启动安卓");
    } else {
      UnicodeSPrint (mSubBuf[2], sizeof (mSubBuf[2]), L"不可用 · 未检出安卓");
    }
    mUiState.Cards[2].Title     = L"Android";
    mUiState.Cards[2].Subtitle  = mSubBuf[2];
    mUiState.Cards[2].Icon      = UI_ICON_ANDROID;
    mUiState.Cards[2].IconColor = UI_COLOR_OK;
    mUiState.Cards[2].Tone      = mAndroidHandoffReady ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[2].Available = mAndroidHandoffReady;

    // 3: Fastboot (Bootloader)
    UnicodeSPrint (mSubBuf[3], sizeof (mSubBuf[3]), L"%s", mSlotOk ? L"就绪 · 引导器模式" : L"不可用 · 无分区表");
    mUiState.Cards[3].Title     = L"Fastboot";
    mUiState.Cards[3].Subtitle  = mSubBuf[3];
    mUiState.Cards[3].Icon      = UI_ICON_FASTBOOT;
    mUiState.Cards[3].IconColor = UI_COLOR_INDIGO;
    mUiState.Cards[3].Tone      = mSlotOk ? UI_STATUS_READY : UI_STATUS_DIM;
    mUiState.Cards[3].Available = mSlotOk;

    // 4: 高级工具（第二排顺序：高级菜单、重启；关机在高级工具页）
    UnicodeSPrint (mSubBuf[4], sizeof (mSubBuf[4]), L"EDL · Fastbootd · 信息 · 串口");
    mUiState.Cards[4].Title     = L"高级工具";
    mUiState.Cards[4].Subtitle  = mSubBuf[4];
    mUiState.Cards[4].Icon      = UI_ICON_TOOLS;
    mUiState.Cards[4].IconColor = UI_COLOR_CYAN;
    mUiState.Cards[4].Tone      = UI_STATUS_READY;
    mUiState.Cards[4].Available = TRUE;

    // 5: 重启（关机在高级工具页）
    UnicodeSPrint (mSubBuf[5], sizeof (mSubBuf[5]), L"就绪 · 热重启设备");
    mUiState.Cards[5].Title     = L"重启";
    mUiState.Cards[5].Subtitle  = mSubBuf[5];
    mUiState.Cards[5].Icon      = UI_ICON_REBOOT;
    mUiState.Cards[5].IconColor = UI_COLOR_CORAL;
    mUiState.Cards[5].Tone      = UI_STATUS_READY;
    mUiState.Cards[5].Available = TRUE;
  } else {
    // Page 1: 高级工具与电源管理
    // 0: Fastbootd
    UnicodeSPrint (mSubBuf[0], sizeof (mSubBuf[0]), L"%s",
                   SlotAIsAndroid ? L"就绪 · 用户模式" : L"不可用 · 未检出安卓");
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

    // 5: 原「重设 A/B 槽位」已删除（单槽 + ESP 全内核，不再切槽）
    UnicodeSPrint (mSubBuf[5], sizeof (mSubBuf[5]), L"单槽模式 · 无 A/B 切槽");
    mUiState.Cards[5].Title     = L"已移除";
    mUiState.Cards[5].Subtitle  = mSubBuf[5];
    mUiState.Cards[5].Icon      = UI_ICON_RESET_SLOT;
    mUiState.Cards[5].IconColor = UI_COLOR_WARN;
    mUiState.Cards[5].Tone      = UI_STATUS_DIM;
    mUiState.Cards[5].Available = FALSE;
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
  UnicodeSPrint (mUiState.DefaultLabel, sizeof (mUiState.DefaultLabel), L"%s", ActionShortLabel (mDefaultAction));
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
VOID
PollEdges (
  OUT EDGES    *Now,
  OUT BOOLEAN  *TouchTap,
  OUT INT32    *TapX,
  OUT INT32    *TapY
  )
{
  TB710FU_KEY_STATE    Keys;
  TB710FU_TOUCH_STATE  Touch;

  ZeroMem (Now, sizeof (*Now));
  *TouchTap = FALSE;
  *TapX     = 0;
  *TapY     = 0;

  if (mKeys != NULL) {
    if (!EFI_ERROR (mKeys->Poll (mKeys, &Keys))) {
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
  /* Single-A-slot same-package boot_a: Android kernel lives in boot_a's
   * BaseImage, not in the opposite A/B slot. Gate on the published handoff
   * manifest instead of the legacy "UEFI in A -> Android in B" rule. */
  if (!mAndroidHandoffReady) {
    ShowToastAndWait (L"未检出安卓", UI_COLOR_DANGER, 2200);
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

#define TB_ANDROID_LOAD_ADDR      0x90000000ULL

STATIC
EFI_STATUS
LoadEspAndroidImage (
  OUT UINT64  *Entry
  );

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

  // 3. 安卓启动地址（boot_a 同包原厂安卓内核）
  UnicodeSPrint (Rows[Count].Label, sizeof (Rows[Count].Label), L"安卓启动");
  if (mAndroidHandoffReady) {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"0x%lx · DTB 0x%lx",
                   ((CONST UINT64 *)(UINTN)0x81CE4200ULL)[0],
                   ((CONST UINT64 *)(UINTN)0x81CE4200ULL)[1]);
    Rows[Count].ValueColor = UI_COLOR_OK;
  } else {
    UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"未检出安卓");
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
  UnicodeSPrint (Rows[Count].Value, sizeof (Rows[Count].Value), L"TB710FU Handoff · %a %a", __DATE__, __TIME__);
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
    ((CONST UINT64 *)(UINTN)0x81CE4400ULL)[2],
    ((CONST UINT64 *)(UINTN)0x81CE4400ULL)[0],
    ((CONST UINT64 *)(UINTN)0x81CE4400ULL)[1]);
  SerialPrint (Buffer);
  SerialPrint ("== END DIAG ==\r\n");
  ShowToastAndWait (L"诊断结果已发送到串口", UI_COLOR_OK, 1600);
}

STATIC
EFI_STATUS
BootEspLinux (
  VOID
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
  CHAR16                           Path[] = L"\\EFI\\BOOT\\BOOTAA64.EFI";

  Status = gBS->LocateHandleBuffer (ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || Count == 0) {
    SerialPrint ("ESP: no SimpleFileSystem volume\r\n");
    return EFI_NOT_FOUND;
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
    File->Close (File);
    Root->Close (Root);
    Dp = FileDevicePath (Handles[Index], Path);
    if (Dp == NULL) {
      continue;
    }
    Status = gBS->LoadImage (FALSE, gImageHandle, Dp, NULL, 0, &ImageHandle);
    FreePool (Dp);
    if (EFI_ERROR (Status)) {
      SerialPrint ("ESP: LoadImage failed\r\n");
      continue;
    }
    SerialPrint ("ESP: starting BOOTAA64.EFI\r\n");
    return gBS->StartImage (ImageHandle, NULL, NULL);
  }
  SerialPrint ("ESP: \\EFI\\BOOT\\BOOTAA64.EFI not found\r\n");
  return EFI_NOT_FOUND;
}

#define TB_ANDROID_LOAD_MAX   0x2400000U   /* 36 MiB (Image is 0x21fba00) */

/** Load the stock Android ARM64 Image from ESP into a fixed safe DRAM slot.
  The stock Image's code2 at +4 is a PC-relative B to the real kernel stext
  (ImageBase + 0x1BEA32B8), so it is position-independent and can be relocated
  from boot_a's BaseImage to any 2 MiB-aligned address.
**/
STATIC
EFI_STATUS
LoadEspAndroidImage (
  OUT UINT64  *Entry
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                      *Handles = NULL;
  UINTN                            Count = 0;
  UINTN                            Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL               *Root;
  EFI_FILE_PROTOCOL               *File;
  CHAR16                           Path[] = L"\\EFI\\TB710FU\\ANDROID.IMG";
  UINT64                           Size;
  CONST UINT32                    *Head = (CONST UINT32 *)(UINTN)TB_ANDROID_LOAD_ADDR;

  Status = gBS->LocateHandleBuffer (ByProtocol,
                  &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Count == 0)) {
    SerialPrint ("ANDROID: no SimpleFileSystem volume\r\n");
    return EFI_NOT_FOUND;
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
    Size = TB_ANDROID_LOAD_MAX;
    Status = File->Read (File, &Size, (VOID *)(UINTN)TB_ANDROID_LOAD_ADDR);
    File->Close (File);
    Root->Close (Root);
    if (EFI_ERROR (Status) || (Size < 0x40)) {
      SerialPrint ("ANDROID: ESP read failed\r\n");
      return EFI_LOAD_ERROR;
    }
    if ((Head[0x38 / 4] != 0x644D5241U) || (Head[1] != 0x146FA8CAU)) {
      SerialPrint ("ANDROID: ESP image header mismatch\r\n");
      return EFI_LOAD_ERROR;
    }
    *Entry = TB_ANDROID_LOAD_ADDR + 4;
    {
      CHAR8  Msg[160];
      AsciiSPrint (Msg, sizeof (Msg),
        "ANDROID: loaded ESP ANDROID.IMG at 0x%lx size=0x%lx entry=0x%lx\r\n",
        (UINT64)TB_ANDROID_LOAD_ADDR, Size, *Entry);
      SerialPrint (Msg);
    }
    return EFI_SUCCESS;
  }
  SerialPrint ("ANDROID: \\EFI\\TB710FU\\ANDROID.IMG not found\r\n");
  return EFI_NOT_FOUND;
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
  CONST UINT64  *Handoff = (CONST UINT64 *)(UINTN)0x81CE4200ULL;
  UINT64        *Request = (UINT64 *)(UINTN)0x81CE4400ULL;
  UINT64         Entry = 0;
  UINT64         Dtb;

  Dtb = Handoff[1];
  if (Dtb == 0) {
    ShowToastAndWait (L"未检出安卓", UI_COLOR_DANGER, 2500);
    return EFI_NOT_FOUND;
  }
  if (EFI_ERROR (LoadEspAndroidImage (&Entry))) {
    ShowToastAndWait (L"未检出安卓", UI_COLOR_DANGER, 2500);
    return EFI_NOT_FOUND;
  }

  {
    CHAR8  Msg[192];

    AsciiSPrint (Msg, sizeof (Msg),
      "ANDROID: ENTRY=0x%lx DTB=0x%lx BASE=0x%lx MANIFEST=0x%lx\r\n",
      Entry, Dtb, (UINT64)TB_ANDROID_LOAD_ADDR, Handoff[3]);
    SerialPrint (Msg);
  }
  Request[0] = Entry;
  Request[1] = Dtb;
  Request[2] = 0x544E4441524F414CULL;  // "ANDROID" magic
  Request[3] = (UINT64)TB_ANDROID_LOAD_ADDR;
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
    case ACTION_UNIXNU:
      /* Returning EFI_SUCCESS exits MENU.EFI; the first-stage launcher then
       * returns to BDS, which boots UniXNUDxe's firmware boot option. */
      return EFI_SUCCESS;
    case ACTION_BOOT:
      return BootEspLinux ();
    case ACTION_PERMANENT:
      return BootAndroidHandoff ();
    case ACTION_FASTBOOTD:
      return BootToFastbootd ();
    case ACTION_FASTBOOT:
      return BootToBootloaderFastboot ();
    case ACTION_RECOVERY:
      return EFI_UNSUPPORTED;  /* Recovery retired 2026-12-27 */
    case ACTION_EDL:
      return BootToEdl ();
    case ACTION_ONESHOT:
      ShowSystemInfoModal ();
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
    SerialPrint ("commands: xnu | macos | boot | linux | android | fastbootd | fastboot | recovery | edl | diag | slot | reboot | shutdown | help\r\n");
    return FALSE;
  } else if ((AsciiStrCmp (Command, "xnu") == 0) || (AsciiStrCmp (Command, "macos") == 0)) {
    SerialPrint ("booting UniXNU macOS...\r\n");
    mSerialRequestedUnixnu = TRUE;
    return FALSE;
  } else if ((AsciiStrCmp (Command, "boot") == 0) || (AsciiStrCmp (Command, "linux") == 0)) {
    SerialPrint ("booting ESP Linux...\r\n");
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
    SerialPrint ("writing bootonce-bootloader...\r\n");
    (VOID)BootToBootloaderFastboot ();
    return TRUE;
  } else if (AsciiStrCmp (Command, "recovery") == 0) {
    SerialPrint ("recovery: retired\r\n");
    return TRUE;
  } else if (AsciiStrCmp (Command, "resetslot") == 0) {
    SerialPrint ("resetslot: retired (single-slot ESP boot)\r\n");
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
TB710FU_MENU_ACTION
ResolveConfiguredDefault (
  OUT UINT8  *DefaultPage,
  OUT UINTN  *DefaultCard
  )
{
  UINTN  Idx;

  *DefaultPage = 0;
  *DefaultCard = 0;

  if (!mMenuConfig.Found || (mMenuConfig.DefaultId[0] == '\0')) {
    return ACTION_BOOT;
  }

  if ((AsciiStrCmp (mMenuConfig.DefaultId, "xnu") == 0) ||
      (AsciiStrCmp (mMenuConfig.DefaultId, "macos") == 0))
  {
    *DefaultPage = 0;
    *DefaultCard = 0;
    return ACTION_UNIXNU;
  }
  if (AsciiStrCmp (mMenuConfig.DefaultId, "linux") == 0) {
    *DefaultPage = 0;
    *DefaultCard = 1;
    return ACTION_BOOT;
  }
  if ((AsciiStrCmp (mMenuConfig.DefaultId, "android") == 0) ||
      (AsciiStrCmp (mMenuConfig.DefaultId, "permanent") == 0))
  {
    *DefaultPage = 0;
    *DefaultCard = 2;
    return ACTION_PERMANENT;
  }
  if ((AsciiStrCmp (mMenuConfig.DefaultId, "fastboot") == 0) ||
      (AsciiStrCmp (mMenuConfig.DefaultId, "bootloader") == 0))
  {
    *DefaultPage = 0;
    *DefaultCard = 3;
    return ACTION_FASTBOOT;
  }
  if (AsciiStrCmp (mMenuConfig.DefaultId, "fastbootd") == 0) {
    *DefaultPage = 1;
    *DefaultCard = 0;
    return ACTION_FASTBOOTD;
  }
  if ((AsciiStrCmp (mMenuConfig.DefaultId, "edl") == 0) ||
      (AsciiStrCmp (mMenuConfig.DefaultId, "9008") == 0))
  {
    *DefaultPage = 1;
    *DefaultCard = 1;
    return ACTION_EDL;
  }

  for (Idx = 0; Idx < mMenuConfig.Count; Idx++) {
    if (AsciiStrCmp (mMenuConfig.Items[Idx].Id, mMenuConfig.DefaultId) == 0) {
      TB710FU_MENU_ACTION  Act = mMenuConfig.Items[Idx].Action;
      if (Act == ACTION_UNIXNU) {
        *DefaultPage = 0;
        *DefaultCard = 0;
      } else if (Act == ACTION_BOOT) {
        *DefaultPage = 0;
        *DefaultCard = 1;
      } else if (Act == ACTION_PERMANENT) {
        *DefaultPage = 0;
        *DefaultCard = 2;
      } else if (Act == ACTION_FASTBOOT) {
        *DefaultPage = 0;
        *DefaultCard = 3;
      }
      return Act;
    }
  }

  return ACTION_BOOT;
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

/** Off-mode charging UI in first-stage UEFI: never boots Linux, never shows
  the menu until long power key. Short power toggles the backlight; unplugging
  VBUS for 3 s powers off. Entered only when MenuLauncher's SDAM_5/6 PON
  cycle-boundary verdict is "charger".
**/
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
    if (ScreenOn && ((NowMs - ScreenOnMs >= CHG_TIMEOUT_MS) ||
                     (mUiState.BatteryFull && (NowMs > 5000U))))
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
      /* Linux rule: wake on press from off; do not arm long-press exit on
       * that press so DPMS/backlight delay cannot cause an accidental exit. */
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
      if (ArmLongPress && ScreenOn) {
        PowerHeldMs += CHG_FRAME_MS;
        if (PowerHeldMs >= CHG_LONG_MS) {
          ((UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] = 0;
          SerialPrint ("CHARGER: long power -> reboot to menu\r\n");
          MenuPsciColdReset ();
          while (TRUE) {
            gBS->Stall (100000);
          }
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
  UINT32               TimeoutMs;
  UINT32               LastSeconds;
  UINT32               BatteryTickMs;
  BOOLEAN              TouchTap;
  INT32                TapX;
  INT32                TapY;
  EDGES                Now;
  BOOLEAN              PendingConfirm;
  TB710FU_MENU_ACTION  PendingAction;
  BOOLEAN              YesSelected;
  BOOLEAN              DangerConfirm;
  CHAR16               ConfirmTitle[48];
  CHAR16               ConfirmQuestion[128];
  CHAR16               ConfirmDetail[128];

  gBS->LocateProtocol (&gEfiSerialIoProtocolGuid, NULL, (VOID **)&mSerial);
  if (mSerial != NULL) {
    SerialPrint ("\r\n== TB710FU UEFI Menu ready (type help) ==\r\n");
  }

  Status = InitGraphics ();
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Tb710fuMenu: 显示不可用 (%r)，直接放行启动\n", Status));
    return EFI_SUCCESS;
  }

  gBS->LocateProtocol (&gTb710fuKeyProtocolGuid, NULL, (VOID **)&mKeys);
  gBS->LocateProtocol (&gTb710fuTouchProtocolGuid, NULL, (VOID **)&mTouch);
  gBS->LocateProtocol (&gTb710fuBatteryProtocolGuid, NULL, (VOID **)&mBattery);
  gBS->LocateProtocol (&gTb710fuPanelPowerProtocolGuid, NULL, (VOID **)&mPanelPower);

  if (((CONST UINT64 *)(UINTN)TB_CHARGER_MODE_ADDR)[0] == TB_CHARGER_MODE_MAGIC) {
    return RunUefiChargerUi ();
  }

  ZeroMem (&mUiState, sizeof (mUiState));
  ZeroMem (&mMenuConfig, sizeof (mMenuConfig));
  (VOID)Tb710fuMenuLoadConfig (&mMenuConfig);
  RefreshHardwareStatus ();

  {
    TB710FU_KEY_STATE  BootKeys;
    BOOLEAN            ForceMenu = FALSE;
    UINT8              DefPage   = 0;
    UINTN              DefCard   = 0;

    mDefaultAction         = ResolveConfiguredDefault (&DefPage, &DefCard);
    mUiState.ActivePage    = DefPage;
    mUiState.SelectedIndex = DefCard;

    ZeroMem (&BootKeys, sizeof (BootKeys));
    if ((mKeys != NULL) && !EFI_ERROR (mKeys->Poll (mKeys, &BootKeys))) {
      ForceMenu = BootKeys.VolumeUp || BootKeys.VolumeDown;
    }

    if (ForceMenu) {
      TimeoutMs = 0U;
    } else if (mMenuConfig.HasTimeout) {
      if (mMenuConfig.Timeout < 0) {
        TimeoutMs = 0U;
      } else {
        UINT32  Sec = (UINT32)mMenuConfig.Timeout;
        if ((Sec > 0U) && (Sec < 5U)) {
          Sec = 5U;
        }
        TimeoutMs = Sec * 1000U;
      }
    } else {
      TimeoutMs = (UINT32)PcdGet16 (PcdMenuTimeoutSeconds) * 1000U;
    }
  }

  ElapsedMs            = 0U;
  BatteryTickMs        = 0U;
  LastSeconds          = TimeoutLeft (ElapsedMs, TimeoutMs);
  PendingConfirm       = FALSE;
  PendingAction        = ACTION_BOOT;
  YesSelected          = FALSE;
  DangerConfirm        = FALSE;
  mSerialRequestedBoot = FALSE;
  mSerialRequestedUnixnu = FALSE;
  mSerialRequestedAndroid = FALSE;
  mAndroidHandoffRequested = FALSE;

  FullRedraw (LastSeconds);
  ResetInputLatch ();

  while (TRUE) {
    BOOLEAN  TriggerAction = FALSE;

    PollEdges (&Now, &TouchTap, &TapX, &TapY);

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

        if (PendingAction == ACTION_OPEN_TOOLS) {
          mUiState.ActivePage    = 1;
          mUiState.SelectedIndex = 0;
          FullRedraw (0xFFFFFFFFU);
          mLastEdges = Now;
          continue;
        }

        if (PendingAction == ACTION_UNIXNU) {
          mLastEdges = Now;
          CleanupGraphics ();
          return EFI_SUCCESS;
        }

        if (PendingAction == ACTION_BOOT) {
          mLastEdges = Now;
          CleanupGraphics ();
          return BootEspLinux ();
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
      SerialPoll (&SerialActive, &NeedRedraw);
      if (mSerialRequestedUnixnu) {
        CleanupGraphics ();
        return EFI_SUCCESS;
      }
      if (mSerialRequestedBoot) {
        CleanupGraphics ();
        return BootEspLinux ();
      }
      if (mSerialRequestedAndroid) {
        CleanupGraphics ();
        return BootAndroidHandoff ();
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
    ElapsedMs     += 10U;
    BatteryTickMs += 10U;

    // 自动倒计时到期执行默认动作
    if (!PendingConfirm && (TimeoutMs != 0U) && (ElapsedMs >= TimeoutMs)) {
      DEBUG ((DEBUG_INFO, "Tb710fuMenu: 超时无操作，执行默认动作 %u\n", mDefaultAction));
      if (mDefaultAction == ACTION_BOOT) {
        CleanupGraphics ();
        return BootEspLinux ();
      }
      Status = ExecuteAction (mDefaultAction);
      if (mAndroidHandoffRequested) {
        return EFI_SUCCESS;
      }
      if (EFI_ERROR (Status)) {
        DEBUG ((DEBUG_WARN, "Tb710fuMenu: 默认动作失败 (%r)，暂停自动执行\n", Status));
        TimeoutMs   = 0U;
        LastSeconds = 0xFFFFFFFFU;
        FullRedraw (0xFFFFFFFFU);
      } else if ((mDefaultAction != ACTION_ONESHOT) &&
                 (mDefaultAction != ACTION_CDC))
      {
        CleanupGraphics ();
        return EFI_SUCCESS;
      } else {
        TimeoutMs   = 0U;
        LastSeconds = 0xFFFFFFFFU;
        FullRedraw (0xFFFFFFFFU);
      }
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
        RefreshBatteryState ();
        TopDirty = TRUE;
      }
      if (TopDirty) {
        UiRedrawTopBar (&mSurface, &mUiState);
      }
    }
  }
}
