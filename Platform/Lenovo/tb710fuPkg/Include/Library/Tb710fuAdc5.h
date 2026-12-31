/** @file
  PM8550B ADC5 conversion for the ESP menu and the charger diagnostics.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef TB710FU_ADC5_H
#define TB710FU_ADC5_H

#include <Library/PcdLib.h>
#include <Library/TimerLib.h>
#include <Library/Tb710fuPmicLib.h>

// The SDAM belongs to PMK8550 (SID 0). Its target is PM8550B (SID 7).
#define ADC5_HS                  0x45U
#define ADC5_HS_READY            0x01U
#define ADC5_STATUS1             0x46U
#define ADC5_STATUS1_EOC         BIT0
#define ADC5_STATUS1_FAULT       BIT7
#define ADC5_EOC_STS             0x4AU
#define ADC5_EOC_CH0             BIT0
#define ADC5_EOC_CLR             0x4BU
#define ADC5_CONV_ERR_CLR        0x4EU
#define ADC5_SID_REG             0x4FU
#define ADC5_PERPH_CH            0x50U
#define ADC5_CONFIG_LEN          7U
#define ADC5_DATA0               0x5CU
#define ADC5_CONV_REQ            0xE5U
#define ADC5_CONV_REQ_BIT        BIT0
#define ADC5_USB_SNS_V_16        0x11U

// PBS handles a status acknowledgement as a separate mailbox operation.
// A write to EOC_CLR alone does not consume the old sample. PERPH_CH=0
// followed by CONV_REQ=1 clears status without starting a conversion.
STATIC
EFI_STATUS
Adc5PostClear (
  IN UINT8   SdamSid,
  IN UINT16  Base,
  IN UINT8   ClearReg
  )
{
  EFI_STATUS  Status;

  Status = Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ClearReg), BIT0);
  if (!EFI_ERROR (Status)) {
    Status = Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_PERPH_CH), 0);
  }
  if (!EFI_ERROR (Status)) {
    Status = Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_CONV_REQ), ADC5_CONV_REQ_BIT);
  }
  return Status;
}

typedef enum {
  Adc5Prepare,       // drain a previous user's channel 0 result, if any
  Adc5Converted,     // our immediate conversion must have completed
  Adc5Cleared,       // PBS must have consumed our acknowledgement
  Adc5MailboxIdle    // no command pending before restoring shared fields
} ADC5_PHASE;

STATIC
EFI_STATUS
Adc5WaitFresh (
  IN UINT8       SdamSid,
  IN UINT16      Base,
  IN ADC5_PHASE  Phase
  )
{
  EFI_STATUS  Status;
  UINT8       Value;
  UINTN       Poll;
  BOOLEAN     Idle    = FALSE;
  BOOLEAN     Convert = (Phase == Adc5Converted);

  // A slow conversion can be retried by the PMIC for hundreds of ms.
  // Give it 50 ms here and leave the picker interactive on timeout.
  // A handshake or acknowledgement gets the normal 15 ms budget.
  for (Poll = 0; Poll < (Convert ? 50U : 150U); Poll++) {
    Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_HS), &Value);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Idle = (Value == ADC5_HS_READY);
    if (Idle) {
      Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_CONV_REQ), &Value);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      Idle = (Value == 0);
    }
    if (Idle) {
      if (Phase == Adc5MailboxIdle) {
        return EFI_SUCCESS;
      }
      Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_STATUS1), &Value);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      if ((Value & ADC5_STATUS1_FAULT) != 0) {
        Status = Adc5PostClear (SdamSid, Base, ADC5_CONV_ERR_CLR);
        return EFI_ERROR (Status) ? Status : EFI_PROTOCOL_ERROR;
      }
      // STATUS1.EOC may refer to a different channel. Only CH0 belongs
      // to the immediate conversion. Preserve all other channels.
      Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_EOC_STS), &Value);
      if (EFI_ERROR (Status)) {
        return Status;
      }
      if (((Value & ADC5_EOC_CH0) != 0) == Convert) {
        return EFI_SUCCESS;
      }
      if (Phase == Adc5Prepare) {
        Status = Adc5PostClear (SdamSid, Base, ADC5_EOC_CLR);
        if (EFI_ERROR (Status)) {
          return Status;
        }
        Phase = Adc5Cleared;
        Idle  = FALSE;
      }
    }
    MicroSecondDelay (Convert ? 1000U : 100U);
  }
  if (!Idle) {
    return EFI_NOT_READY;
  }
  return Convert ? EFI_TIMEOUT : EFI_NO_RESPONSE;
}

STATIC
EFI_STATUS
Adc5Start (
  IN UINT8        SdamSid,
  IN UINT16       Base,
  IN CONST UINT8  *Config
  )
{
  EFI_STATUS  Status;

  // Re-arm all seven configuration bytes, including PERPH_CH, every time.
  Status = Tb710fuPmicWrite16 (SdamSid, (UINT16)(Base + ADC5_SID_REG), (UINT16)(Config[0] | (Config[1] << 8)));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = Tb710fuPmicWrite16 (SdamSid, (UINT16)(Base + ADC5_SID_REG + 2), (UINT16)(Config[2] | (Config[3] << 8)));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = Tb710fuPmicWrite16 (SdamSid, (UINT16)(Base + ADC5_SID_REG + 4), (UINT16)(Config[4] | (Config[5] << 8)));
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_SID_REG + 6), Config[6]);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  return Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_CONV_REQ), ADC5_CONV_REQ_BIT);
}

// The Android ADC5 Gen3 voltage scale assumes absolute calibration.
// Index is relative to SID (0x4f). Leave every unrelated bit untouched.
STATIC CONST struct {
  UINT8  Index;
  UINT8  Mask;
  UINT8  Bits;
} mAdc5FreshFields[] = {
  { 3, 0x3C, 0x28 }, // 0x52: absolute calibration, 1360-sample decimation
  { 4, 0x87, 0x80 }, // 0x53: fast averaging enabled, one sample
  { 6, 0x0F, 0x00 }  // 0x55: minimum settling time (15 us)
};

// The installed battery DXE inherits these fields and uses a different
// scale. Restore only the changed bits without posting another request.
STATIC
EFI_STATUS
Adc5RestoreFields (
  IN UINT8        SdamSid,
  IN UINT16       Base,
  IN CONST UINT8  *Saved
  )
{
  EFI_STATUS  Result = EFI_SUCCESS;
  EFI_STATUS  Status;
  UINTN       Field;
  UINT16      Addr;
  UINT8       Mask;
  UINT8       Value;
  UINT8       Original;

  for (Field = 0; Field < ARRAY_SIZE (mAdc5FreshFields); Field++) {
    Mask     = mAdc5FreshFields[Field].Mask;
    Original = Saved[Field] & Mask;
    if (Original == mAdc5FreshFields[Field].Bits) {
      continue;
    }
    Status = Adc5WaitFresh (SdamSid, Base, Adc5MailboxIdle);
    if (EFI_ERROR (Status)) {
      return Status;
    }
    Addr = (UINT16)(Base + ADC5_SID_REG + mAdc5FreshFields[Field].Index);
    Status = Tb710fuPmicRead8 (SdamSid, Addr, &Value);
    if (!EFI_ERROR (Status) && ((Value & Mask) != Original)) {
      Status = Tb710fuPmicWrite8 (SdamSid, Addr, (UINT8)((Value & ~Mask) | Original));
    }
    if (EFI_ERROR (Status) && !EFI_ERROR (Result)) {
      Result = Status;
    }
  }
  return Result;
}

STATIC
EFI_STATUS
Adc5ReadChannelAt (
  IN  UINT8   SdamSid,
  IN  UINT16  Base,
  IN  UINT8   TargetSid,
  IN  UINT8   Channel,
  IN  BOOLEAN Fresh,
  OUT UINT16  *Code
  )
{
  EFI_STATUS  Status;
  UINT8       Config[ADC5_CONFIG_LEN];
  UINT8       Saved[ARRAY_SIZE (mAdc5FreshFields)];
  UINTN       Field;
  UINT8       Value;
  UINTN       Index;
  UINTN       Poll;
  UINTN       Pass;
  UINT16      Sample;

  if (Fresh) {
    Status = Adc5WaitFresh (SdamSid, Base, Adc5Prepare);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  } else {
    // Keep the legacy diagnostic/DXE path and its single conversion.
    for (Poll = 0; Poll < 150; Poll++) {
      Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_HS), &Value);
      if (!EFI_ERROR (Status) && (Value == ADC5_HS_READY)) {
        break;
      }
      MicroSecondDelay (100);
    }
    if (Poll == 150) {
      return EFI_TIMEOUT;
    }
  }

  // Keep the board settings when switching the target and channel.
  for (Index = 0; Index < ADC5_CONFIG_LEN; Index++) {
    Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_SID_REG + Index), &Config[Index]);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }
  Config[0] = TargetSid & 0x0F;          // 被采样通道所属 PMIC SID（PM8550B = 7）
  Config[1] = 0x80;                      // CHAN_CONV_REQ
  Config[2] = 0x01;                      // TIME_IMMEDIATE
  Config[5] = Channel;                   // ADC_CH_SEL_CTL
  if (Fresh) {
    for (Field = 0; Field < ARRAY_SIZE (mAdc5FreshFields); Field++) {
      Index = mAdc5FreshFields[Field].Index;
      Saved[Field] = Config[Index];
      Config[Index] = (UINT8)((Config[Index] & ~mAdc5FreshFields[Field].Mask) |
                              mAdc5FreshFields[Field].Bits);
    }
  } else {
    if ((Config[3] & 0x30) == 0) {
      Config[3] |= 0x08;                   // Keep the board's decimation default.
    }
    Config[4] |= 0x80;                     // FAST_AVG enable
    Config[6] &= 0x0F;
  }

  // Discard the first result after switching the mux. Do not expose either
  // reading until both conversions and both acknowledgements have succeeded.
  for (Pass = 0; Pass < (Fresh ? 2U : 1U); Pass++) {
    Status = Adc5Start (SdamSid, Base, Config);
    if (EFI_ERROR (Status)) {
      break;
    }
    if (Fresh) {
      Status = Adc5WaitFresh (SdamSid, Base, Adc5Converted);
      if (EFI_ERROR (Status)) {
        break;
      }
    } else {
      for (Poll = 0; Poll < 500; Poll++) {
        Status = Tb710fuPmicRead8 (SdamSid, (UINT16)(Base + ADC5_STATUS1), &Value);
        if (!EFI_ERROR (Status) && ((Value & ADC5_STATUS1_EOC) != 0)) {
          break;
        }
        MicroSecondDelay (1000);
      }
      if (Poll == 500) {
        Status = EFI_TIMEOUT;
        break;
      }
    }
    Status = Tb710fuPmicRead16 (SdamSid, (UINT16)(Base + ADC5_DATA0), &Sample);
    if (EFI_ERROR (Status)) {
      break;
    }
    if (!Fresh) {
      (VOID)Tb710fuPmicWrite8 (SdamSid, (UINT16)(Base + ADC5_EOC_CLR), ADC5_STATUS1_EOC);
      break;
    }
    Status = Adc5PostClear (SdamSid, Base, ADC5_EOC_CLR);
    if (EFI_ERROR (Status)) {
      break;
    }
    Status = Adc5WaitFresh (SdamSid, Base, Adc5Cleared);
    if (EFI_ERROR (Status)) {
      break;
    }
    if ((Channel == ADC5_USB_SNS_V_16) && (Sample > 0x70E4U)) {
      Status = EFI_COMPROMISED_DATA;
      break;
    }
  }
  if (Fresh) {
    EFI_STATUS Restore = Adc5RestoreFields (SdamSid, Base, Saved);
    if (!EFI_ERROR (Status)) {
      Status = Restore;
    }
  }
  if (!EFI_ERROR (Status)) {
    *Code = Sample;
  }
  return Status;
}

STATIC
EFI_STATUS
Adc5ReadChannel (
  IN  UINT8   Channel,
  IN  BOOLEAN Fresh,
  OUT UINT16  *Code
  )
{
  EFI_STATUS  Status;
  UINT8       SdamSid;
  UINT8       TargetSid;
  UINT16      Base;

  SdamSid   = (UINT8)PcdGet8 (PcdAdc5Sid);
  TargetSid = (UINT8)PcdGet8 (PcdPmicChargerSid);
  Base      = (UINT16)PcdGet16 (PcdAdc5Base);

  Status = Adc5ReadChannelAt (SdamSid, Base, TargetSid, Channel, Fresh, Code);
  // Only SDAM0 reserves channel 0 for immediate conversions. Do not
  // acknowledge the thermal monitor at SDAM1 for a boot decision.
  if (!Fresh && EFI_ERROR (Status) && (Base == 0x9000U)) {
    Status = Adc5ReadChannelAt (SdamSid, 0x9100U, TargetSid, Channel, Fresh, Code);
  }
  return Status;
}

/** ADC5 Gen3 code -> microvolts, per qcom_vadc_scale_hw_calib_current():
 *  vref = 1875 mV, full_scale_code_volt = 0x70E4 (28900).
**/
STATIC
UINT32
AdcCodeToMicrovolts (
  IN UINT16  Raw
  )
{
  return (UINT32)(((UINT64)Raw * 1875000ULL) / 0x70E4ULL);
}

#endif
