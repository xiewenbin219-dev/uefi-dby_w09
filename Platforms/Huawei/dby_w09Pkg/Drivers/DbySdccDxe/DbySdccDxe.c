/** @file
  DbySdccDxe — 把 DBY-W09 (MatePad 11 / SM8250 kona) 的 SDCC2 控制器注册为
  「非发现型 SDHCI 设备」，交给 EDK2 标准 SD 栈去驱动。

  完整链路：
    DbySdccDxe（本驱动，注册 MMIO）
      → NonDiscoverablePciDeviceDxe（为 MMIO 造出 PCI 配置空间，
          ClassCode = 0x08/0x05 = System Peripheral / SD Host Controller）
      → SdMmcPciHcDxe（按 ClassCode 绑定，操作 SDHCI 寄存器）
      → SdDxe（产出 BlockIo）
      → PartitionDxe + Fat（产出 SimpleFileSystem）

  三个下游模块原来都不在 DXE.inc 里，必须一起加，否则本驱动注册了也没人接。

  ★ 安全设计（这块板的 SDCC 基址填错有真实风险）：
    只注册，不主动写任何 SDHCI 寄存器。寄存器读检查放在 Initialize 回调里，
    那时 MMIO 已经被 NonDiscoverablePciDeviceDxe 映射好，读不会 data abort。
    指纹不合格就返回 EFI_DEVICE_ERROR 让绑定失败，后续的复位/写操作全部不会发生。

  ★ 诊断：本驱动跑在 BDS 之前，ConOut 还没就绪、本机又没串口，所以结果写进
    一个 UEFI 变量 DbySdDiag，由 DbyBootSelector 读出来显示在屏幕上。

  参数来自编译期宏（见 workflow 的 BuildOptions）：
    DBY_SDCC_BASE            SDCC 寄存器基址（真机 0x08804000，来自 dtbo + 主 DTB 双份证据）
    DBY_SDCC_SIZE            寄存器窗口长度（0x1000）
    DBY_SDCC_DMA_COHERENT    1 = 一致 DMA（默认 0，Qualcomm SDCC 通常非一致）
    DBY_SDCC_SLOT_COUNT      同基址下要注册的槽位数（通常 1）

  Copyright (c) 2026. SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Guid/GlobalVariable.h>

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>

#ifndef DBY_SDCC_BASE
#define DBY_SDCC_BASE        0x08804000ULL
#endif
#ifndef DBY_SDCC_SIZE
#define DBY_SDCC_SIZE        0x00001000ULL
#endif
#ifndef DBY_SDCC_DMA_COHERENT
#define DBY_SDCC_DMA_COHERENT 0
#endif
#ifndef DBY_SDCC_SLOT_COUNT
#define DBY_SDCC_SLOT_COUNT  1
#endif

/* ---------------- SDHCI 标准寄存器（我们要读的只有这几个） ---------------- */
#define SDHCI_DMA_ADDRESS      0x00
#define SDHCI_BLOCK_SIZE       0x04
#define SDHCI_BLOCK_COUNT      0x06
#define SDHCI_ARGUMENT         0x08
#define SDHCI_TRANSFER_MODE    0x0C
#define SDHCI_COMMAND          0x0E
#define SDHCI_RESPONSE         0x10
#define SDHCI_BUFFER           0x20
#define SDHCI_PRESENT_STATE    0x24
#define SDHCI_HOST_CONTROL     0x28
#define SDHCI_POWER_CONTROL    0x29
#define SDHCI_CLOCK_CONTROL    0x2C
#define SDHCI_TIMEOUT_CONTROL  0x2E
#define SDHCI_SOFTWARE_RESET   0x2F
#define SDHCI_INT_STATUS       0x30
#define SDHCI_INT_ENABLE       0x34
#define SDHCI_ERR_INT_STATUS   0x38
#define SDHCI_CAPABILITIES     0x40
#define SDHCI_MAX_CURRENT      0x48
#define SDHCI_SLOT_INT_STATUS  0xFC
#define SDHCI_VERSION          0xFE

#define SDHCI_CARD_INSERTED    BIT16       /* PRESENT_STATE bit16 */
#define SDHCI_POWER_ON         BIT0        /* POWER_CONTROL */

#define DIAG_VAR_NAME   L"DbySdDiag"

STATIC CONST CHAR16  *mSdhciTypeName = L"SDHCI(SDCC)";

/**
  把一行结果追加进变量（多次调用会覆盖上一行，我们只在 Initialize 里调一次）。
**/
STATIC
VOID
DbySdccSetDiag (
  IN CONST CHAR16  *Text
  )
{
  EFI_STATUS  Status;

  if (Text == NULL) {
    return;
  }

  Status = gRT->SetVariable (
                  DIAG_VAR_NAME,
                  &gEfiGlobalVariableGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  StrSize (Text),
                  (VOID *)(UINTN)Text
                  );
  DEBUG ((DEBUG_INFO, "DbySdccDxe: diag var -> %r : %s\n", Status, Text));
}

