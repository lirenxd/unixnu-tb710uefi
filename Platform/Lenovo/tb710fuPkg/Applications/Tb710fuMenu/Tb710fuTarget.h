// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_TARGET_H_
#define TB710FU_TARGET_H_

#include <Uefi.h>
#include <Protocol/SimpleFileSystem.h>

#if TB710FU_MACOS
#define TB_TARGET_LABEL  L"macOS"
#define TB_TARGET_NAME   "macos"
#define TB_TARGET_PATH   L"\\EFI\\UniXNU\\unixnu.toml"
#else
#define TB_TARGET_LABEL  L"Linux"
#define TB_TARGET_NAME   "linux"
#define TB_TARGET_PATH   L"\\EFI\\BOOT\\BOOTAA64.EFI"
#endif

#define TB_ANDROID_PATH  L"\\EFI\\TB710FU\\ANDROID.IMG"

#if TB710FU_RAM_GIB == 12
#define TB_RAM_LABEL  "12"
#elif TB710FU_RAM_GIB == 8
#define TB_RAM_LABEL  "8"
#else
#error Unsupported TB710FU RAM profile
#endif

EFI_HANDLE Tb710fuBootVolume (VOID);
EFI_STATUS Tb710fuOpenPayload (EFI_HANDLE Volume, CHAR16 *Path, EFI_FILE_PROTOCOL **File, UINT64 *Size);
BOOLEAN Tb710fuPayloadPresent (EFI_HANDLE Volume, CHAR16 *Path);
BOOLEAN Tb710fuTargetReady (EFI_HANDLE Volume, INTN *Timeout OPTIONAL);
EFI_STATUS Tb710fuStartTarget (EFI_HANDLE Volume);

#endif
