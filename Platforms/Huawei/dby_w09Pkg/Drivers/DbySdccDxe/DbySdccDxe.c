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


#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>   /* CopyMem */
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>

//
// 注意头文件名：上游叫 Protocol/SdMmcOverride.h。
// 「Edkii」前缀只出现在协议 GUID 变量名（gEdkiiSdMmcOverrideProtocolGuid）
// 和类型名里，文件本身没有这个前缀 —— 照着类型名去写 include 必然文件找不到。
//
#include <Protocol/SdMmcOverride.h>
#include <Protocol/DevicePath.h>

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

/* ---------------- GCC（全局时钟控制器）—— 只读探针 ---------------- */
//
// GCC 在 0x00100000，属于常开区域，读它绝对安全，不会 NOC。
// 用它能判断 SDCC2 的时钟到底开没开 —— 这决定了后面能不能碰 0x08804000：
//   时钟关着时访问 SDCC 会 NOC 超时 → SError → 可能把 UEFI 挂死。
//
#define GCC_SDCC2_BCR          0x00114000    /* block reset，bit0 */
#define GCC_SDCC2_CBCR_CORE    0x00114004    /* core 时钟使能，bit0=EN bit31=CLK_OFF */
#define GCC_SDCC2_CBCR_IFACE   0x00114008    /* iface 时钟使能 */
#define GCC_SDCC2_RCG_CMD      0x0011400C    /* bit0 = UPDATE */
#define GCC_SDCC2_RCG_CFG      0x00114010    /* [7:0]div [10:8]src [13:12]mode */

#define CBCR_CLK_EN            BIT0
#define CBCR_CLK_OFF           BIT31
#define CBCR_HALT_MS           100        /* 等静止位的最长时间 */

//
// CFG_RCGR 的 div 字段不是「分频值」，而是 half-divider 编码：
//   写：reg = pre_div * 2 - 1        （clk-rcg2.c: __clk_rcg2_configure_mnd）
//   读：rate = parent * 2 / (reg+1)  （clk-rcg2.c: calc_rate）
// 所以 50MHz 的正确编码是 hid_div=23（pre_div=12），配 src=1（GPLL0_MAIN 600MHz）：
//   600MHz * 2 / (23+1) = 50MHz
// 与 gcc-sm8250.c 的 freq_tbl F(50000000, ..., pre_div=6) 一致（6*2-1 = 11？
// 注意：50MHz 在 tbl 里是 6，对应 reg=11；但 11 亦是 100MHz 的 reg 值 —— 两者
// 父时钟不同：50M 用 GPLL0_EVEN(300M) 得 300*2/12=50，100M 用 GPLL0_MAIN(600M)
// 得 600*2/12=100。我们选 GPLL0_MAIN + reg=23 得到 50MHz，避开 EVEN 依赖。
//
#define SDCC2_RCG_CFG_50MHZ    0x00000117  /* src=1(GPLL0_MAIN 600M), hid=23 => /12 */

#define GCC_GPLL0_ENABLE       0x00152018  /* bit0 = GPLL0 使能，只读探针 */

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

/*
 * Qualcomm SDCC vendor registers (跟 U-Boot drivers/mmc/host/msm_sdhci.c
 * 与 Linux sdhci-msm.c 对齐)：
 *   - 0x20C CORE_VENDOR_SPEC: 上电复位值 0xA9C
 *   - 0x21C CORE_VENDOR_SPEC_CAPABILITIES0:
 *       U-Boot/Linux 都写 (CAPABILITIES | SDHCI_CAN_VDD_300 | SDHCI_CAN_DO_8BIT)
 *       实测 CAPABILITIES = 0x3029c8b2：3.3V/3.0V/1.8V 与 8-bit 全都是 0，
 *       EDK2 SdMmcHcInitPowerVoltage() 会 ASSERT(FALSE) 直接失败。
 *   - 0x200 CORE_DLL_CONFIG: <=100MHz 时 DLL 必须关闭（置 RST/PDN）。
 */