/**
  在 PciIo 首次启用时调用。此时 MMIO 已映射，可以安全读寄存器。

  只读不写 —— 任何写操作都留给 SdMmcPciHcDxe，它会在确认设备可用之后才动。
**/
STATIC
EFI_STATUS
EFIAPI
DbySdccInitialize (
  IN  NON_DISCOVERABLE_DEVICE  *This
  )
{
  UINTN   Base;
  UINT32  Caps;
  UINT32  Ver;
  UINT32  MaxCur;
  UINT32  Present;
  UINT8   SlotType;
  UINT8   SdSpecVer;
  UINT8   BaseClkHz;
  BOOLEAN Ok;
  CHAR16  Msg[240];

  Base = (UINTN)DBY_SDCC_BASE;

  Caps    = MmioRead32 (Base + SDHCI_CAPABILITIES);
  Ver     = MmioRead32 (Base + SDHCI_VERSION) & 0xFFFF;
  MaxCur  = MmioRead32 (Base + SDHCI_MAX_CURRENT);
  Present = MmioRead32 (Base + SDHCI_PRESENT_STATE);

  SlotType  = (UINT8)((Caps >> 30) & 0x3);   /* 0=removable 1=embedded 2=shared */
  SdSpecVer = (UINT8)((Caps >> 16) & 0xFF);
  BaseClkHz = (UINT8)((Caps >> 8) & 0xFF);

  //
  // 寄存器指纹校验：三条同时成立才认为这里真是 SDHCI
  //   ① CAPABILITIES 不能是全 0（未映射/读不到）也不能是全 F（总线浮空）
  //   ② VERSION 高 8 位（SD Host Controller Spec Version）落在 0x02..0x05
  //   ③ MAX_CURRENT 不能是全 F
  //
  Ok = TRUE;
  if ((Caps == 0) || (Caps == 0xFFFFFFFF)) {
    Ok = FALSE;
  }

  if ((Ver >> 8) < 0x02 || (Ver >> 8) > 0x05) {
    Ok = FALSE;
  }

  if (MaxCur == 0xFFFFFFFF) {
    Ok = FALSE;
  }

  UnicodeSPrint (
    Msg,
    sizeof (Msg),
    L"base=0x%08x caps=0x%08x ver=0x%04x cur=0x%08x present=0x%08x ok=%d%s",
    (UINT32)Base,
    Caps,
    Ver,
    MaxCur,
    Present,
    Ok ? 1 : 0,
    ((Present & SDHCI_CARD_INSERTED) != 0) ? L" CARD" : L" NOCARD"
    );
  DbySdccSetDiag (Msg);

  DEBUG ((
    DEBUG_INFO,
    "DbySdccDxe: slottype=%d sdspecver=0x%02x baseclk=%d MHz\n",
    (UINT32)SlotType,
    (UINT32)SdSpecVer,
    (UINT32)BaseClkHz
    ));

  if (!Ok) {
    DEBUG ((DEBUG_ERROR, "DbySdccDxe: SDHCI fingerprint check FAILED, refuse to bind\n"));
    return EFI_DEVICE_ERROR;
  }

  DEBUG ((DEBUG_INFO, "DbySdccDxe: device enabled (%s)\n", mSdhciTypeName));
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
DbySdccDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Handle;
  UINTN       Index;
  UINTN       Base;
  UINTN       Size;
  CHAR16      Msg[160];

  Base = (UINTN)DBY_SDCC_BASE;
  Size = (UINTN)DBY_SDCC_SIZE;

  if (Size == 0) {
    DbySdccSetDiag (L"DbySdccDxe: DBY_SDCC_SIZE is zero");
    return EFI_INVALID_PARAMETER;
  }

  UnicodeSPrint (
    Msg,
    sizeof (Msg),
    L"DbySdccDxe: registering @0x%08x size=0x%x slots=%d",
    (UINT32)Base,
    (UINT32)Size,
    (UINT32)DBY_SDCC_SLOT_COUNT
    );
  DbySdccSetDiag (Msg);

  for (Index = 0; Index < (UINTN)DBY_SDCC_SLOT_COUNT; Index++) {
    Handle = NULL;
    Status = RegisterNonDiscoverableMmioDevice (
#if DBY_SDCC_DMA_COHERENT
               NonDiscoverableDeviceTypeSdhci,
               NonDiscoverableDeviceDmaTypeCoherent,
#else
               NonDiscoverableDeviceTypeSdhci,
               NonDiscoverableDeviceDmaTypeNonCoherent,
#endif
               DbySdccInitialize,
               &Handle,
               1,
               Base + Index * Size,
               Size
               );
    if (EFI_ERROR (Status)) {
      UnicodeSPrint (
        Msg,
        sizeof (Msg),
        L"DbySdccDxe: RegisterNonDiscoverableMmioDevice FAILED %r",
        Status
        );
      DbySdccSetDiag (Msg);
      return Status;
    }
  }

  UnicodeSPrint (Msg, sizeof (Msg), L"DbySdccDxe: registered OK, waiting for SdMmcPciHcDxe");
  DbySdccSetDiag (Msg);

  return EFI_SUCCESS;
}
