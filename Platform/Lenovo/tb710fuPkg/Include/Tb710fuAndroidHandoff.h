/** @file
  The DXE driver, resident launcher and external menu share three small records
  in the board's reserved UEFI_Log range. These are not UEFI variables.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef TB710FU_ANDROID_HANDOFF_H
#define TB710FU_ANDROID_HANDOFF_H

#include <Uefi.h>

#define TB_ANDROID_LOAD_ADDR  0x90000000ULL
#define TB_ANDROID_LOAD_MAX   0x2400000U
#define TB_ANDROID_REQ_MAGIC  0x544E4441524F414CULL
#define TB_MENU_PROFILE       (0x5442373100010000ULL | (TB710FU_MACOS << 8) | TB710FU_RAM_GIB)

typedef struct {
  UINT64  Profile;
  UINT64  Dtb;
  UINT64  InitrdStart;
  UINT64  InitrdEnd;
  UINT64  DtbBytes;
  UINT32  DtbCrc;
  UINT32  InitrdCrc;
} TB_ANDROID_HANDOFF;

typedef struct {
  UINT64  Entry;
  UINT64  Dtb;
  UINT64  Magic;
  UINT64  Base;
} TB_ANDROID_REQUEST;

#define TB_HANDOFF  ((TB_ANDROID_HANDOFF *)(UINTN)0x81CE4200ULL)
#define TB_REQUEST  ((TB_ANDROID_REQUEST *)(UINTN)0x81CE4400ULL)

STATIC
BOOLEAN
TbAndroidRangesValid (
  IN UINT64  Dtb,
  IN UINT64  DtbBytes,
  IN UINT64  InitrdStart,
  IN UINT64  InitrdEnd
  )
{
  // Only inspect ABL's low DDR buffers. Reject wrap, overlap with the
  // fixed stock Image destination, and overlapping DTB/initrd buffers.
  return (Dtb >= 0x80000000ULL) && ((Dtb & 7) == 0) &&
         (DtbBytes >= 40) && (DtbBytes <= SIZE_2MB) &&
         (Dtb <= 0x100000000ULL - DtbBytes) &&
         (InitrdStart >= 0x80000000ULL) && (InitrdEnd <= 0x100000000ULL) &&
         (InitrdEnd > InitrdStart) && (InitrdEnd - InitrdStart <= SIZE_128MB) &&
         ((Dtb + DtbBytes <= InitrdStart) || (Dtb >= InitrdEnd)) &&
         ((Dtb + DtbBytes <= TB_ANDROID_LOAD_ADDR) ||
          (Dtb >= TB_ANDROID_LOAD_ADDR + TB_ANDROID_LOAD_MAX)) &&
         ((InitrdEnd <= TB_ANDROID_LOAD_ADDR) ||
          (InitrdStart >= TB_ANDROID_LOAD_ADDR + TB_ANDROID_LOAD_MAX));
}

#endif