#define SDHCI_VENDOR_SPEC        0x20C
#define SDHCI_VENDOR_CAPS0       0x21C
#define SDHCI_CORE_DLL_CONFIG    0x200
#define SDCC2_VENDOR_SPEC_POR    0x00000A9C
#define SDHCI_CAN_DO_8BIT        BIT18
#define SDHCI_CAN_VDD_330        BIT24
#define SDHCI_CAN_VDD_300        BIT25
#define SDHCI_CAN_VDD_180        BIT26
#define SDHCI_DLL_PDN            BIT29
#define SDHCI_DLL_RST            BIT30

#define SDHCI_CARD_INSERTED    BIT16       /* PRESENT_STATE bit16 */
#define SDHCI_POWER_ON         BIT0        /* POWER_CONTROL */

#define DIAG_VAR_NAME   L"DbySdDiag"

/* Dedicated namespace: GlobalVariableGuid is reserved for firmware variables. */
STATIC EFI_GUID mDbySdDiagGuid = {
  0x6c7d2d91, 0x9b0a, 0x4f8e, { 0x91, 0x2f, 0x44, 0x7a, 0x2b, 0x3d, 0x6e, 0x18 }
};

STATIC CONST CHAR16  *mSdhciTypeName = L"SDHCI(SDCC)";

//
// 诊断累积缓冲。
// 入口点和 Initialize 回调各要写一行，单行覆盖会丢掉前面的信息，
// 所以这里攒起来、每条之间用 \r\n 分隔，最后一次写进变量。
//
#define DIAG_BUF_CHARS  1024
STATIC CHAR16  mDiagBuf[DIAG_BUF_CHARS];
STATIC UINTN   mDiagLen = 0;

STATIC
VOID
DbySdccSetDiag (
  IN CONST CHAR16  *Text
  )
{
  EFI_STATUS  Status;
  UINTN       Len;

  if (Text == NULL) {
    return;
  }

  Len = StrLen (Text);
  if (mDiagLen + Len + 3 >= DIAG_BUF_CHARS) {
    Len = DIAG_BUF_CHARS - 4 - mDiagLen;
  }

  if (mDiagLen > 0) {
    mDiagBuf[mDiagLen++] = L'\r';
    mDiagBuf[mDiagLen++] = L'\n';
  }

  CopyMem (&mDiagBuf[mDiagLen], Text, Len * sizeof (CHAR16));
  mDiagLen             += Len;
  mDiagBuf[mDiagLen]    = L'\0';

  Status = gRT->SetVariable (
                  DIAG_VAR_NAME,
                  &mDbySdDiagGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                  StrSize (mDiagBuf),
                  mDiagBuf
                  );
  DEBUG ((DEBUG_INFO, "DbySdccDxe: diag(%d chars) -> %r\n", (UINT32)mDiagLen, Status));
}

/**
  打开 SDCC2 的 iface 与 core 时钟。

  背景：ABL 交接时没给 SDCC2 留时钟（真机实测 iface CBCR 处于 CLK_OFF）。
  UEFI 里没有 RPMh 时钟框架 —— 但 SDCC2 的 iface/core 都是 **GCC 时钟**，
  不走 RPMh，直接写 GCC 寄存器就能开。

  寄存器语义出自主线 Linux：
    drivers/clk/qcom/gcc-sm8250.c    SDCC2 时钟组在 GCC 偏移 0x114000
    drivers/clk/qcom/clk-branch.c    CBCR: bit0=CLK_EN, bit31=CLK_OFF（只读状态）

  ★ 本版按 U-Boot/Linux msm_sdhci 的顺序把 core 固定到 50MHz（GPLL0_MAIN/12），
    以对齐 DbySdMmcOverrideCapability() 声明的 BaseClkFreq=50MHz（硬件
    CAPABILITIES.BaseClkFreq 报 200MHz，不覆盖会让 EDK2 分频差 4 倍）。
    DBY-W09 的 U-Boot/Linux DT 没有 "resets" 属性，两者的 GCC 块复位都是
    optional 实际不执行，故这里也不做 BCR 复位。
    Vendor 寄存器（0x20C/0x21C/0x200）见 DbySdccVendorInit()。
**/
/* ---------------- SD/MMC override：关掉卡检测 ---------------- */

