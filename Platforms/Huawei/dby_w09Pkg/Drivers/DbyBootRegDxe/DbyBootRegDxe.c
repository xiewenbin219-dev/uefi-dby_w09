/** @file
  DbyBootRegDxe: 把 DbyBootSelector 应用登记成 BootOrder 第一项。

  设计完全照 UniXNUPkg/Driver/UniXNUDxe 的做法：
    - 只用标准 UEFI 变量（Boot#### / BootOrder），不依赖 UefiBootManagerLib
    - 自己是独立 DXE_DRIVER，在 DXE 阶段跑完，早于 BDS
    - 不挂在 PlatformBootManager 的任何回调上
      （挂 AfterConsole/BeforeConsole 都踩过坑：MsBootOptionsLib 会抢在前面注册，
        且 BeforeConsole 阶段 ConOut 未就绪、失败时屏幕上完全看不到）

  Copyright (c) 2026. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>

#include <Guid/GlobalVariable.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/LoadedImage.h>

#define OPTION_ATTRIBUTES  (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

//
// 必须与 DbyBootSelector.inf 的 FILE_GUID 完全一致
//
STATIC CONST EFI_GUID  mDbyBootSelectorFileGuid = {
  0x5E8A31C7, 0x9B04, 0x4D62, { 0x8F, 0x1A, 0x3C, 0x7E, 0x92, 0xB5, 0xD6, 0x08 }
};

STATIC CONST CHAR16  mDescription[] = L"Dby Boot Selector";
STATIC CONST CHAR16  mMarker[]      = L"dby:bootselector";

STATIC
BOOLEAN
FvHasFile (
  IN EFI_HANDLE      Handle,
  IN CONST EFI_GUID  *File
  )
{
  EFI_FIRMWARE_VOLUME2_PROTOCOL  *Fv;
  EFI_FV_FILETYPE                Type;
  EFI_FV_FILE_ATTRIBUTES         Attributes;
  UINT32                         AuthStatus;
  UINTN                          Size;

  if (EFI_ERROR (gBS->HandleProtocol (Handle, &gEfiFirmwareVolume2ProtocolGuid, (VOID **)&Fv))) {
    return FALSE;
  }

  //
  // ReadFile 的四个出参一个都不能传 NULL（见 BootManager.c 里那段踩坑记录）
  //
  return !EFI_ERROR (Fv->ReadFile (Fv, File, NULL, &Size, &Type, &Attributes, &AuthStatus));
}

//
// 找应用文件的 DevicePath：优先自己所在的 FV，再退化为遍历所有 FV。
//
STATIC
EFI_DEVICE_PATH_PROTOCOL *
FindApplication (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_LOADED_IMAGE_PROTOCOL          *Loaded;
  EFI_HANDLE                          Fv;
  EFI_HANDLE                         *Handles;
  UINTN                               Count;
  UINTN                               Index;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH   Node;

  Fv = NULL;

  if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)) &&
      FvHasFile (Loaded->DeviceHandle, &mDbyBootSelectorFileGuid))
  {
    Fv = Loaded->DeviceHandle;
  }

  if (Fv == NULL) {
    Handles = NULL;
    Count   = 0;
    if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &Count, &Handles))) {
      for (Index = 0; (Index < Count) && (Fv == NULL); Index++) {
        if (FvHasFile (Handles[Index], &mDbyBootSelectorFileGuid)) {
          Fv = Handles[Index];
        }
      }

      FreePool (Handles);
    }
  }

  if ((Fv == NULL) || (DevicePathFromHandle (Fv) == NULL)) {
    return NULL;
  }

  EfiInitializeFwVolDevicepathNode (&Node, &mDbyBootSelectorFileGuid);
  return AppendDevicePathNode (DevicePathFromHandle (Fv), (EFI_DEVICE_PATH_PROTOCOL *)&Node);
}

//
// 按 UEFI 2.x 规范 3.1.3 手工序列化 EFI_LOAD_OPTION：
//   UINT32 Attributes | UINT16 FilePathListLength | CHAR16 Description[] | DevicePath | OptionalData[]
//
STATIC
VOID *
BuildLoadOption (
  IN  EFI_DEVICE_PATH_PROTOCOL  *Path,
  OUT UINTN                     *Size
  )
{
  UINTN  PathSize;
  UINT8  *Option;
  UINT8  *P;

  PathSize = GetDevicePathSize (Path);
  *Size    = sizeof (UINT32) + sizeof (UINT16) + sizeof (mDescription) + PathSize + sizeof (mMarker);

  Option = AllocateZeroPool (*Size);
  if (Option == NULL) {
    return NULL;
  }

  P = Option;
  WriteUnaligned32 ((UINT32 *)P, (UINT32)LOAD_OPTION_ACTIVE);
  P += sizeof (UINT32);
  WriteUnaligned16 ((UINT16 *)P, (UINT16)PathSize);
  P += sizeof (UINT16);
  CopyMem (P, mDescription, sizeof (mDescription));
  P += sizeof (mDescription);
  CopyMem (P, Path, PathSize);
  P += PathSize;
  CopyMem (P, mMarker, sizeof (mMarker));

  return Option;
}

EFI_STATUS
EFIAPI
DbyBootRegDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL *Path;
  VOID                     *Option;
  UINTN                     OptionSize;
  UINT16                   *Order;
  UINTN                     OrderSize;
  UINT16                   *NewOrder;
  UINTN                     Index;
  UINTN                     Out;
  UINT16                    Number;
  CHAR16                    Name[sizeof ("Boot####")];
  VOID                     *Existing;
  UINTN                     ExistingSize;
  BOOLEAN                   Found;

  Path = FindApplication (ImageHandle);
  if (Path == NULL) {
    DEBUG ((DEBUG_ERROR, "DbyBootRegDxe: DbyBootSelector.efi not found in any FV\n"));
    return EFI_NOT_FOUND;
  }

  Option = BuildLoadOption (Path, &OptionSize);
  FreePool (Path);
  if (Option == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Order     = NULL;
  OrderSize = 0;
  GetEfiGlobalVariable2 (EFI_BOOT_ORDER_VARIABLE_NAME, (VOID **)&Order, &OrderSize);

  //
  // 已存在完全相同的 Boot#### 就复用它的编号，否则取最小空闲号
  //
  Found  = FALSE;
  Number = 0;
  for (Index = 0; (Index < OrderSize / sizeof (UINT16)) && !Found; Index++) {
    UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Order[Index]);
    Existing = NULL;
    if (!EFI_ERROR (GetEfiGlobalVariable2 (Name, &Existing, &ExistingSize))) {
      Found = (ExistingSize == OptionSize) && (CompareMem (Existing, Option, OptionSize) == 0);
      if (Found) {
        Number = Order[Index];
      }

      FreePool (Existing);
    }
  }

  if (!Found) {
    for (Number = 0; Number < 0xFFFF; Number++) {
      UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Number);
      Existing = NULL;
      if (EFI_ERROR (GetEfiGlobalVariable2 (Name, &Existing, &ExistingSize))) {
        break;
      }

      FreePool (Existing);
    }

    Status = gRT->SetVariable (Name, &gEfiGlobalVariableGuid, OPTION_ATTRIBUTES, OptionSize, Option);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "DbyBootRegDxe: cannot write %s: %r\n", Name, Status));
      FreePool (Option);
      if (Order != NULL) {
        FreePool (Order);
      }

      return Status;
    }

    DEBUG ((DEBUG_INFO, "DbyBootRegDxe: created %s\n", Name));
  }

  FreePool (Option);

  //
  // BootOrder = Number 打头，其余保持原序
  //
  NewOrder = AllocatePool (OrderSize + sizeof (UINT16));
  if (NewOrder == NULL) {
    if (Order != NULL) {
      FreePool (Order);
    }

    return EFI_OUT_OF_RESOURCES;
  }

  NewOrder[0] = Number;
  Out         = 1;
  for (Index = 0; Index < OrderSize / sizeof (UINT16); Index++) {
    if (Order[Index] != Number) {
      NewOrder[Out++] = Order[Index];
    }
  }

  Status = gRT->SetVariable (
                  EFI_BOOT_ORDER_VARIABLE_NAME,
                  &gEfiGlobalVariableGuid,
                  OPTION_ATTRIBUTES,
                  Out * sizeof (UINT16),
                  NewOrder
                  );
  DEBUG ((DEBUG_INFO, "DbyBootRegDxe: Boot%04x first in BootOrder: %r\n", Number, Status));

  FreePool (NewOrder);
  if (Order != NULL) {
    FreePool (Order);
  }

  return Status;
}
