/** @file
  Only the selected secondary OS is linked into the menu. The ESP build
  stays on the filesystem from which MENU.EFI was loaded.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "Tb710fuTarget.h"
#include <Guid/FileInfo.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/LoadedImage.h>
#if TB710FU_MACOS
#include <Library/UniXNULib.h>
#include <Protocol/UniXNULoader.h>
#endif

EFI_HANDLE
Tb710fuBootVolume (VOID)
{
  EFI_LOADED_IMAGE_PROTOCOL *Self;
  if (EFI_ERROR (gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Self))) {
    return NULL;
  }
  return Self->DeviceHandle;
}

EFI_STATUS
Tb710fuOpenPayload (
  EFI_HANDLE Volume,
  CHAR16 *Path,
  EFI_FILE_PROTOCOL **File,
  UINT64 *Size
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL *Root;
  EFI_STATUS Status;
  EFI_FILE_INFO *Info;
  UINTN Bytes = 0;

  *File = NULL;
  if ((Volume == NULL) ||
      EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
      EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
    return EFI_NOT_FOUND;
  }
  Status = Root->Open (Root, File, Path, EFI_FILE_MODE_READ, 0);
  Root->Close (Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = (*File)->GetInfo (*File, &gEfiFileInfoGuid, &Bytes, NULL);
  if ((Status != EFI_BUFFER_TOO_SMALL) || (Bytes < SIZE_OF_EFI_FILE_INFO) || (Bytes > 4096)) {
    Status = EFI_LOAD_ERROR;
  } else {
    Info = AllocatePool (Bytes);
    Status = EFI_OUT_OF_RESOURCES;
    if (Info != NULL) {
      Status = (*File)->GetInfo (*File, &gEfiFileInfoGuid, &Bytes, Info);
      if (!EFI_ERROR (Status)) {
        if ((Bytes < SIZE_OF_EFI_FILE_INFO) || ((Info->Attribute & EFI_FILE_DIRECTORY) != 0) ||
            (Info->FileSize == 0)) {
          Status = EFI_LOAD_ERROR;
        } else {
          *Size = Info->FileSize;
        }
      }
      FreePool (Info);
    }
  }
  if (EFI_ERROR (Status)) {
    (*File)->Close (*File);
    *File = NULL;
  }
  return Status;
}

BOOLEAN
Tb710fuPayloadPresent (EFI_HANDLE Volume, CHAR16 *Path)
{
  EFI_FILE_PROTOCOL *File;
  UINT64 Size;
  if (EFI_ERROR (Tb710fuOpenPayload (Volume, Path, &File, &Size))) {
    return FALSE;
  }
  File->Close (File);
  return TRUE;
}

BOOLEAN
Tb710fuTargetReady (EFI_HANDLE Volume, INTN *Timeout OPTIONAL)
{
#if TB710FU_MACOS
  UNIXNU_LOADER_PROTOCOL *Loader;
  if (EFI_ERROR (gBS->LocateProtocol (&gUniXNULoaderProtocolGuid, NULL, (VOID **)&Loader)) ||
      (Loader == NULL) || (Loader->Boot == NULL) ||
      ((Loader->Revision != UNIXNU_LOADER_REVISION_1) && (Loader->Revision != UNIXNU_LOADER_REVISION))) {
    return FALSE;
  }
  if (EFI_ERROR (UniXNUCheckXnu (Volume, Timeout))) {
    return FALSE;
  }
#endif
  return Tb710fuPayloadPresent (Volume, TB_TARGET_PATH);
}

EFI_STATUS
Tb710fuStartTarget (EFI_HANDLE Volume)
{
  EFI_STATUS Status;
  if (!Tb710fuTargetReady (Volume, NULL)) {
    return EFI_NOT_FOUND;
  }
#if TB710FU_MACOS
  Status = UniXNUStartXnu (gImageHandle, Volume);
#else
  EFI_HANDLE Image = NULL;
  EFI_DEVICE_PATH_PROTOCOL *Dp = FileDevicePath (Volume, TB_TARGET_PATH);
  if (Dp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Status = gBS->LoadImage (FALSE, gImageHandle, Dp, NULL, 0, &Image);
  FreePool (Dp);
  if (!EFI_ERROR (Status)) {
    Status = gBS->StartImage (Image, NULL, NULL);
  }
#endif
  // The selected OS has returned control. Keep the menu running even on
  // EFI_SUCCESS, otherwise the ESP launcher could choose another target.
  return EFI_ERROR (Status) ? Status : EFI_ABORTED;
}