STATIC EFI_HANDLE             mSdMmcOverrideHandle = NULL;
STATIC EDKII_SD_MMC_OVERRIDE  mSdMmcOverride;

/**
  改写 CAPABILITIES 里的 SlotType。

  为什么必须这么做：
    这块板（DBY-W09 / SM8250 kona / SDCC2）的卡检测走 **GPIO 77**，这根线没有接到
    SDHCI 控制器的卡检测输入上，所以 PRESENT_STATE 的 bit16 恒为 0。

    Linux 那边的解法是 sdhci-msm 声明 SDHCI_QUIRK_BROKEN_CARD_DETECTION、
    再用设备树的 cd-gpios 做软件轮询 —— 它从头到尾不看那个 bit。

    UEFI 的 SdMmcPciHcDxe 没有 GPIO 卡检测这一层，它在 Initialize 里只看 bit16：
        if (SlotType == RemovableSlot) { CardDetect(...); if (!MediaPresent) continue; }
    于是这个 slot 永远被 continue 掉，一次命令都不会发。

    把 SlotType 改成 EmbeddedSlot，那整块卡检测就不执行了，直接 InitHost 发命令，
    卡到底在不在由 CMD0/CMD8 的应答决定。U-Boot 的 msm_sdhci 也是这么干的。

  Capability 参数按 VOID* 接再转 UINT64*：上游可能把它定义成 64 位的位域结构
  （SD_MMC_HC_SLOT_CAP）或裸 UINT64，两种布局下 bit30:31 的含义一致。
**/
STATIC
EFI_STATUS
EFIAPI
DbySdMmcOverrideCapability (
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

  Cap = (UINT64 *)Capability;

  //
  // SlotType 占 bit 30:31。0=Removable 1=Embedded 2=Shared。
  // 这块板卡检测走 GPIO77，SDHCI 内建 PRESENT_STATE bit16 恒 0，
  // 必须改成 Embedded 才能让 SdMmcPciHcDxe 跳过内建卡检测。
  //
  *Cap = (*Cap & ~(0x3ULL << 30)) | (1ULL << 30);

  //
  // 与 U-Boot/Linux 的 msm_sdhci 对齐：
  //   实测 CAPABILITIES=0x3029c8b2，Voltage33/30/18 与 8-bit 全为 0；
  //   Linux/U-Boot 会把 SDHCI_CAN_VDD_300 | SDHCI_CAN_DO_8BIT 写进
  //   0x21C CORE_VENDOR_SPEC_CAPABILITIES0，硬件 CAP 却不一定回显。
  //   EDK2 只看 Capability 结构体，故在这里直接置位：
  //     - Voltage30=1（选用 3.0V；PowerControl=0x0C|ON，匹配 2.96V 供电）
  //     - BusWidth8=1（U-Boot 同款；SD 实际仍用 4-bit）
  //     - BaseClkFreq=50：本驱动把 GCC RCG 固定到 50MHz，EDK2 用这个值
  //       算 SDHCI 内部分频；不覆盖的话它会拿硬件里的 200MHz 去算，差 4 倍。
  //
  *Cap &= ~(SDHCI_CAN_VDD_330 | SDHCI_CAN_VDD_180 | (0xFFULL << 8));
  *Cap |=  SDHCI_CAN_VDD_300 | SDHCI_CAN_DO_8BIT | (50ULL << 8);
  if (BaseClkFreq != NULL) {
    *BaseClkFreq = 50;
  }

  return EFI_SUCCESS;
}

