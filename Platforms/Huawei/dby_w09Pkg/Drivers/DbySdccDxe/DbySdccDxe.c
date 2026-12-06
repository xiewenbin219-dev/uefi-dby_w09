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

#define SDHCI_CARD_INSERTED    BIT16       /* PRESENT_STATE bit16 */
#define SDHCI_POWER_ON         BIT0        /* POWER_CONTROL */

#define DIAG_VAR_NAME   L"DbySdDiag"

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
                  &gEfiGlobalVariableGuid,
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

  ★ 本版**故意不动** RCG 频率寄存器（0x11400C/0x114010）和 BCR 复位（0x114000）：
    频率编码必须确认语义后才能改，改错频率会直接破坏 SD 时序；
    BCR 会清掉整个块的所有 SDHCI 配置。先只开闸门，看 CAPABILITIES 能不能
    读出合理值，再决定频率要不要改。
**/
/* ---------------- 给设备补 DevicePath ---------------- */
//
// 为什么必须自己补：
//   NonDiscoverablePciDeviceDxe::Start() 只在自己那个 handle 上装 gEfiPciIoProtocolGuid，
//   全文件找不到任何 InstallProtocolInterface(gEfiDevicePathProtocolGuid) ——
//   也就是说它造出来的 PciIo 设备没有 DevicePath。
//
//   而 SdMmcPciHcDxe::Supported() 的第一件事就是
//       gBS->OpenProtocol(Controller, &gEfiDevicePathProtocolGuid, ...)
//   拿不到就直接 return，连 PciIo 和 ClassCode 都还没检查。
//   ⇒ 设备注册成功、PciIo 也造出来了，但 SdMmcPciHcDxe 永远绑不上，
//     表现为 SdMmcPassThru 协议 MISSING。
//
// 补一个 PCI 型 DevicePath 就够：SdMmcPciHcDxe 只是把 ParentDevicePath 存下来，
// 后面 SdDxe 会在这个父路径上 append SD 设备路径节点，内容合理即可。
//
#pragma pack(1)
typedef struct {
  PCI_DEVICE_PATH           Pci;
  EFI_DEVICE_PATH_PROTOCOL  End;
} DBY_SDCC_DEVICE_PATH;
#pragma pack()

STATIC DBY_SDCC_DEVICE_PATH  mSdccDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_PCI_DP,
      { (UINT8)sizeof (PCI_DEVICE_PATH), (UINT8)(sizeof (PCI_DEVICE_PATH) >> 8) }
    },
    0,                                   // Function
    0                                    // Device
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL), (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8) }
  }
};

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
  // 只改这两位，其余能力位原样保留。
  //
  *Cap = (*Cap & ~(0x3ULL << 30)) | (1ULL << 30);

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
  CHAR16      Msg[240];
  UINT32      Bcr;
  UINT32      CoreCbcr;
  UINT32      IfaceCbcr;
  UINT32      RcgCfg;
  BOOLEAN     ClockOn;
  UINT8       FailStep;

  Base = (UINTN)DBY_SDCC_BASE;
  Size = (UINTN)DBY_SDCC_SIZE;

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

  if (!ClockOn) {
    //
    // 时钟关着 —— 自己打开（App 层实测证明这四个寄存器在 DXE 早期就能写通）。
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
  }

  if (Size == 0) {
    DbySdccSetDiag (L"DbySdccDxe: DBY_SDCC_SIZE is zero");
    return EFI_INVALID_PARAMETER;
  }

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
  // 注册成功后的两步收尾，缺任何一步 SdMmcPciHcDxe 都不会接手：
  //   ① 补 DevicePath —— 它的 Supported() 第一步就要求这个协议
  //   ② 主动 ConnectController —— 它是 UEFI_DRIVER（不是 DXE_DRIVER），
  //     Supported/Start 只有被显式 connect 时才跑，不会自动响应新 handle
  //
  Status = gBS->InstallProtocolInterface (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mSdccDevicePath
                  );
  if (EFI_ERROR (Status)) {
    UnicodeSPrint (Msg, sizeof (Msg), L"install DevicePath FAILED %r", Status);
    DbySdccSetDiag (Msg);
    return Status;
  }

  DbySdccSetDiag (L"DevicePath installed (PCI) -> SdMmcPciHcDxe::Supported can pass");

  //
  // 连两次：
  //   第一次让 NonDiscoverablePciDeviceDxe 在我们这个 handle 上装好 PciIo；
  //   第二次 SdMmcPciHcDxe 才拿得到 PciIo（它按 DriverBinding 注册顺序遍历，
  //   可能排在 NonDiscoverable 前面，所以单次 connect 不保证顺序）。
  //
  gBS->ConnectController (Handle, NULL, NULL, TRUE);
  gBS->ConnectController (Handle, NULL, NULL, TRUE);

  UnicodeSPrint (Msg, sizeof (Msg), L"DbySdccDxe: registered + connected (waiting for SdMmcPciHcDxe)");
  DbySdccSetDiag (Msg);

  return EFI_SUCCESS;
}
