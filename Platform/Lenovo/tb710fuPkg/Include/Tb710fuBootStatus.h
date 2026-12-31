/** @file
  Read-only Qualcomm boot_a/boot_b status. ABL owns the retry counter.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef TB710FU_BOOT_STATUS_H_
#define TB710FU_BOOT_STATUS_H_

#include "Tb710fuBoard.h"

typedef struct {
  UINTN    Matches;
  BOOLEAN  Active;
  BOOLEAN  Successful;
  BOOLEAN  Unbootable;
  UINT8    Tries;
} TB710FU_BOOT_STATUS;

STATIC inline
VOID
Tb710fuObserveBoot (
  IN OUT TB710FU_BOOT_STATUS  *Status,
  IN     UINT64               Attributes
  )
{
  Status->Matches++;
  Status->Active     = (Attributes & TB710FU_AB_ATTR_SLOT_ACTIVE) != 0;
  Status->Successful = (Attributes & TB710FU_AB_ATTR_SUCCESSFUL) != 0;
  Status->Unbootable = (Attributes & TB710FU_AB_ATTR_UNBOOTABLE) != 0;
  Status->Tries      = (UINT8)((Attributes & TB710FU_AB_ATTR_RETRY_MASK) >> 51);
}

// Never interpret a successful slot's retained retry bits as a boot budget.
// Only a unique, explicitly active boot_a entry can stop the existing timer.
STATIC inline
BOOLEAN
Tb710fuHoldForAndroid (
  IN CONST TB710FU_BOOT_STATUS  *BootA
  )
{
  return (BootA->Matches == 1) && BootA->Active && (!BootA->Successful || BootA->Unbootable);
}

#endif