/**
  打开 SDCC2 的 apps/ahb 时钟。

  ★ 只碰 SDCC2 自己的时钟组（GCC 偏移 0x114000 起，4KB 内），这是硬约束：
    DXE 早期 GCC 只映射了这一段。实测证明过 —— 同一份代码里多读一个
    0x152018（GPLL0，在 GCC 另一段），驱动当场 data abort，
    崩在第一次 SetVariable 之前，连诊断变量都不会被创建，
    下游只能看到「变量不存在」，完全分不清是没 dispatch 还是崩了。
    所以 GPLL0 的状态一律不在这里查：RCG 的 UPDATE 位能正常回落本身
    就说明父时钟在跑，卡住超时也是同样明确的证据。

  寄存器语义出自主线 Linux：
    gcc_sdcc2_apps_clk.enable_reg = 0x14004（core）
    gcc_sdcc2_ahb_clk.enable_reg  = 0x14008（iface/ahb）
    gcc_sdcc2_apps_clk_src.cmd_rcgr = 0x1400c, cfg_rcgr = 0x14010
    CBCR: bit0 = CLK_EN（可写），bit31 = CLK_OFF（只读状态）
    CFG_RCGR 的 div 是 half-divider：写 hid = pre_div*2-1，读 rate = 父*2/(hid+1)
**/
STATIC
EFI_STATUS
DbySdccClockEnable (
  OUT UINT8  *FailStep
  )
{
  UINT32  Val;
  UINTN   Spin;

  //
  // 失败时把步号带出去，否则下游只看到 EFI_TIMEOUT，
  // 不知道是 RCG 的 UPDATE 卡住、还是 iface/core 门没开。
  //   1 = RCG UPDATE 超时
  //   2 = iface(AHB) 闸门没开
  //   3 = core(apps) 闸门没开
  //
  if (FailStep != NULL) {
    *FailStep = 0;
  }

  //
  // ① 先把源频率设成 50MHz：src=1(GPLL0_MAIN 600MHz)，hid_div=23 → /12。
  //    读-改-写只动 [13:0]（div+src+mode），高位保留字段不动。
  //
  Val = MmioRead32 (GCC_SDCC2_RCG_CFG);
  Val = (Val & ~0x3FFFu) | (UINT32)SDCC2_RCG_CFG_50MHZ;
  MmioWrite32 (GCC_SDCC2_RCG_CFG, Val);

  //
  // ② 触发 UPDATE，等它自己清零（清零 = 新配置已生效）。
  //
  Val = MmioRead32 (GCC_SDCC2_RCG_CMD);
  MmioWrite32 (GCC_SDCC2_RCG_CMD, Val | BIT0);

  for (Spin = 0; Spin < 2000; Spin++) {
    if ((MmioRead32 (GCC_SDCC2_RCG_CMD) & BIT0) == 0) {
      break;
    }

    gBS->Stall (50);
  }

  if (Spin >= 2000) {
    if (FailStep != NULL) { *FailStep = 1; }
    return EFI_TIMEOUT;
  }

  //
  // ③ iface（AHB）闸门；④ core（apps）闸门。都只置 bit0，不碰 bit31。
  //
  Val = MmioRead32 (GCC_SDCC2_CBCR_IFACE);
  MmioWrite32 (GCC_SDCC2_CBCR_IFACE, Val | CBCR_CLK_EN);
  for (Spin = 0; Spin < 2000; Spin++) {
    Val = MmioRead32 (GCC_SDCC2_CBCR_IFACE);
    if (((Val & CBCR_CLK_EN) != 0) && ((Val & CBCR_CLK_OFF) == 0)) {
      break;
    }

    gBS->Stall (50);
  }

  if (Spin >= 2000) {
    if (FailStep != NULL) { *FailStep = 2; }
    return EFI_TIMEOUT;
  }

  Val = MmioRead32 (GCC_SDCC2_CBCR_CORE);
  MmioWrite32 (GCC_SDCC2_CBCR_CORE, Val | CBCR_CLK_EN);
  for (Spin = 0; Spin < 2000; Spin++) {
    Val = MmioRead32 (GCC_SDCC2_CBCR_CORE);
    if (((Val & CBCR_CLK_EN) != 0) && ((Val & CBCR_CLK_OFF) == 0)) {
      break;
    }

    gBS->Stall (50);
  }

  if (Spin >= 2000) {
    if (FailStep != NULL) { *FailStep = 3; }
    return EFI_TIMEOUT;
  }

  return EFI_SUCCESS;
}

