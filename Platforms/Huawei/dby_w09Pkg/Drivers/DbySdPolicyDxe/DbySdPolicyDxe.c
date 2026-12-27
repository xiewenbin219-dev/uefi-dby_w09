// SPDX-License-Identifier: BSD-2-Clause-Patent
// The host driver caches this interface across boot selector invocations.
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/NonDiscoverableDevice.h>
#include <Protocol/SdMmcOverride.h>
#include <Guid/NonDiscoverableDevice.h>

#ifndef DBY_APP_SDCC_BASE
#define DBY_APP_SDCC_BASE        0x08804000ULL
#endif
#ifndef DBY_APP_SDCC_SIZE
#define DBY_APP_SDCC_SIZE        0x00001000ULL
#endif

STATIC
EFI_HANDLE
DbyFindSdcc2 (EFI_HANDLE *Handles, UINTN Count)
{
  NON_DISCOVERABLE_DEVICE *Dev;
  EFI_ACPI_ADDRESS_SPACE_DESCRIPTOR *Res;
  UINTN Index;

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEdkiiNonDiscoverableDeviceProtocolGuid,
                                        (VOID **)&Dev)) || Dev == NULL || Dev->Type == NULL ||
        !CompareGuid (Dev->Type, &gEdkiiNonDiscoverableSdhciDeviceGuid)) {
      continue;
    }
    Res = Dev->Resources;
    if (Res != NULL && Res->Desc == 0x8A && Res->ResType == 0 &&
        Res->AddrRangeMin == DBY_APP_SDCC_BASE && Res->AddrLen >= DBY_APP_SDCC_SIZE) {
      return Handles[Index];
    }
  }
  return NULL;
}


/**
  把 CAPABILITIES 的 SlotType 从 Removable(0) 改成 Embedded(1)。

  DBY-W09 的卡检测走 GPIO 77，那根线没接到 SDHCI 的卡检测输入上，所以
  PRESENT_STATE bit16 恒为 0。SdMmcPciHcDxe 只有 SlotType==Removable 时才做
  CardDetect 检查，改成 Embedded 就整块跳过，直接发 CMD0/CMD8 由应答定成败。
**/
STATIC
EFI_STATUS
EFIAPI
DbySdOverrideCapability (
  IN     EFI_HANDLE  Controller,
  IN     UINT8       Slot,
  IN OUT VOID        *Capability,
  IN OUT UINT32      *BaseClkFreq
  )
{
  UINT64  *Cap;

  if (Capability == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (DbyFindSdcc2 (&Controller, 1) == NULL) {
    return EFI_SUCCESS;
  }
  Cap  = (UINT64 *)Capability;
  // Keep PIO (no SDMA/ADMA until DMA mapping is validated), but allow the
  // SD Association High-Speed mode. The controller clock is fixed at 50 MHz
  // below, so this is the standard 50-MHz mode and not a UHS/1.8-V mode.
  *Cap &= ~(BIT19 | BIT22 | BIT28 | BIT32 | BIT33 | BIT34);
  *Cap = (*Cap & ~(0x3ULL << 30)) | (1ULL << 30);

  //
  // 与 U-Boot/Linux msm_sdhci 对齐（硬件 CAP=0x3029c8b2，电压/8bit 全 0）：
  //   bit25 Voltage30=1（EDK2 选 3.0V，PowerControl=0x0C|ON）
  //   bit18 BusWidth8=1（U-Boot 的 SDHCI_CAN_DO_8BIT；SD 仍只用 4-bit）
  //   BaseClkFreq=50MHz：DbySdccDxe 把 GCC RCG 固定到 50MHz；
  //   不覆盖的话 EDK2 会用硬件 CAP 里的 200MHz 算分频（差 4 倍）。
  //
  *Cap &= ~((1ULL << 24) | (1ULL << 26) | (0xFFULL << 8));
  *Cap |=  (1ULL << 25) | (1ULL << 18) | (50ULL << 8);
  if (BaseClkFreq != NULL) {
    *BaseClkFreq = 50;
  }

  return EFI_SUCCESS;
}


STATIC EDKII_SD_MMC_OVERRIDE mPolicy = { 1, DbySdOverrideCapability, NULL };

EFI_STATUS
EFIAPI
DbySdPolicyEntry (EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
  return gBS->InstallProtocolInterface (&ImageHandle, &gEdkiiSdMmcOverrideProtocolGuid,
                                       EFI_NATIVE_INTERFACE, &mPolicy);
}