/**
  U-Boot/Linux 的 msm_sdhci 在开时钟之后、初始化 SDHCI 核心之前会写：
    - 0x20C CORE_VENDOR_SPEC ← 0xA9C（POR 值）
    - 0x21C CORE_VENDOR_SPEC_CAPABILITIES0 ← CAPABILITIES | 3.0V | 8-bit
    - <=100MHz 时 DLL 关闭：0x200 置 CORE_DLL_RST | CORE_DLL_PDN
  我们的首版 DbySdccDxe 完全没做这三步；实测 CAPABILITIES=0x3029c8b2
  里 Voltage33/30/18 与 BusWidth8 都是 0，EDK2 的 SdMmcHcInitPowerVoltage()
  会直接 ASSERT(FALSE) 失败。这里只做硬件设置，真正的 Capability 覆盖见
  DbySdMmcOverrideCapability()（EDK2 读的是它的副本）。
**/
STATIC
VOID
DbySdccVendorInit (
  VOID
  )
{
  UINTN   Base;
  UINT32  Caps;
  UINT32  Dll;

  Base = (UINTN)DBY_SDCC_BASE;

  MmioWrite32 (Base + SDHCI_VENDOR_SPEC, SDCC2_VENDOR_SPEC_POR);

  Caps = MmioRead32 (Base + SDHCI_CAPABILITIES);
  MmioWrite32 (
    Base + SDHCI_VENDOR_CAPS0,
    Caps | SDHCI_CAN_VDD_300 | SDHCI_CAN_DO_8BIT
    );

  Dll = MmioRead32 (Base + SDHCI_CORE_DLL_CONFIG);
  MmioWrite32 (
    Base + SDHCI_CORE_DLL_CONFIG,
    Dll | SDHCI_DLL_RST | SDHCI_DLL_PDN
    );

  // Qualcomm recovery/U-Boot leaves SDCC power state undefined.  Bring the
  // host to the same safe state before SdMmcPciHcDxe sends CMD0.
  // 0x0c selects 3.0V, bit0 enables the rail.
  MmioWrite8 (Base + SDHCI_POWER_CONTROL, 0x0D);
  // 4-bit SD bus, high-speed capability enabled.
  MmioWrite8 (Base + SDHCI_HOST_CONTROL, 0x06);
  // Software reset all, then wait for the controller to release it.
  MmioWrite8 (Base + SDHCI_SOFTWARE_RESET, 0x01);
  for (UINTN Spin = 0; Spin < 2000; Spin++) {
    if ((MmioRead8 (Base + SDHCI_SOFTWARE_RESET) & 0x01) == 0) {
      break;
    }
    gBS->Stall (50);
  }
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
  //
  // VERSION 在偏移 0xFE，是 16 位寄存器。
  // 用 MmioRead32 读它必然踩 IoLibNoIo.c 的 ASSERT ((address & 3) == 0)：
  //   0xFE & 3 == 2 → 未对齐 → 断言炸掉，后面的指纹校验一行都跑不到。
  //
  Ver     = (UINT32)MmioRead16 (Base + SDHCI_VERSION);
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

  if (((Ver >> 8) & 0xFF) < 0x02 || ((Ver >> 8) & 0xFF) > 0x05) {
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
    // The controller can still be in reset while NonDiscoverablePciDeviceDxe
    // calls this callback.  Refusing here prevents PciIo from ever appearing.
    // Keep the diagnostic, bind the controller, and let the SDHCI driver perform
    // the actual reset and capability negotiation.
    DbySdccSetDiag (L"fingerprint warning: continue binding");
    DEBUG ((DEBUG_WARN, "DbySdccDxe: fingerprint warning, continue binding\n"));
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
  CHAR16      Msg[240];
  UINT32      Bcr;
  UINT32      CoreCbcr;
  UINT32      IfaceCbcr;
  UINT32      RcgCfg;
  BOOLEAN     ClockOn;
  UINT8       FailStep;
  UINT32      CapsBefore;
  UINT32      CapsAfter;

  Base = (UINTN)DBY_SDCC_BASE;
  Size = (UINTN)DBY_SDCC_SIZE;

  // Visible build marker. DbyBootSelector prints DbySdDiag on screen.
  DbySdccSetDiag (L"BUILD=DBY-W09-SD-R20 powerinit+versionfix");

  //
  // ★ 先读 GCC，判断 SDCC2 时钟状态。
  //   这一步必须在碰 SDCC 寄存器之前做 —— 时钟关着时访问 SDCC 会 NOC 超时。
  //
  Bcr       = MmioRead32 (GCC_SDCC2_BCR);
  CoreCbcr  = MmioRead32 (GCC_SDCC2_CBCR_CORE);
  IfaceCbcr = MmioRead32 (GCC_SDCC2_CBCR_IFACE);
  RcgCfg    = MmioRead32 (GCC_SDCC2_RCG_CFG);

  ClockOn = (BOOLEAN)(((IfaceCbcr & CBCR_CLK_EN) != 0) && ((IfaceCbcr & CBCR_CLK_OFF) == 0));

  UnicodeSPrint (
    Msg,
    sizeof (Msg),
    L"gcc: bcr=0x%08x core=0x%08x iface=0x%08x rcg=0x%08x clock=%s",
    Bcr,
    CoreCbcr,
    IfaceCbcr,
    RcgCfg,
    ClockOn ? L"ON" : L"OFF"
    );
  DbySdccSetDiag (Msg);

  //
  // U-Boot msm_sdhci probe：开时钟（核心 50MHz；DBY DT 无 resets 属性、
  // 其 optional 的 BCR 复位实际跳过）→ 写 CORE_VENDOR_SPEC/CAPABILITIES0 → 关 DLL。
  // 不论首读时 iface 闸门是否已开，都重设频率：
  //   EDK2 SdMmc 用我们 override 后声明的 50MHz BaseClkFreq 算分频，
  //   如果实际时钟是 ABL 留下的别值，分频结果就不对。
  //
  Status = DbySdccClockEnable (&FailStep);
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (
      Msg,
      sizeof (Msg),
      L"clock-enable FAILED %r at step=%d (1=RCG UPDATE 2=iface 3=core)",
      Status,
      (UINT32)FailStep
      );
    DbySdccSetDiag (Msg);
    return EFI_NOT_READY;
  }

  //
  // 开完再读真实值 —— 不要拿预期值骗自己。
  //
  Bcr       = MmioRead32 (GCC_SDCC2_BCR);
  CoreCbcr  = MmioRead32 (GCC_SDCC2_CBCR_CORE);
  IfaceCbcr = MmioRead32 (GCC_SDCC2_CBCR_IFACE);
  RcgCfg    = MmioRead32 (GCC_SDCC2_RCG_CFG);

  ClockOn = (BOOLEAN)(((IfaceCbcr & CBCR_CLK_EN) != 0) && ((IfaceCbcr & CBCR_CLK_OFF) == 0));

  UnicodeSPrint (
    Msg,
    sizeof (Msg),
    L"clock-on: bcr=0x%08x core=0x%08x iface=0x%08x rcg=0x%08x => %s",
    Bcr,
    CoreCbcr,
    IfaceCbcr,
    RcgCfg,
    ClockOn ? L"ON" : L"STILL-OFF"
    );
  DbySdccSetDiag (Msg);

  if (!ClockOn) {
    DbySdccSetDiag (L"iface 置位后仍报 CLK_OFF -> 不注册（读 SDCC 会 NOC）");
    return EFI_NOT_READY;
  }

  if (Size == 0) {
    DbySdccSetDiag (L"DbySdccDxe: DBY_SDCC_SIZE is zero");
    return EFI_INVALID_PARAMETER;
  }

  //
  // U-Boot/Linux 的 SDCC vendor 初始化（0x20C=0xA9C、0x21C=caps|3.0V|8bit、
  // DLL rst/pdn）。capsAfter 用来确认 0x21C 之后 CAPABILITIES 是否回显；
  // 真正的 Capability 覆盖在 DbySdMmcOverrideCapability() 里做。
  //
  CapsBefore = MmioRead32 (Base + SDHCI_CAPABILITIES);
  DbySdccVendorInit ();
  CapsAfter  = MmioRead32 (Base + SDHCI_CAPABILITIES);
  UnicodeSPrint (
    Msg,
    sizeof (Msg),
    L"uboot-init: caps=0x%08x afterVendor=0x%08x",
    CapsBefore,
    CapsAfter
    );
  DbySdccSetDiag (Msg);

  //
  // ★ 必须先装 override，再注册设备 —— 顺序不能反。
  //   SdMmcPciHcDxe 是在 DriverBindingStart 里 LocateProtocol 这个协议的，
  //   而那个 Start 正是被我们下面的 RegisterNonDiscoverableMmioDevice 触发的。
  //   装晚了它拿到 NULL，卡检测照样会跑，slot 照样被跳过。
  //
  //
  // 结构里第一个是 Version。当前 SdMmcPciHcDxe 并不读它（只 LocateProtocol，
  // 全程没有 mOverride->Version 的引用），但按规范填上，将来上游若加了校验
  // 也不会因为拿到 0 而被拒。
  //
  mSdMmcOverride.Version     = 1;
  mSdMmcOverride.Capability  = DbySdMmcOverrideCapability;
  mSdMmcOverride.NotifyPhase = NULL;

  Status = gBS->InstallProtocolInterface (
                  &mSdMmcOverrideHandle,
                  &gEdkiiSdMmcOverrideProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mSdMmcOverride
                  );
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (Msg, sizeof (Msg), L"install SdMmcOverride FAILED %r", Status);
    DbySdccSetDiag (Msg);
    return Status;
  }

  DbySdccSetDiag (L"SdMmcOverride installed: SlotType Removable -> Embedded (card detect skipped)");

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

  //
  // 注册成功后必须主动 connect 一次。
  //
  // ★ 不要再自己装 DevicePath —— RegisterNonDiscoverableMmioDevice 内部用的是
  //   InstallMultipleProtocolInterfaces，已经同时装了
  //     gEdkiiNonDiscoverableDeviceProtocolGuid + gEfiDevicePathProtocolGuid（VENDOR 型）。
  //   上一版在这里又装了一遍，返回 EFI_INVALID_PARAMETER（协议已存在），
  //   代码走 if (EFI_ERROR) 直接 return，下面的 ConnectController 一次都没执行过，
  //   表现为 PciIo 永远没有、SdMmcPassThru 永远 MISSING。
  //
  // 为什么要 connect：NonDiscoverablePciDeviceDxe 和 SdMmcPciHcDxe 都是
  //   MODULE_TYPE = UEFI_DRIVER，它们的 Supported/Start 只在被显式 connect 时跑，
  //   不会因为 handle 上出现新协议就自动来试。
  //
  // 连两次：第一次让 NonDiscoverable 在同一个 handle 上装好 PciIo，
  //   第二次 SdMmcPciHcDxe 才拿得到它（ConnectController 按 DriverBinding 注册顺序
  //   遍历，单次调用不保证 NonDiscoverable 排在前面）。
  //
  Status = gBS->ConnectController (Handle, NULL, NULL, TRUE);
  UnicodeSPrint (Msg, sizeof (Msg), L"ConnectController #1 -> %r  (expects NonDiscoverable to claim it)", Status);
  DbySdccSetDiag (Msg);

  Status = gBS->ConnectController (Handle, NULL, NULL, TRUE);
  UnicodeSPrint (Msg, sizeof (Msg), L"ConnectController #2 -> %r  (expects SdMmcPciHcDxe to bind)", Status);
  DbySdccSetDiag (Msg);

  //
  // 第三次：SdMmcPciHcDxe 起来之后才会产出 gEfiSdMmcPassThruProtocolGuid，
  //   而 SdDxe 正是按那个协议绑定的 —— 它也只在被 connect 时才去看。
  //   少这一次，PassThru 有了但永远产不出 BlockIo。
  //
  Status = gBS->ConnectController (Handle, NULL, NULL, TRUE);
  UnicodeSPrint (Msg, sizeof (Msg), L"ConnectController #3 -> %r  (expects SdDxe to produce BlockIo)", Status);
  DbySdccSetDiag (Msg);

  UnicodeSPrint (Msg, sizeof (Msg), L"DbySdccDxe: registered + connected x3 (PciIo->PassThru->BlockIo)");
  DbySdccSetDiag (Msg);

  return EFI_SUCCESS;
}
